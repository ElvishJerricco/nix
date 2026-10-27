#pragma once

#include "unix-derivation-builder-impl.hh"
#include "chroot.hh"

namespace nix {

struct ChrootDerivationBuilder : virtual UnixDerivationBuilderImpl
{
private:
    void anchor() override;
public:
    ChrootDerivationBuilder(
        std::shared_ptr<BuildingStore> store,
        std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
        DerivationBuilderParams params)
        : UnixDerivationBuilderImpl{store, std::move(miscMethods), std::move(params)}
    {
    }

    /**
     * The chroot root directory.
     */
    std::filesystem::path chrootRootDir;
    std::filesystem::path rootChildDir;

    /**
     * RAII cleanup for the chroot directory.
     */
    std::unique_ptr<BuildingStore::ScratchDir> chrootScratchDir = nullptr;

    PathsInChroot pathsInChroot;

    inline bool buildsInRealStore() override
    {
        return false;
    }

    void setBuildTmpDir() override;

    std::filesystem::path tmpDirInSandbox() override;

    virtual gid_t sandboxGid();

    void prepareSandbox() override;

    Strings getPreBuildHookArgs() override;

    void cleanupBuild(bool force) override;

    std::pair<std::filesystem::path, std::filesystem::path> addDependencyPrep(const StorePath & path);

protected:
    std::unique_ptr<Activity> directWriteAccess() override;

    void deleteOutput(const std::string & outputName) override;

    std::pair<std::unique_ptr<BuildingStore::ScratchDir>, std::map<std::string, OsCanonPath>>
    moveOutputsToScratchDir() override;
};

} // namespace nix
