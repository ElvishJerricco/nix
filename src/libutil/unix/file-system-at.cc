#include "nix/util/file-system-at.hh"
#include "../file-descriptor-private.hh"
#include "nix/util/file-system.hh"
#include "nix/util/signals.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/strings.hh"
#include "nix/util/system-error.hh"
#include "nix/util/logging.hh"

#include <fcntl.h>
#include <unistd.h>

#if defined(__linux__)
#  include <linux/capability.h>
#  include <sys/syscall.h>
#endif

#if defined(__linux__) && defined(__NR_openat2)
#  define HAVE_OPENAT2 1
#  include <linux/openat2.h>
#else
#  define HAVE_OPENAT2 0
#endif

#if defined(__linux__) && defined(__NR_fchmodat2)
#  define HAVE_FCHMODAT2 1
#else
#  define HAVE_FCHMODAT2 0
#endif

#include "util-unix-config-private.hh"
#include "unix/unix-modes.hh"

#if HAVE_FCLONEFILEAT
#  include <sys/attr.h>
#  include <sys/clonefile.h>
#endif

namespace nix {

#ifdef __linux__

namespace linux {

std::optional<Result<AutoCloseFD, NativeError>>
openat2(Descriptor dirFd, const char * path, uint64_t flags, uint64_t mode, uint64_t resolve)
{
#  if HAVE_OPENAT2
    /* Cache the result of whether openat2 is not supported. */
    static std::atomic_flag unsupported{};

    if (!unsupported.test()) {
        /* No glibc wrapper yet, but there's a patch:
         * https://patchwork.sourceware.org/project/glibc/patch/20251029200519.3203914-1-adhemerval.zanella@linaro.org/
         */
        auto how = ::open_how{.flags = flags, .mode = mode, .resolve = resolve};
        auto res = ::syscall(__NR_openat2, dirFd, path, &how, sizeof(how));
        /* Cache that the syscall is not supported. */
        if (res < 0 && errno == ENOSYS) {
            unsupported.test_and_set();
            return std::nullopt;
        }

        if (res < 0)
            return outcome::failure(errno);
        return outcome::success(AutoCloseFD{static_cast<Descriptor>(res)});
    }
#  endif
    return std::nullopt;
}

} // namespace linux

#endif

void unix::fchmodatTryNoFollow(Descriptor dirFd, const OsCanonPath & path, mode_t mode)
{
    assert(!path.empty());

#if HAVE_FCHMODAT2
    /* Cache whether fchmodat2 is not supported. */
    static std::atomic_flag fchmodat2Unsupported{};
    if (!fchmodat2Unsupported.test()) {
        /* Try with fchmodat2 first. */
        auto res = ::syscall(__NR_fchmodat2, dirFd, path.c_str(), mode, AT_SYMLINK_NOFOLLOW);
        /* Cache that the syscall is not supported. */
        if (res < 0) {
            if (errno == ENOSYS)
                fchmodat2Unsupported.test_and_set();
            else {
                throw SysError([&] { return HintFmt("fchmodat2 %s", PathFmt(descriptorToPath(dirFd) / path.path())); });
            }
        } else
            return;
    }
#endif

#ifdef __linux__
    AutoCloseFD pathFd = ::openat(dirFd, path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (!pathFd) {
        throw SysError([&] {
            return HintFmt(
                "opening %s to get an O_PATH file descriptor (fchmodat2 is unsupported)",
                PathFmt(descriptorToPath(dirFd) / path.path()));
        });
    }

    /* Possible to use with O_PATH fd since
     * https://github.com/torvalds/linux/commit/55815f70147dcfa3ead5738fd56d3574e2e3c1c2 (3.6) */
    auto st = fstat(pathFd.get());

    if (S_ISLNK(st.st_mode))
        throw SysError(EOPNOTSUPP, "can't change mode of symlink %s", PathFmt(descriptorToPath(dirFd) / path.path()));

    static std::atomic_flag dontHaveProc{};
    if (!dontHaveProc.test()) {
        static const std::filesystem::path selfProcFd = "/proc/self/fd";

        auto selfProcFdPath = selfProcFd / std::to_string(pathFd.get());
        if (int res = ::chmod(selfProcFdPath.c_str(), mode); res == -1) {
            if (errno == ENOENT)
                dontHaveProc.test_and_set();
            else {
                throw SysError([&] {
                    return HintFmt(
                        "chmod %s (%s)", PathFmt(selfProcFdPath), PathFmt(descriptorToPath(dirFd) / path.path()));
                });
            }
        } else
            return;
    }

    static std::atomic<bool> warned = false;
    warnOnce(warned, "kernel doesn't support fchmodat2 and procfs isn't mounted, falling back to fchmodat");
#endif

    int res = ::fchmodat(
        dirFd,
        path.c_str(),
        mode,
#if defined(AT_SYMLINK_NOFOLLOW) && !defined(__linux__)
        AT_SYMLINK_NOFOLLOW
#else
        /* We would like to avoid following symlinks on Linux too. (Even though
           Linux doesn't support chmoding symlinks, we should still fail if we
           try, and not falsely succeed by following.) However, if we reach
           this point, rather than the Linux-specific cases above, it means we
           will likely hit glibc compat paths that will make using
           AT_SYMLINK_NOFOLLOW cause failures even if there is no symlink
           being followed! */
        0
#endif
    );

    if (res == -1) {
        throw SysError([&] { return HintFmt("fchmodat %s", PathFmt(descriptorToPath(dirFd) / path.path())); });
    }
}

#ifdef __linux__
/*
 * Lease a file momentarily to check that no other open file
 * descriptor exists in any process. The lease is immediately
 * released. Before calling, the caller should have changed the owner
 * and mode such that other users cannot open the file. The
 * permissions ensure no new FDs can be opened, and the lease checks
 * that none remain from beforehand. This way, it is not necessary to
 * monitor for a SIGIO signal from the lease.
 */
static bool leaseFile(int fd)
{
    debug("Taking file by lease: %s", PathFmt(descriptorToPath(fd)));

    if (fcntl(fd, F_SETLEASE, F_WRLCK)) {
        if (errno == EINVAL || errno == EAGAIN) {
            debug("couldn't use F_SETLEASE on %s: %s", PathFmt(descriptorToPath(fd)), strerror(errno));
            return false;
        } else {
            throw SysError("setting lease on %s", PathFmt(descriptorToPath(fd)));
        }
    }
    if (fcntl(fd, F_SETLEASE, F_UNLCK)) {
        throw SysError("removing lease from %s", PathFmt(descriptorToPath(fd)));
    }
    return true;
}
#else
static bool leaseFile(int fd)
{
    return false;
}
#endif

static bool tryFCloneFileAt(Descriptor oldFd, Descriptor newDirFd, const std::filesystem::path & newPath)
{
#if HAVE_FCLONEFILEAT
    if (::fclonefileat(oldFd, newDirFd, newPath.c_str(), 0)) {
        if (errno != ENOTSUP && errno != EXDEV)
            throw SysError(
                "copying %s to %s", PathFmt(descriptorToPath(oldFd)), PathFmt(descriptorToPath(newDirFd) / newPath));
        return false;
    } else
        return true;
#else
    return false;
#endif
}

static void copyRegularFile(Descriptor oldFd, Descriptor newDirFd, const std::filesystem::path & newPath)
{
    if (tryFCloneFileAt(oldFd, newDirFd, newPath))
        return;

    PosixStat oldSt = fstat(oldFd);

    auto newFd =
        AutoCloseFD{::openat(newDirFd, newPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, oldSt.st_mode & 0777)};
    if (!newFd)
        throw SysError("opening %s", PathFmt(descriptorToPath(newDirFd) / newPath));

    size_t written = 0;
    if (tryCopyFdRangeFast(oldFd, newFd.get(), 0, oldSt.st_size, written))
        return;

    FdSink dst(newFd.get());
    drainFD(oldFd, dst);
    dst.flush();
}

bool unix::takeFile(Descriptor dirFd, const OsCanonPath & path, mode_t mode)
{
    assert((mode & ~0755) == 0);
    PosixStat st = fstatat(dirFd, path.path());
    if ((st.st_uid != geteuid() || st.st_gid != getegid())
        && ::fchownat(dirFd, path.c_str(), geteuid(), getegid(), AT_SYMLINK_NOFOLLOW))
        throw SysError("changing ownership of %s", PathFmt(descriptorToPath(dirFd) / path.path()));

    if (!S_ISLNK(st.st_mode) && (st.st_mode & 0755) != mode)
        unix::fchmodatTryNoFollow(dirFd, path, mode);

    if (S_ISREG(st.st_mode)) {
        auto fd = valueOr(
            openFileReadonlyAt(dirFd, path.path()),
            NIX_THROW_NATIVE_SYS_ERROR_HANDLER("opening file %s", PathFmt(descriptorToPath(dirFd) / path.path())));
        if (!leaseFile(fd.get())) {
            if (::unlinkat(dirFd, path.c_str(), 0) == -1) {
                throw SysError("unlinking %s", PathFmt(descriptorToPath(dirFd) / path.path()));
            }
            copyRegularFile(fd.get(), dirFd, path.path());
            return true;
        }
    } else if (!(S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode))) {
        throw Error("file %s has an unsupported type", PathFmt(descriptorToPath(dirFd) / path.path()));
    }
    return false;
}

static Result<AutoCloseFD, NativeError> openFileEnsureBeneathNoSymlinksIterative(
    Descriptor dirFd,
    const OsCanonPath & path,
    int flags,
    mode_t mode,
    std::function<void(AutoCloseFD dirFd, OsCanonPath relPath)> dirFdCallback)
{
    AutoCloseFD parentFd;
    auto nrComponents = std::ranges::distance(path);
    assert(nrComponents >= 1);
    auto components = std::views::take(path, nrComponents - 1); /* Everything but last component */
    auto getParentFd = [&]() { return parentFd ? parentFd.get() : dirFd; };
    /* Path walked so far, relative to `dirFd`. Empty (the identity) before
       the first component. */
    OsCanonPath currentRelPath;

    /* This rather convoluted loop is necessary to avoid TOCTOU when validating that
       no inner path component is a symlink. */
    for (auto it = components.begin(); it != components.end(); ++it) {
        /* No copy needed to get a NUL-terminated string: `std::filesystem::path`
           already stores one. The `..`/separator invariants hold because
           every component of an `OsCanonPath` is a valid `OsFilename`. */
        const OsFilename & component = *it;
        auto prevRelPath = currentRelPath;
        currentRelPath = currentRelPath / *it;

        AutoCloseFD parentFd2 = ::openat(
            getParentFd(), /* First iteration uses dirFd. */
            component.c_str(),
            /* Directories are open only for path resolution purposes, so
               don't require read permission on them where possible. */
            unix::traversableDirAccessMode | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
#ifdef __FreeBSD__
                | O_RESOLVE_BENEATH /* Further guard against any possible SNAFUs. */
#endif
        );

        if (!parentFd2) {
            auto err = errno;
            if (err == ENOTDIR) /* Path component might be a symlink. */ {
                /* Does not follow final symlink. We know `component` is a
                   single component so we don't have to worry about intermediate
                   symlinks either. */
                if (auto st = maybeFstatat(getParentFd(), component.path()); st && S_ISLNK(st->st_mode))
                    throw SymlinkNotAllowed(currentRelPath);
            } else if (err == NIX_ERR_OPEN_SYMLINK) {
                throw SymlinkNotAllowed(currentRelPath);
            }

            return outcome::failure(err);
        }

        if (dirFdCallback && parentFd)
            dirFdCallback(std::move(parentFd), std::move(prevRelPath));

        parentFd = std::move(parentFd2);
    }

    /* The iterator must outlive the reference, since the standard allows it to
       own the component. */
    auto lastIt = std::ranges::prev(path.end());
    const OsFilename & lastComponent = *lastIt;
    AutoCloseFD res = ::openat(getParentFd(), lastComponent.c_str(), flags | O_NOFOLLOW, mode);

    if (!res) {
        auto err = errno;
        if (err == NIX_ERR_OPEN_SYMLINK)
            throw SymlinkNotAllowed(path);
        /* `O_DIRECTORY | O_NOFOLLOW` on a trailing symlink returns
           `ENOTDIR` rather than `ELOOP`. Post-check via `fstatat` to
           disambiguate — only on the error path, so the common
           successful-directory-open case pays no extra syscall. */
        if (err == ENOTDIR) {
            if (auto st = maybeFstatat(getParentFd(), lastComponent.path()); st && S_ISLNK(st->st_mode))
                throw SymlinkNotAllowed(path);
        }
        return outcome::failure(err);
    }

    /* For `O_PATH`, the defensive `| O_NOFOLLOW` we added above
       means a trailing symlink silently succeeds with an fd to the
       symlink itself (`O_PATH | O_NOFOLLOW` is the idiomatic way to
       obtain a symlink fd). This is intentional — `O_PATH` callers
       are asking for a path reference, and interior symlinks are
       already guarded by the component-by-component walk above. */

    return outcome::success(std::move(res));
}

Result<AutoCloseFD, NativeError> openFileEnsureBeneathNoSymlinks(
    Descriptor dirFd,
    const OsCanonPath & path,
    int flags,
    mode_t mode,
    std::function<void(AutoCloseFD dirFd, OsCanonPath relPath)> dirFdCallback)
{
    assert(!path.empty());

    /* We don't want callers of this function to think about the presence or
       absence of `O_NOFOLLOW`. "ensure beneath no symlinks" is in the name, so
       we want them to trust us to handle it instead. */
    assert(!(flags & O_NOFOLLOW));

    /* See doxygen in `file-system-at.hh` for why we reject this. */

#if HAVE_OPENAT2
    /* Two things are being fixed here:

       1. For `O_PATH` (without `O_DIRECTORY`), add `O_NOFOLLOW` so
          that a trailing symlink returns an fd to the symlink itself
          rather than `ELOOP`. `O_PATH | O_NOFOLLOW` is the idiomatic
          way to obtain a symlink fd, and `RESOLVE_NO_SYMLINKS` does
          not refuse it.

       2. We must not add `O_NOFOLLOW` when `O_DIRECTORY` is set,
          because `O_DIRECTORY | O_NOFOLLOW` on a trailing symlink
          returns `ENOTDIR` instead of `ELOOP`. Interior symlinks are
          still caught by `RESOLVE_NO_SYMLINKS` regardless, but the
          non-inclusion of `O_NOFOLLOW` is needed for
          `RESOLVE_NO_SYMLINKS` to make the final symlink an `ELOOP`
          rather than `O_DIRECTORY` making it an `ENOTDIR`.

       For other cases, `O_NOFOLLOW` doesn't really matter, but we
       default to not including it. */
    auto flagsAdj = (flags & O_PATH) && !(flags & O_DIRECTORY) ? flags | O_NOFOLLOW : flags;

    if (auto maybeFd = linux::openat2(
            dirFd, path.c_str(), flagsAdj, static_cast<uint64_t>(mode), RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS)) {
        if (!*maybeFd && maybeFd->error() == NIX_ERR_OPEN_SYMLINK)
            throw SymlinkNotAllowed(path);
        return std::move(*maybeFd);
    }
#endif

    return openFileEnsureBeneathNoSymlinksIterative(dirFd, path, flags, mode, std::move(dirFdCallback));
}

OsString readLinkAt(Descriptor dirFd, const OsCanonPath & path)
{
    /* No emptiness assertion, unlike the other operations here: since Linux
       2.6.39 an empty path makes `readlinkat` operate on `dirFd` itself, and
       callers such as `ChrootLinuxDerivationBuilder::enterChroot` rely on
       that. `OsCanonPath` guarantees there is no leading separator. */
    std::vector<char> buf;
    for (ssize_t bufSize = PATH_MAX / 4; true; bufSize += bufSize / 2) {
        checkInterrupt();
        buf.resize(bufSize);
        ssize_t rlSize = ::readlinkat(dirFd, path.c_str(), buf.data(), bufSize);
        if (rlSize == -1) {
            throw SysError(
                [&] { return HintFmt("reading symbolic link %1%", PathFmt(descriptorToPath(dirFd) / path.path())); });
        } else if (rlSize < bufSize)
            return {buf.data(), static_cast<std::size_t>(rlSize)};
    }
}

static void symlinkAt(Descriptor dirFd, const OsCanonPath & path, const OsString & target)
{
    assert(!path.empty());
    /* `requireCString` refuses a target with a NUL byte, which would
       otherwise silently truncate it. */
    if (::symlinkat(requireCString(target), dirFd, path.c_str()) == -1) {
        throw SysError([&] {
            return HintFmt("creating symlink %1% -> %2%", PathFmt(descriptorToPath(dirFd) / path.path()), target);
        });
    }
}

void createFileSymlinkAt(Descriptor dirFd, const OsCanonPath & path, const OsString & target)
{
    symlinkAt(dirFd, path, target);
}

void createDirectorySymlinkAt(Descriptor dirFd, const OsCanonPath & path, const OsString & target)
{
    symlinkAt(dirFd, path, target);
}

void createUnknownSymlinkAt(Descriptor dirFd, const OsCanonPath & path, const OsString & target)
{
    symlinkAt(dirFd, path, target);
}

Result<AutoCloseFD, NativeError> reopenDirectory(Descriptor dirFd)
{
    AutoCloseFD fd = ::openat(dirFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (!fd)
        return outcome::failure(errno);
    return outcome::success(std::move(fd));
}

Result<AutoCloseFD, NativeError>
openDirectoryAt(Descriptor dirFd, const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    assert(!path.empty());
    // Use O_NOFOLLOW to avoid following symlinks - if path is a symlink, this will fail with ENOTDIR
    AutoCloseFD fd = ::openat(
        dirFd,
        path.c_str(),
        O_RDONLY | O_DIRECTORY | O_CLOEXEC | (finalSymlink == FinalSymlink::Follow ? 0 : O_NOFOLLOW));
    if (!fd)
        return outcome::failure(errno);
    return outcome::success(std::move(fd));
}

Result<AutoCloseFD, NativeError>
openDirectoryTraversableAt(Descriptor dirFd, const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openResult(
        ::openat(
            dirFd,
            path.c_str(),
            unix::traversableDirAccessMode | O_DIRECTORY | O_CLOEXEC
                | (finalSymlink == FinalSymlink::Follow ? 0 : O_NOFOLLOW)));
}

Result<AutoCloseFD, NativeError> createDirectoryAt(Descriptor dirFd, const OsCanonPath & path, mode_t mode)
{
    assert(!path.empty());
    if (::mkdirat(dirFd, path.c_str(), mode) == -1)
        return outcome::failure(errno);
    /* `mkdirat` doesn't open it, and opening it separately would not
       be atomic, so leave that to the caller. */
    return outcome::success(AutoCloseFD{});
}

Result<AutoCloseFD, NativeError>
openFileReadonlyAt(Descriptor dirFd, const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openResult(
        ::openat(dirFd, path.c_str(), O_RDONLY | O_CLOEXEC | (finalSymlink == FinalSymlink::Follow ? 0 : O_NOFOLLOW)));
}

PosixStat fstat(Descriptor fd)
{
    PosixStat st;
    if (::fstat(fd, &st)) {
        throw SysError([&] { return HintFmt("getting status of %s", PathFmt(descriptorToPath(fd))); });
    }
    return st;
}

PosixStat fstatat(Descriptor dirFd, const std::filesystem::path & path)
{
    assert(!path.empty());
    PosixStat st;
    if (::fstatat(dirFd, path.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
        throw SysError([&] { return HintFmt("getting status of %s", PathFmt(descriptorToPath(dirFd) / path)); });
    }
    return st;
}

std::optional<PosixStat> maybeFstatat(Descriptor dirFd, const std::filesystem::path & path)
{
    assert(!path.empty());
    PosixStat st;
    if (::fstatat(dirFd, path.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT || errno == ENOTDIR)
            return std::nullopt;
        throw SysError([&] { return HintFmt("getting status of %s", PathFmt(descriptorToPath(dirFd) / path)); });
    }
    return st;
}

bool pathExistsAt(Descriptor dirfd, const std::filesystem::path & path)
{
    return maybeFstatat(dirfd, path).has_value();
}

static void _deletePath(
    Descriptor parentfd,
    const OsFilename & name,
    uint64_t & bytesFreed,
    std::exception_ptr & ex,
    bool forceDontChmod,
    const PosixStat & parentSt)
{
    checkInterrupt();

    auto st_ = maybeFstatat(parentfd, name.path());
    if (!st_)
        return;
    auto & st = *st_;

    if (!S_ISDIR(st.st_mode)) {
        /* We are about to delete a file. Will it likely free space? */

        switch (st.st_nlink) {
        /* Yes: last link. */
        case 1:
            bytesFreed += st.st_size;
            break;
        /* Maybe: yes, if 'auto-optimise-store' or manual optimisation
           was performed. Instead of checking for real let's assume
           it's an optimised file and space will be freed.

           In worst case we will double count on freed space for files
           with exactly two hardlinks for unoptimised packages.
         */
        case 2:
            bytesFreed += st.st_size;
            break;
        /* No: 3+ links. */
        default:
            break;
        }
    }

    if (S_ISDIR(st.st_mode)) {
        const auto PERM_MASK = S_IRUSR | S_IWUSR | S_IXUSR;
        const bool needsPermissionChange = !forceDontChmod && ((st.st_mode & PERM_MASK) != PERM_MASK);
        /* Make the directory accessible, but only if we really need to. */
        if (needsPermissionChange)
            try {
                unix::fchmodatTryNoFollow(parentfd, OsCanonPath{name}, st.st_mode | PERM_MASK);
            } catch (SysError & e) {
                e.addTrace(
                    {},
                    "while making directory %1% accessible for deletion",
                    PathFmt(descriptorToPath(parentfd) / name.path()));
                if (e.errNo == EOPNOTSUPP)
                    e.addTrace(
                        {},
                        "%1% is now a symlink, expected directory",
                        PathFmt(descriptorToPath(parentfd) / name.path()));
                throw;
            }

        int fd = openat(parentfd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd == -1)
            throw SysError("opening directory %1%", PathFmt(descriptorToPath(parentfd) / name.path()));
        AutoCloseDir dir(fdopendir(fd));
        if (!dir)
            throw SysError("opening directory %1%", PathFmt(descriptorToPath(parentfd) / name.path()));

        struct dirent * dirent;
        while (errno = 0, dirent = readdir(dir.get())) { /* sic */
            checkInterrupt();
            std::string childName = dirent->d_name;
            if (childName == "." || childName == ".." || st.st_dev != parentSt.st_dev)
                continue;
            _deletePath(dirfd(dir.get()), OsFilename::fromPathAsserting(childName), bytesFreed, ex, forceDontChmod, st);
        }
        if (errno)
            throw SysError("reading directory %1%", PathFmt(descriptorToPath(parentfd) / name.path()));
    }

    int flags = S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0;
    if (unlinkat(parentfd, name.c_str(), flags) == -1) {
        if (errno == ENOENT)
            return;
        try {
            throw SysError("cannot unlink %1%", PathFmt(descriptorToPath(parentfd) / name.path()));
        } catch (...) {
            if (!ex)
                ex = std::current_exception();
            else
                ignoreExceptionExceptInterrupt();
        }
    }
}

void deletePathAt(Descriptor dirfd, const std::filesystem::path & path, uint64_t & bytesFreed)
{
    bytesFreed = 0;
    auto parentDirPath = path.parent_path();
    assert(parentDirPath != path);

    /* It's ok to follow symlinks in the parent since we only need to
       ensure that there's no TOCTOU when traversing inside the path. */
    AutoCloseFD parentFd;
    Descriptor rawParentFd;
    if (!path.parent_path().empty()) {
        auto dirfdOrError = openDirectoryAt(dirfd, parentDirPath, FinalSymlink::Follow);
        if (!dirfdOrError) {
            if (errno == ENOENT)
                return;
            throw SysError(
                dirfdOrError.error(), "opening directory %s", PathFmt(descriptorToPath(dirfd) / parentDirPath));
        }
        parentFd = std::move(dirfdOrError).value();
        rawParentFd = parentFd.get();
    } else
        rawParentFd = dirfd;

    std::exception_ptr ex;

    /* Whether directories don't need to be made writable/readable/traversable
       for them to be emptied. */
    bool forceDontChmod = false;

#ifdef __APPLE__
    /* Root can traverse and recursively remove unreadable, non-executable and
       non-writable directories on Darwin. App Management can deny changing a
       launched app bundle's mode even when deleting the bundle is allowed. */
    if (::geteuid() == 0)
        forceDontChmod = true;
#elif defined(__linux__)
    /* UID 0 alone does not guarantee permission to bypass directory modes.
       Query the calling thread, and keep chmod if the query fails. */
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3, .pid = 0};
    __user_cap_data_struct caps[_LINUX_CAPABILITY_U32S_3]{};
    if (::syscall(SYS_capget, &header, caps) == 0)
        forceDontChmod = caps[CAP_TO_INDEX(CAP_DAC_OVERRIDE)].effective & CAP_TO_MASK(CAP_DAC_OVERRIDE);
#endif

    auto st = nix::fstat(rawParentFd);
    _deletePath(rawParentFd, OsFilename::fromPathAsserting(path.filename()), bytesFreed, ex, forceDontChmod, st);

    if (ex)
        std::rethrow_exception(ex);
}

void deletePathAt(Descriptor dirfd, const std::filesystem::path & path)
{
    uint64_t dummy;
    deletePathAt(dirfd, path, dummy);
}

std::pair<AutoCloseFD, OsFilename>
safeParentDirectory(Descriptor dirFd, const std::filesystem::path & path, bool beneath)
{
    assert(path != path.parent_path());
    auto parent = path.parent_path();
    auto child = OsFilename::fromPathAsserting(path.filename());

    auto parentFdResult = [&]() {
        if (!parent.empty()) {
            if (beneath) {
                return openFileEnsureBeneathNoSymlinks(
                    dirFd, OsCanonPath::fromPathAsserting(parent), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
            } else {
                return openDirectoryAt(dirFd, parent);
            }
        } else
            return openDirectoryAt(dirFd, ".");
    }();
    AutoCloseFD parentFd = valueOr(
        std::move(parentFdResult),
        NIX_THROW_NATIVE_SYS_ERROR_HANDLER("opening directory %s", PathFmt(descriptorToPath(dirFd) / parent)));

    PosixStat st = fstat(parentFd.get());
    if (st.st_uid != geteuid())
        throw Error(
            "invalid ownership on parent %s of %s: %d",
            PathFmt(descriptorToPath(parentFd.get())),
            PathFmt(child.path()),
            st.st_uid);
    if (st.st_gid != getegid())
        throw Error(
            "invalid group on parent %s of %s: %d",
            PathFmt(descriptorToPath(parentFd.get())),
            PathFmt(child.path()),
            st.st_gid);
    if (st.st_mode & (S_IWGRP | S_IWOTH))
        throw Error(
            "invalid permissions on parent %s of %s: %o",
            PathFmt(descriptorToPath(parentFd.get())),
            PathFmt(child.path()),
            st.st_mode);

    return {std::move(parentFd), child};
}

void movePathAt(
    Descriptor srcFd, const std::filesystem::path & src, Descriptor dstFd, const std::filesystem::path & dst)
{
    /* First just try a rename. There is no safe path ownership
       concern in this case because the rename is atomic. */
    if (!::renameat(srcFd, src.c_str(), dstFd, dst.c_str()))
        return;

    /* EACCES means we just need to change the mode, so continue */
    if (errno != EACCES)
        throw SysError(
            "renaming %1% to %2%", PathFmt(descriptorToPath(srcFd) / src), PathFmt(descriptorToPath(dstFd) / dst));

    auto [parentFd, child] = safeParentDirectory(srcFd, src);
    const PosixStat st = fstatat(parentFd.get(), child.path());
    if (!::geteuid() || !S_ISDIR(st.st_mode) || (st.st_mode & S_IWUSR))
        /* we got EACCES but the thing we'd fix doesn't appear to be
           the problem */
        throw SysError(
            EACCES,
            "renaming %1% to %2%",
            PathFmt(descriptorToPath(srcFd) / src),
            PathFmt(descriptorToPath(dstFd) / dst));

    struct ModeGuard
    {
        AutoCloseFD fd;
        struct stat st;
        ModeGuard(ModeGuard &&) = default;
        ModeGuard(AutoCloseFD fd, struct stat st)
            : fd(std::move(fd))
            , st(st) {};

        ~ModeGuard()
        {
            try {
                reset();
            } catch (...) {
                ignoreExceptionInDestructor();
            }
        };

        void reset()
        {
            if (fd && ::fchmod(fd.get(), st.st_mode)) {
                fd.close();
                throw SysError("setting permissions on %s", PathFmt(descriptorToPath(fd.get())));
            }
            fd.close();
        };
    };

    /* We only need to open a file descriptor because we need to
       change the mode back after making it writable and won't be
       sure which path it will be at (plus the destination is not
       necessarily safely owned). But if we don't have read
       permission, we can't open the file. Since we only need the
       FD because we're changing the mode anyway, we can just add
       the readable bit too. That way we don't need anything like
       O_PATH and the portability issues that come with it. */
    if (::fchmodat(parentFd.get(), child.c_str(), st.st_mode | S_IRUSR | S_IWUSR, AT_SYMLINK_NOFOLLOW))
        throw SysError("getting status of %s", PathFmt(descriptorToPath(parentFd.get()) / child.path()));
    auto fd = ::openat(parentFd.get(), child.c_str(), O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
    if (!fd)
        throw SysError("opening %s", PathFmt(descriptorToPath(srcFd) / src));
    ModeGuard modeGuard(std::move(fd), st);

    if (::renameat(parentFd.get(), child.c_str(), dstFd, dst.c_str()))
        throw SysError(
            "renaming %1% to %2%",
            PathFmt(descriptorToPath(parentFd.get()) / child.path()),
            PathFmt(descriptorToPath(dstFd) / dst));

    modeGuard.reset();
}

} // namespace nix
