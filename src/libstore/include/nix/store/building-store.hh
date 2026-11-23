#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/local-fs-store.hh"
#include "nix/store/restricted-store.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/repair-flag.hh"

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

    struct ScratchDir;

    /**
     * A reference to a file from a @ref ScratchDir, which can be used
     * to traverse that recursive file hierarchy, such that every file
     * is frozen from modification by other users before it is
     * visited.
     */
    struct Freezer
    {
        virtual ~Freezer();

        /**
         * Add hooks to call when visiting files.
         */
        virtual void addHooks(std::shared_ptr<RestoreSinkHooks> hooks) = 0;

        /**
         * Add a sink to stream the file hierarchy's NAR serialisation
         * to. Adds additional cost for the traversal to read the
         * contents of every file.
         */
        virtual void addSink(Sink & sink) = 0;

        /**
         * Execute the traversal, calling hooks on visited files, and
         * streaming the NAR serialisation if any sinks were added.
         */
        virtual std::pair<std::unique_ptr<ScratchDir>, OsFilename> execute() = 0;
    };

    /**
     * A store-friendly directory to write files to. Files in this
     * directory can be efficiently added to the store with @ref
     * addToStoreFromFS.
     */
    struct ScratchDir
    {
        virtual ~ScratchDir();

        /**
         * A file descriptor referring to the directory.
         */
        virtual const AutoCloseFD & fd() const = 0;

        /**
         * Create a @ref Freezer for a given path in the directory.
         *
         * @param uidRange When present, the freezer will throw an
         * error if it visits a file owned by a UID outside of this
         * range.
         */
        virtual std::unique_ptr<Freezer> freeze(
            const OsCanonPath & path
#ifndef _WIN32
            ,
            std::optional<std::pair<uid_t, uid_t>> uidRange
#endif
            ) = 0;

        /**
         * Disable auto-deletion of the directory. This is purely for
         * exploratory purposes; the directory should still be
         * considered an invalid path that's prone to being deleted by
         * the store after this object is destroyed.
         */
        virtual void leak() = 0;
    };

    /**
     * Create a scratch directory under a parent directory determined
     * by the build-dir setting. This should not be used with @ref
     * addToStoreFromFS.
     */
    virtual std::unique_ptr<ScratchDir> scratchBuildDir() = 0;

    /**
     * Create a @ref ScratchDir suitable for adding files to the
     * store with @ref addToStoreFromFS.
     */
    virtual std::unique_ptr<ScratchDir> scratchStoreDir() = 0;

    /**
     * Information about paths being added to the store with @ref
     * addToStoreFromFS.
     */
    struct ScratchPathInfo
    {
        /**
         * The freezer pointing to the file to add to the
         * store. Configure this with hooks / sinks to scan the output
         * for information in the same file traversal pass that the
         * store uses to freeze its contents and calculate its hashes.
         */
        Freezer & freezer;

        /**
         * For content addressed paths, the serialisation method and
         * hash algorithm used.
         */
        std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> caDetails;

        /**
         * For self-referencing content addressed paths, the part of
         * the path to mask out when calculating the CA hash.
         */
        std::optional<std::string_view> maskedPart;
    };

    /**
     * Add paths to the store from a @ref Freezer.
     *
     * @param scratchPaths Information about paths being added to the
     * store, keyed by an arbitrary string name.
     *
     * @param repair Whether existing paths should be replaced with
     * repaired contents.
     *
     * @param getInfos Callback to produce the @ref ValidPathInfo for
     * paths. It may return a subset of the input paths to prevent the
     * others from being registered. It is called with a map
     * containing the NAR hashes and CA hashes that the store
     * calculated for each path during freezing. The @ref
     * ValidPathInfo returned for each path will be checked for
     * consistency with the store's own calculations.
     */
    virtual std::map<std::string, ValidPathInfo> addToStoreFromFS(
        std::map<std::string, ScratchPathInfo> scratchPaths,
        RepairFlag repair,
        std::function<std::map<std::string, ValidPathInfo>(
            const std::map<std::string, std::pair<HashResult, std::optional<ContentAddress>>> &)> getInfos) = 0;
};

} // namespace nix
