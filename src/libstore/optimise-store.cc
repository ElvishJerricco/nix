#include "nix/store/local-store.hh"
#include "nix/store/local-settings.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/signals.hh"
#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/file-system.hh"
#include "nix/util/system-error.hh"
#include "nix/util/logging.hh"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#ifdef __APPLE__
#  include <regex>
#endif

#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

#include "store-config-private.hh"

namespace nix {

struct MakeReadOnly
{
    Descriptor dirFd;
    OsFilename path;
    bool executable;

    MakeReadOnly(const MakeReadOnly &) = delete;
    MakeReadOnly(MakeReadOnly &&) = delete;
    MakeReadOnly & operator=(const MakeReadOnly &) = delete;
    MakeReadOnly & operator=(MakeReadOnly &&) = delete;

    MakeReadOnly(Descriptor dirFd, OsFilename path, bool executable)
        : dirFd(dirFd)
        , path(std::move(path))
        , executable(executable)
    {
    }

    ~MakeReadOnly()
    {
        try {
            canonicaliseTimestampAndPermissions(dirFd, path, executable ? 0555 : 0444);
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }
};

std::unique_ptr<MakeReadOnly> makeTemporarilyWritable(Descriptor dirFd, const OsFilename & path, const PosixStat & st)
{
    if (!(st.st_mode & S_IWUSR)) {
        unix::fchmodatTryNoFollow(dirFd, path, st.st_mode | S_IWUSR);
        return std::make_unique<MakeReadOnly>(dirFd, path, (bool) (st.st_mode & S_IXUSR));
    }
    return nullptr;
}

InodeHash LocalStore::loadInodeHash()
{
    debug("loading hash inodes in memory");
    InodeHash inodeHash;

    AutoCloseDir dir(opendir(linksDir.string().c_str()));
    if (!dir)
        throw SysError("opening directory %1%", PathFmt(linksDir));

    struct dirent * dirent;
    while (errno = 0, dirent = readdir(dir.get())) { /* sic */
        checkInterrupt();
        // We don't care if we hit non-hash files, anything goes
        inodeHash.insert(dirent->d_ino);
    }
    if (errno)
        throw SysError("reading directory %1%", PathFmt(linksDir));

    printMsg(lvlTalkative, "loaded %1% hash inodes", inodeHash.size());

    return inodeHash;
}

std::pair<AutoCloseDir, std::list<OsFilename>>
LocalStore::readDirectoryIgnoringInodes(Descriptor dirFd, const OsFilename & path, const InodeHash & inodeHash)
{
    std::list<OsFilename> names;

    AutoCloseFD fd = AutoCloseFD{::openat(dirFd, path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    if (!fd)
        throw SysError("opening directory %s", PathFmt(descriptorToPath(dirFd) / path.path()));
    auto rawfd = fd.get();
    AutoCloseDir dir(::fdopendir(rawfd));
    if (!dir)
        throw SysError("reading directory '%s'", PathFmt(descriptorToPath(fd.get())));
    fd.release();
    const ::dirent * dirent = nullptr;
    while (errno = 0, dirent = ::readdir(dir.get())) {
        checkInterrupt();

        if (inodeHash.count(dirent->d_ino)) {
            debug("'%1%' is already linked", dirent->d_name);
            continue;
        }

        std::string name = dirent->d_name;
        if (name == "." || name == "..")
            continue;
        /* Having just filtered out `.` and `..`, the `OsFilename` invariants
           hold, so the return type can carry them to callers. */
        names.push_back(OsFilename::fromPathAsserting(std::move(name)));
    }
    if (errno)
        throw SysError("reading directory %s", PathFmt(descriptorToPath(dirFd) / path.path()));

    return {std::move(dir), names};
}

#ifdef __APPLE__
/* HFS/macOS has some undocumented security feature disabling hardlinking for
   special files within .app dirs. Known affected paths include
   *.app/Contents/{PkgInfo,Resources/\*.lproj,_CodeSignature} and .DS_Store.
   See https://github.com/NixOS/nix/issues/1443 and
   https://github.com/NixOS/nix/pull/2230 for more discussion. */
static bool linksDisallowed(const OsCanonPath & path)
{
    if (auto parentChild = path.splitParent();
        parentChild && parentChild->first.path().extension() == ".app" && parentChild->second.path() == "Contents") {
        debug("%s is not allowed to be linked in macOS", PathFmt(path.path()));
        return true;
    }
    return false;
}
#endif

void LocalStore::optimisePath_(
    Activity * act,
    OptimiseStats & stats,
    Descriptor dirFd,
    const OsFilename & path,
    InodeHash & inodeHash,
    RepairFlag repair)
{
    checkInterrupt();

    auto st = fstatat(dirFd, path.path());

    if (S_ISDIR(st.st_mode)) {
        auto [dir, names] = readDirectoryIgnoringInodes(dirFd, path, inodeHash);
        auto rawFd = ::dirfd(dir.get());
        assert(rawFd);

        auto makeReadOnly = makeTemporarilyWritable(dirFd, path, st);
        for (const auto & i : names) {
#ifdef __APPLE__
            if (linksDisallowed(path / i))
                continue;
#endif
            optimisePath_(act, stats, rawFd, i, inodeHash, repair);
        }
        return;
    }

    /* We can hard link regular files and maybe symlinks. */
    if (!S_ISREG(st.st_mode)
#if CAN_LINK_SYMLINK
        && !S_ISLNK(st.st_mode)
#endif
    )
        return;

    /* Sometimes SNAFUs can cause files in the Nix store to be
       modified, in particular when running programs as root under
       NixOS (example: $fontconfig/var/cache being modified).  Skip
       those files.  FIXME: check the modification time. */
    if (S_ISREG(st.st_mode) && (st.st_mode & S_IWUSR)) {
        warn("skipping suspicious writable file '%s'", PathFmt(descriptorToPath(dirFd) / path.path()));
        return;
    }

    /* This can still happen on top-level files. */
    if (st.st_nlink > 1 && inodeHash.count(st.st_ino)) {
        debug(
            "%s is already linked, with %d other file(s)",
            PathFmt(descriptorToPath(dirFd) / path.path()),
            st.st_nlink - 2);
        return;
    }

    /* Hash the file.  Note that hashPath() returns the hash over the
       NAR serialisation, which includes the execute bit on the file.
       Thus, executable and non-executable files with the same
       contents *won't* be linked (which is good because otherwise the
       permissions would be screwed up).

       Also note that if `path' is a symlink, then we're hashing the
       contents of the symlink (i.e. the result of readlink()), not
       the contents of the target (which may not even exist). */
    Hash hash =
        hashPath(makeFSSourceAccessorAt(dirFd, path.path()), FileSerialisationMethod::NixArchive, HashAlgorithm::SHA256)
            .hash;
    debug("%s has hash '%s'", PathFmt(descriptorToPath(dirFd) / path.path()), hash.to_string(HashFormat::Nix32, true));

    /* Check if this is a known hash. */
    std::filesystem::path linkPath = std::filesystem::path{linksDir} / hash.to_string(HashFormat::Nix32, false);

    /* Maybe delete the link, if it has been corrupted. */
    if (pathExists(linkPath)) {
        auto stLink = lstat(linkPath);
        if (st.st_size != stLink.st_size || (repair && hash != ({
                                                           hashPath(
                                                               makeFSSourceAccessor(linkPath),
                                                               FileSerialisationMethod::NixArchive,
                                                               HashAlgorithm::SHA256)
                                                               .hash;
                                                       }))) {
            // XXX: Consider overwriting linkPath with our valid version.
            warn("removing corrupted link %s", PathFmt(linkPath));
            warn(
                "There may be more corrupted paths."
                "\nYou should run `nix-store --verify --check-contents --repair` to fix them all");
            unlinkIfExists(linkPath);
        }
    }

    if (!pathExists(linkPath)) {
        /* Nope, create a hard link in the links directory. */
        if (::linkat(dirFd, path.c_str(), AT_FDCWD, linkPath.c_str(), 0)) {
            if (errno == EEXIST) {
                /* Fall through if another process created ‘linkPath’ before
                   we did. */
            } else if (errno == ENOSPC) {
                /* On ext4, that probably means the directory index is
                   full.  When that happens, it's fine to ignore it: we
                   just effectively disable deduplication of this
                   file.
                   */
                printInfo(
                    "cannot link %s to '%s': %s",
                    PathFmt(linkPath),
                    PathFmt(descriptorToPath(dirFd) / path.path()),
                    strerror(errno));
                return;
            } else
                throw SysError(
                    "creating hard link from %1% to %2%",
                    PathFmt(linkPath),
                    PathFmt(descriptorToPath(dirFd) / path.path()));
        } else
            inodeHash.insert(st.st_ino);
    }

    /* Yes!  We've seen a file with the same contents.  Replace the
       current file with a hard link to that file. */
    auto stLink = maybeLstat(linkPath);

    /* A concurrent garbage collection may have removed the link in the
       links directory between the existence check above and now. Skip
       optimising this path; a later pass will dedup it. */
    if (!stLink)
        return;

    if (st.st_ino == stLink->st_ino) {
        debug("%1% is already linked to %2%", PathFmt(descriptorToPath(dirFd) / path.path()), PathFmt(linkPath));
        return;
    }

    printMsg(lvlTalkative, "linking %1% to %2%", PathFmt(descriptorToPath(dirFd) / path.path()), PathFmt(linkPath));

    std::filesystem::path tempLink = makeTempPath(config->realStoreDir.get(), ".tmp-link");

    try {
        std::filesystem::create_hard_link(linkPath, tempLink);
        inodeHash.insert(st.st_ino);
    } catch (std::filesystem::filesystem_error & e) {
        if (e.code() == std::errc::too_many_links) {
            /* Too many links to the same file (>= 32000 on most file
               systems).  This is likely to happen with empty files.
               Just shrug and ignore. */
            if (st.st_size)
                printInfo("%1% has maximum number of links", PathFmt(linkPath));
            return;
        }
        if (e.code() == std::errc::no_such_file_or_directory) {
            /* A concurrent garbage collection removed the link in the
               links directory. Skip optimising this path; a later pass
               will dedup it. */
            return;
        }
        throw SystemError(e.code(), "creating hard link from %1% to %2%", PathFmt(linkPath), PathFmt(tempLink));
    }

    /* Atomically replace the old file with the new hard link. */
    if (::renameat(AT_FDCWD, tempLink.c_str(), dirFd, path.c_str())) {
        int savedErrno = errno;
        {
            std::error_code ec;
            remove(tempLink, ec); /* Clean up after ourselves. */
            if (ec)
                printError("unable to unlink %1%: %2%", PathFmt(tempLink), ec.message());
        }
        if (savedErrno == ENFILE) {
            /* Some filesystems generate too many links on the rename,
               rather than on the original link.  (Probably it
               temporarily increases the st_nlink field before
               decreasing it again.) */
            debug("%s has reached maximum number of links", PathFmt(linkPath));
            return;
        }
        throw SysError(
            savedErrno, "renaming %1% to %2%", PathFmt(tempLink), PathFmt(descriptorToPath(dirFd) / path.path()));
    }

    stats.filesLinked++;
    stats.bytesFreed += st.st_size;

    if (act)
        act->result(
            resFileLinked,
            st.st_size
#ifndef _WIN32
            ,
            st.st_blocks
#endif
        );
}

void LocalStore::optimiseStore(OptimiseStats & stats)
{
    Activity act(*logger, actOptimiseStore);

    auto paths = queryAllValidPaths();
    InodeHash inodeHash = loadInodeHash();

    act.progress(0, paths.size());

    uint64_t done = 0;

    auto realStoreDirFd = valueOr(
        openDirectory(config->realStoreDir.get()),
        NIX_THROW_NATIVE_SYS_ERROR_HANDLER("opening directory %s", PathFmt(config->realStoreDir.get())));
    for (auto & i : paths) {
        addTempRoot(i);
        if (!isValidPath(i))
            continue; /* path was GC'ed, probably */
        {
            Activity act(*logger, lvlTalkative, actUnknown, fmt("optimising path '%s'", printStorePath(i)));
            optimisePath_(
                &act, stats, realStoreDirFd.get(), OsFilename::fromPathAsserting(i.to_string()), inodeHash, NoRepair);
        }
        done++;
        act.progress(done, paths.size());
    }
}

void LocalStore::optimiseStore()
{
    OptimiseStats stats;

    optimiseStore(stats);

    notice("%s freed by hard-linking %d files", renderSize(stats.bytesFreed), stats.filesLinked);
}

void LocalStore::optimisePath(const std::filesystem::path & path, RepairFlag repair)
{
    OptimiseStats stats;
    InodeHash inodeHash;

    assert(path.has_parent_path());
    auto parentFd = valueOr(
        openDirectory(path.parent_path()),
        NIX_THROW_NATIVE_SYS_ERROR_HANDLER("opening directory %s", PathFmt(path.parent_path())));
    if (config->getLocalSettings().autoOptimiseStore)
        optimisePath_(
            nullptr, stats, parentFd.get(), OsFilename::fromPathAsserting(path.filename()), inodeHash, repair);
}

class OptimisingRestoreHooks : public RestoreSinkHooks
{
    std::shared_ptr<LocalStore> store;
    OptimiseStats stats;
    InodeHash inodeHash;
    RepairFlag repair;

#ifdef __APPLE__
    // see: linksDisallowed
    OsCanonPath fullPath;
    int ignoring = 0;
#endif

    void anchor() override;

public:
    OptimisingRestoreHooks() = default;

    explicit OptimisingRestoreHooks(std::shared_ptr<LocalStore> store, RepairFlag repair)
        : store(store)
        , repair(repair)
    {
    }

    void directoryStart(Descriptor parentFd, OsFilename name) override
    {
#ifdef __APPLE__
        if (ignoring == 0) {
            fullPath = fullPath / name;
            if (linksDisallowed(fullPath))
                ignoring = 1;
        } else
            ++ignoring;
#endif
    }

    void directoryDone(Descriptor parentFd, OsFilename name) override
    {
#ifdef __APPLE__
        if (ignoring != 0)
            --ignoring;
        if (ignoring == 0)
            fullPath.pop();
#endif
    }

    void regularFileCreated(Descriptor parentFd, OsFilename name, bool executable) override
    {
        store->optimisePath_(nullptr, stats, parentFd, name, inodeHash, repair);
    }

    void symlinkCreated(Descriptor parentFd, const OsFilename & name) override
    {
        store->optimisePath_(nullptr, stats, parentFd, name, inodeHash, repair);
    }
};

void OptimisingRestoreHooks::anchor() {}

std::unique_ptr<RestoreSinkHooks> makeOptimisingRestoreHooks(std::shared_ptr<LocalStore> store, RepairFlag repair)
{
    return std::make_unique<OptimisingRestoreHooks>(store, repair);
}

} // namespace nix
