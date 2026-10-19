#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/local-fs-store.hh"
#include "nix/store/restricted-store.hh"

namespace nix {

struct LocalSettings;

/**
 * This type exists to cut down @ref Store to what @ref DerivationBuilder
 * actually needs. This serves two purposes:
 *
 * - Modularity: Now we better understand the requirements different
 *   components impose on one another. Conversely, @ref Store is more
 *   or less the union of many interfaces' requirements, so it obscures
 *   the division of labor to require it everywhere.
 *
 * - FFI: we cannot make a full @ref LocalStore with everything
 *   (including building, which uses this!) from FFI, but we do have a
 *   chance of making something that just has the methods we actually
 *   need from @ref LocalStore.
 */
struct BuildingStore : virtual StoreDirConfig, virtual RealPathStore, virtual PathInfoStore
{
    virtual ~BuildingStore();

    virtual std::filesystem::path getBuildDir() const = 0;

    virtual const LocalSettings & getLocalSettings() const = 0;

    /**
     * Make the store that recursive-Nix daemon connections talk to.
     */
    virtual ref<Store> makeRecursiveNixStore(RestrictionContext & ctx) = 0;

    struct RealWriteCap
    {
        virtual ~RealWriteCap();
    };

    virtual std::unique_ptr<RealWriteCap>
    directWriteAccess(const StorePathSet & paths, const std::string & waitMsg = "", bool wait = true) = 0;

    /**
     * A store-friendly directory to write files to.
     */
    struct ScratchDir
    {
        virtual ~ScratchDir();

        /**
         * A file descriptor referring to the directory.
         */
        virtual const AutoCloseFD & fd() const = 0;
    };

    /**
     * Create a store-friendly @ref ScratchDir.
     */
    virtual std::unique_ptr<ScratchDir> scratchStoreDir() = 0;
};

} // namespace nix
