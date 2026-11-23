#include "chroot-derivation-builder.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/os-canon-path.hh"
#include <fcntl.h>
#include <unistd.h>

#include "nix/util/logging.hh"

namespace nix {

void ChrootDerivationBuilder::anchor() {}

std::unique_ptr<Activity> ChrootDerivationBuilder::directWriteAccess()
{
    return nullptr;
}

void ChrootDerivationBuilder::setBuildTmpDir()
{
    /* If sandboxing is enabled, put the actual TMPDIR underneath
       an inaccessible root-owned directory, to prevent outside
       access.

       On macOS, we don't use an actual chroot, so this isn't
       possible. Any mitigation along these lines would have to be
       done directly in the sandbox profile. */
    UnixDerivationBuilderImpl::setBuildTmpDir();
    assert(!tmpDir.empty());
    tmpDir = tmpDir / "build";
    createDir(tmpDir, 0700);
}

std::filesystem::path ChrootDerivationBuilder::tmpDirInSandbox()
{
    /* In a sandbox, for determinism, always use the same temporary
       directory. */
    return store->getLocalSettings().sandboxBuildDir.get();
}

gid_t ChrootDerivationBuilder::sandboxGid()
{
    return buildUser->getGID();
}

void ChrootDerivationBuilder::prepareSandbox()
{
    chrootScratchDir = store->scratchStoreDir();
    assert(chrootScratchDir);
    /* TODO: We should really do all the chroot setup by FD, but we
       would need greater coordination with the ScratchDir on linux
       due to namespaces (what about other platforms? can an FD be
       used to set up the freebsd sandbox without F_GETPATH?). You can
       neither bind out of nor mount into a namespace other than your
       current one, which means you can't use the FD acquired in the
       original unprivileged context for the self-bind-mount of the
       dir in the child namespace. We essentially need a
       ScratchDir::open_tree operation to fix this, but that won't
       help on kernels that don't support open_tree.

       (Note: Implementation details in case anyone wants to implement
       that: open_tree doesn't fix things on its own because you still
       have to call it from the mount namespace that the FD comes
       from. The ScratchDir implementation can be responsible for
       figuring that out, and it might be in one of two
       circumstances. 1) It might have opened the FD in a namespace
       where it does have prvileges, like a child namespace, in which
       case it can simply reenter that namespace and call open_tree on
       the FD. 2) It might have opened the FD in its original
       namespace where it does not have privileges (e.g. because
       that's the easiest way to ensure descriptorToPath will help to
       make good error messages for the FD). In this case, it's not
       possible to open_tree the FD, so you have to find a way to
       convert the FD into one from a namespace where you have
       privileges. AFAICT, the *only* generic way to do that is to
       call fchdir on the FD, unshare new user and mount namespaces,
       and open_tree the CWD, which works because creating a new mount
       namespace will set the CWD to the same place as the old CWD but
       in the new mount namespace as long as the old CWD was in the
       old mount namespace. There are alternatives but they have more
       issues: unshare new namespaces and then readlink(/proc/self/FD)
       to reopen the FD in the new namespace is TOCTOU;
       name_to_handle_at doesn't work on some file systems like
       overlayfs.) */

    /* The simplest workaround is to just find the FD's path, use
       paths like we did before the introduction of ScratchDir, check
       that it's consistent in our namespace, and make sure the path's
       ancestors can't be affected by other users. */
    auto fdPath = descriptorToPathThrowing(chrootScratchDir->fd().get());
    if (buildUser)
        checkNotWorldWritable(fdPath);

    // Set up chroot parameters
    BuildChrootParams params{
        .chrootParentDir = fdPath,
        .useUidRange = drvOptions.useUidRange(drv),
        .isSandboxed = derivationType.isSandboxed(),
        .buildUser = buildUser.get(),
        .storeDir = store->getStoreDir(),
        .chownToBuilder = [this](const std::filesystem::path & path) { this->chownToBuilder(path); },
    };

    // Create the chroot
    rootChildDir = setupBuildChroot(params);
    chrootRootDir = fdPath / rootChildDir;

    // Start with the default sandbox paths
    pathsInChroot = getPathsInSandbox();

    for (auto & i : inputPaths) {
        auto p = store->printStorePath(i);
        pathsInChroot.insert_or_assign(p, ChrootPath{.source = store->toRealPath(i)});
    }

    /* If we're repairing, checking or rebuilding part of a
       multiple-outputs derivation, it's possible that we're
       rebuilding a path that is in settings.sandbox-paths
       (typically the dependencies of /bin/sh).  Throw them
       out. */
    for (auto & i : outputsAndOptPaths(drv, *store)) {
        /* If the name isn't known a priori (i.e. floating
           content-addressing derivation), the temporary location we use
           should be fresh.  Freshness means it is impossible that the path
           is already in the sandbox, so we don't need to worry about
           removing it.  */
        if (i.second.second)
            pathsInChroot.erase(store->printStorePath(*i.second.second));
    }
}

Strings ChrootDerivationBuilder::getPreBuildHookArgs()
{
    assert(!chrootRootDir.empty());
    return Strings({store->printStorePath(drvPath), chrootRootDir.native()});
}

void ChrootDerivationBuilder::deleteOutput(const std::string & outputName)
{
    assert(chrootScratchDir);
    auto scratchOutput = get(scratchOutputs, outputName);
    assert(scratchOutput);
    deletePath(chrootRootDir / std::filesystem::path{store->printStorePath(*scratchOutput)}.relative_path());
}

std::pair<std::unique_ptr<BuildingStore::ScratchDir>, std::map<std::string, OsCanonPath>>
ChrootDerivationBuilder::moveOutputsToScratchDir()
{
    assert(chrootScratchDir);
    std::map<std::string, OsCanonPath> relativePaths;
    for (auto & [outputName, scratchPath] : scratchOutputs) {
        auto relPath = OsCanonPath::fromPathAsserting(
            rootChildDir / std::filesystem::path{store->printStorePath(scratchPath)}.relative_path());
        auto optSt = maybeFstatat(chrootScratchDir->fd().get(), relPath.path());
        if (!optSt)
            throw BuildError(
                BuildResult::Failure::OutputRejected,
                "builder for '%s' failed to produce output path for output '%s' at %s",
                store->printStorePath(drvPath),
                outputName,
                PathFmt(descriptorToPath(chrootScratchDir->fd().get()) / relPath.path()));
        relativePaths.insert_or_assign(outputName, relPath);
    }
    /* The chroot's store dir isn't going to be needed as a store
       anymore, so we can chown/chmod it to statisfy
       safeParentDirectory here, rather than moving to a new path. */
    auto storeDir = rootChildDir / std::filesystem::path(store->getStoreDir()).relative_path();
    if (::fchownat(chrootScratchDir->fd().get(), storeDir.c_str(), ::geteuid(), ::getegid(), AT_SYMLINK_NOFOLLOW))
        throw SysError("changing ownership of %s", PathFmt(descriptorToPath(chrootScratchDir->fd().get()) / storeDir));
    if (::fchmodat(chrootScratchDir->fd().get(), storeDir.c_str(), 0700, AT_SYMLINK_NOFOLLOW))
        throw SysError("changing ownership of %s", PathFmt(descriptorToPath(chrootScratchDir->fd().get()) / storeDir));
    return std::make_pair(std::move(chrootScratchDir), relativePaths);
}

void ChrootDerivationBuilder::cleanupBuild(bool force)
{
    if (!force && settings.keepFailed && chrootScratchDir) {
        printInfo("note: keeping chroot directory %s", PathFmt(descriptorToPath(chrootScratchDir->fd().get())));
        chrootScratchDir->leak();
    }

    chrootScratchDir.reset(); /* this runs the destructor */

    UnixDerivationBuilderImpl::cleanupBuild(force);
}

std::pair<std::filesystem::path, std::filesystem::path>
ChrootDerivationBuilder::addDependencyPrep(const StorePath & path)
{
    debug("materialising '%s' in the sandbox", store->printStorePath(path));

    std::filesystem::path source = store->toRealPath(path);
    auto targetRelPath = std::filesystem::path(store->printStorePath(path)).relative_path();
    std::filesystem::path target = chrootRootDir / targetRelPath;

    if (pathExists(target)) {
        // There is a similar debug message in doBind, so only run it in this block to not have double messages.
        debug("bind-mounting %s -> %s", PathFmt(target), PathFmt(source));
        throw Error("store path '%s' already exists in the sandbox", store->printStorePath(path));
    }

    return {source, targetRelPath};
}

} // namespace nix
