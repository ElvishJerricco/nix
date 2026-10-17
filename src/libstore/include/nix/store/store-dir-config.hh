#pragma once

#include "nix/store/path.hh"
#include "nix/util/canon-path.hh"
#include "nix/util/hash.hh"
#include "nix/store/content-address.hh"
#include "nix/util/configuration.hh"

#include <map>
#include <string>
#include <variant>

namespace nix {

struct SourcePath;

struct StoreDirConfig
{
    virtual ~StoreDirConfig();

    virtual const std::string & getStoreDir() const noexcept = 0;

    // pure methods

    virtual StorePath parseStorePath(std::string_view path) const = 0;

    /**
     * Parse a store path, requiring canonical form.
     * Rejects paths with trailing or excess path separators
     *
     * @todo Try to use this as much as possible, and then rename so we
     * have `parseStorePath` and `parseStorePathNonCanonical`.
     */
    virtual StorePath parseStorePathCanonical(std::string_view path) const = 0;

    virtual std::optional<StorePath> maybeParseStorePath(std::string_view path) const = 0;

    virtual std::string printStorePath(const StorePath & path) const = 0;

    virtual StringSet printStorePathSet(const StorePathSet & path) const = 0;

    virtual std::size_t maxCanonicalStorePathLen() const noexcept = 0;

    /**
     * Display a set of paths in human-readable form (i.e., between quotes
     * and separated by commas).
     */
    /**
     * @return true if *path* is in the Nix store (but not the Nix
     * store itself).
     */
    virtual bool isInStore(std::string_view path) const = 0;

    /**
     * @return true if *path* is a store path, i.e. a direct child of the
     * Nix store.
     */
    virtual bool isStorePath(std::string_view path) const = 0;

    /**
     * Split a path like `/nix/store/<hash>-<name>/<bla>` into
     * `/nix/store/<hash>-<name>` and `/<bla>`.
     */
    virtual std::pair<StorePath, CanonPath> toStorePath(std::string_view path) const = 0;

    /**
     * Constructs a unique store path name.
     */
    virtual StorePath makeStorePath(std::string_view type, std::string_view hash, std::string_view name) const = 0;
    virtual StorePath makeStorePath(std::string_view type, const Hash & hash, std::string_view name) const = 0;

    virtual StorePath makeOutputPath(std::string_view id, const Hash & hash, std::string_view name) const = 0;

    virtual StorePath makeFixedOutputPath(std::string_view name, const FixedOutputInfo & info) const = 0;

    virtual StorePath
    makeFixedOutputPathFromCA(std::string_view name, const ContentAddressWithReferences & ca) const = 0;

    /**
     * Read-only variant of addToStore(). It returns the store
     * path for the given file system object.
     */
    virtual std::pair<StorePath, Hash> computeStorePath(
        std::string_view name,
        const SourcePath & path,
        ContentAddressMethod method = ContentAddressMethod::Raw::NixArchive,
        HashAlgorithm hashAlgo = HashAlgorithm::SHA256,
        const StorePathSet & references = {},
        PathFilter & filter = defaultPathFilter) const = 0;
};

/**
 * @todo This should just be inherited by `StoreConfig`. However, it
 * would be a huge amount of churn if `Store` didn't have these methods
 * anymore, forcing a bunch of code to go from `store.method(...)` to
 * `store.config.method(...)`.
 *
 * @todo this should not have "config" in its name, because it no longer
 * uses the configuration system for `storeDir` --- in fact, `storeDir`
 * isn't even owned, but a mere reference. But doing that rename would
 * cause a bunch of churn.
 */
struct StoreDirConfigImpl : virtual StoreDirConfig
{
    const std::string & storeDir;

    explicit StoreDirConfigImpl(const std::string & storeDir)
        : storeDir(storeDir)
    {
    }

    StoreDirConfigImpl() = delete;

    // pure methods

    const std::string & getStoreDir() const noexcept override final
    {
        return storeDir;
    };

    StorePath parseStorePath(std::string_view path) const override final;

    /**
     * Parse a store path, requiring canonical form.
     * Rejects paths with trailing or excess path separators
     *
     * @todo Try to use this as much as possible, and then rename so we
     * have `parseStorePath` and `parseStorePathNonCanonical`.
     */
    StorePath parseStorePathCanonical(std::string_view path) const override final;

    std::optional<StorePath> maybeParseStorePath(std::string_view path) const override final;

    std::string printStorePath(const StorePath & path) const override final;

    StringSet printStorePathSet(const StorePathSet & path) const override final;

    std::size_t maxCanonicalStorePathLen() const noexcept override final
    {
        /* storeDir itself must be canonical + "/" + StorePath basename. */
        return storeDir.size() + 1 + StorePath::MaxBasenameLen;
    };

    /**
     * Display a set of paths in human-readable form (i.e., between quotes
     * and separated by commas).
     */
    /**
     * @return true if *path* is in the Nix store (but not the Nix
     * store itself).
     */
    bool isInStore(std::string_view path) const override final;

    /**
     * @return true if *path* is a store path, i.e. a direct child of the
     * Nix store.
     */
    bool isStorePath(std::string_view path) const override final;

    /**
     * Split a path like `/nix/store/<hash>-<name>/<bla>` into
     * `/nix/store/<hash>-<name>` and `/<bla>`.
     */
    std::pair<StorePath, CanonPath> toStorePath(std::string_view path) const override final;

    /**
     * Constructs a unique store path name.
     */
    StorePath makeStorePath(std::string_view type, std::string_view hash, std::string_view name) const override final;
    StorePath makeStorePath(std::string_view type, const Hash & hash, std::string_view name) const override final;

    StorePath makeOutputPath(std::string_view id, const Hash & hash, std::string_view name) const override final;

    StorePath makeFixedOutputPath(std::string_view name, const FixedOutputInfo & info) const override final;

    StorePath
    makeFixedOutputPathFromCA(std::string_view name, const ContentAddressWithReferences & ca) const override final;

    /**
     * Read-only variant of addToStore(). It returns the store
     * path for the given file system object.
     */
    std::pair<StorePath, Hash> computeStorePath(
        std::string_view name,
        const SourcePath & path,
        ContentAddressMethod method = ContentAddressMethod::Raw::NixArchive,
        HashAlgorithm hashAlgo = HashAlgorithm::SHA256,
        const StorePathSet & references = {},
        PathFilter & filter = defaultPathFilter) const override final;
};

} // namespace nix
