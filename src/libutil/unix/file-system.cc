#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <unistd.h>

#include "nix/util/file-system.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/finally.hh"
#include "nix/util/signals.hh"
#include "nix/util/util.hh"
#include "nix/util/system-error.hh"

#include "util-unix-config-private.hh"
#include "unix/unix-modes.hh"
#include "unix/xdg-dirs.hh"
#include "../file-descriptor-private.hh"

namespace nix {

Result<AutoCloseFD, NativeError> openDirectory(const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openDirectoryAt(AT_FDCWD, path, finalSymlink);
}

Result<AutoCloseFD, NativeError> openDirectoryTraversable(const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openDirectoryTraversableAt(AT_FDCWD, path, finalSymlink);
}

Result<AutoCloseFD, NativeError> openFileReadonly(const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openFileReadonlyAt(AT_FDCWD, path, finalSymlink);
}

Result<AutoCloseFD, NativeError>
openNewFileForWrite(const std::filesystem::path & path, mode_t mode, OpenNewFileForWriteParams params)
{
    auto flags = (params.writeOnly ? O_WRONLY : O_RDWR) | O_CREAT | O_CLOEXEC;
    if (params.truncateExisting) {
        flags |= O_TRUNC;
        if (!params.followSymlinksOnTruncate)
            flags |= O_NOFOLLOW;
    } else {
        flags |= O_EXCL; /* O_CREAT | O_EXCL already ensures that symlinks are not followed. */
    }
    return openResult(::open(path.c_str(), flags, mode));
}

std::optional<std::filesystem::path> descriptorToDetectedPath(Descriptor fd)
{
#if defined(__linux__)
    try {
        return readLink("/proc/self/fd/" + std::to_string(fd));
    } catch (SystemError &) {
    }
#elif HAVE_F_GETPATH
    /* F_GETPATH requires PATH_MAX buffer per POSIX */
    char buf[PATH_MAX];
    if (fcntl(fd, F_GETPATH, buf) != -1)
        return buf;
#endif
    return std::nullopt;
}

static bool descriptorStatCheck(Descriptor fd, const std::filesystem::path & p)
{
    auto fdSt = nix::fstat(fd);
    auto pSt = nix::maybeLstat(p);
    return pSt && fdSt.st_ino == pSt->st_ino && fdSt.st_dev == pSt->st_dev;
}

std::filesystem::path descriptorToPath(Descriptor fd)
{
    // This function is used a lot when constructing SysError, so
    // errno should not be altered.
    int savedErrno = errno;
    Finally restore_errno = [savedErrno]() { errno = savedErrno; };

    if (fd == STDIN_FILENO)
        return "<stdin>";
    if (fd == STDOUT_FILENO)
        return "<stdout>";
    if (fd == STDERR_FILENO)
        return "<stderr>";

    /* Fallback for unknown fd or unsupported platform */
    return descriptorToDetectedPath(fd)
        .transform([&](auto p) {
            try {
                if (descriptorStatCheck(fd, p))
                    return p;
            } catch (SystemError &) {
            }
            return "<foreign-path>" / p.relative_path();
        })
        .value_or("<fd " + std::to_string(fd) + ">");
}

std::optional<std::filesystem::path> descriptorToPathChecked(Descriptor fd)
{
    return descriptorToDetectedPath(fd).and_then([&](auto p) -> std::optional<std::filesystem::path> {
        if (descriptorStatCheck(fd, p))
            return p;
        else
            return std::nullopt;
    });
}

std::filesystem::path descriptorToPathThrowing(Descriptor fd)
{
    auto p = descriptorToPathChecked(fd);
    if (!p)
        throw Error("cannot find path for file descriptor '%1%' (guess: %2%)", fd, PathFmt(descriptorToPath(fd)));
    return *p;
}

std::filesystem::path defaultTempDir()
{
    return getEnvOsNonEmpty("TMPDIR").value_or("/tmp");
}

void checkNotWorldWritable(std::filesystem::path path)
{
    while (true) {
        auto st = lstat(path);
        if ((st.st_mode & S_IWOTH) || S_ISLNK(st.st_mode))
            throw Error("Path %s is world-writable or a symlink. That's not allowed for security.", PathFmt(path));
        if (path == path.parent_path())
            break;
        path = path.parent_path();
    }
}

/*
 * Doesn't have the same type of fallback behavior as the other XDG
 * dir functions, so let's just keep this here for now
 */
static std::filesystem::path xdgRuntimeDir()
{
    auto xdgDir = getEnv("XDG_RUNTIME_DIR");
    if (xdgDir) {
        std::filesystem::path xdgDirPath{*xdgDir};
        if (!xdgDirPath.is_absolute())
            throw Error("XDG_RUNTIME_DIR path %s is not absolute", PathFmt(xdgDirPath));
        return *xdgDir;
    } else {
        return unix::xdg::getCacheHome();
    }
}

/*
 * RUNTIME_DIRECTORY is a systemd variable with a list of directories.
 */
static std::vector<std::filesystem::path> runtimeDirectories()
{
    std::vector<std::filesystem::path> result;
    if (auto dirs = getEnv("RUNTIME_DIRECTORY")) {
        auto tokens = tokenizeString<std::vector<std::string>>(*dirs, ":");
        for (auto & token : tokens) {
            std::filesystem::path p{token};
            if (!p.is_absolute())
                throw Error("RUNTIME_DIRECTORY element %s is not absolute", PathFmt(p));
            result.push_back(std::filesystem::path{token});
        }
    }
    return result;
}

std::filesystem::path runtimeDirectory()
{
    auto path = []() {
        auto runtimeDirs = runtimeDirectories();
        if (auto p = runtimeDirs.begin(); p != runtimeDirs.end())
            return *p;
        else
            return xdgRuntimeDir();
    }() / "nix-runtime";
    createDirs(path);
    checkNotWorldWritable(path);
    return path;
}

PosixStat lstat(const std::filesystem::path & path)
{
    PosixStat st;
    if (::lstat(path.c_str(), &st))
        throw SysError("getting status of %s", PathFmt(path));
    return st;
}

std::optional<PosixStat> maybeLstat(const std::filesystem::path & path)
{
    std::optional<PosixStat> st{std::in_place};
    if (::lstat(path.c_str(), &*st)) {
        if (errno == ENOENT || errno == ENOTDIR)
            return std::nullopt;
        throw SysError("getting status of %s", PathFmt(path));
    }
    return st;
}

void setWriteTime(
    const std::filesystem::path & path, time_t accessedTime, time_t modificationTime, std::optional<bool> optIsSymlink)
{
    // Would be nice to use std::filesystem unconditionally, but
    // doesn't support access time just modification time.
    //
    // System clock vs File clock issues also make that annoying.
#if HAVE_UTIMENSAT && HAVE_DECL_AT_SYMLINK_NOFOLLOW
    struct timespec times[2] = {
        {
            .tv_sec = accessedTime,
            .tv_nsec = 0,
        },
        {
            .tv_sec = modificationTime,
            .tv_nsec = 0,
        },
    };
    if (utimensat(AT_FDCWD, path.c_str(), times, AT_SYMLINK_NOFOLLOW) == -1)
        throw SysError("changing modification time of %s (using `utimensat`)", PathFmt(path));
#else
    struct timeval times[2] = {
        {
            .tv_sec = accessedTime,
            .tv_usec = 0,
        },
        {
            .tv_sec = modificationTime,
            .tv_usec = 0,
        },
    };
#  if HAVE_LUTIMES
    if (lutimes(path.c_str(), times) == -1)
        throw SysError("changing modification time of %s", PathFmt{path});
#  else
    bool isSymlink = optIsSymlink ? *optIsSymlink : nix::isSymlink(path);

    if (!isSymlink) {
        if (utimes(path.c_str(), times) == -1)
            throw SysError("changing modification time of %s (not a symlink)", PathFmt{path});
    } else {
        throw Error("Cannot change modification time of symlink %s", PathFmt{path});
    }
#  endif
#endif
}

void deletePath(const std::filesystem::path & path)
{
    uint64_t dummy;
    deletePath(path, dummy);
}

void deletePath(const std::filesystem::path & path, uint64_t & bytesFreed)
{
    assert(path.is_absolute());
    deletePathAt(AT_FDCWD, path, bytesFreed);
}

void chown(const std::filesystem::path & path, uid_t owner, gid_t group)
{
    if (::chown(path.c_str(), owner, group) == -1)
        throw SysError("changing ownership of %s", PathFmt(path));
}

void movePath(const std::filesystem::path & src, const std::filesystem::path & dst)
{
    movePathAt(AT_FDCWD, src, AT_FDCWD, dst);
}

void renameFile(const std::filesystem::path & src, const std::filesystem::path & dst)
{
    if (::rename(src.c_str(), dst.c_str()) == -1)
        throw SysError("renaming %1% to %2%", PathFmt(src), PathFmt(dst));
}

void createDir(const std::filesystem::path & path, mode_t mode)
{
    if (::mkdir(path.c_str(), mode) == -1)
        throw SysError("creating directory %s", PathFmt(path));
}

} // namespace nix
