#include "nix/util/callback.hh"
#include "nix/store/building-store.hh"
#include "nix/store/gc-store.hh"
#include "nix/store/indirect-root-store.hh"
#include "nix/store/local-fs-store.hh"
#include "nix/store/local-store.hh"
#include "nix/store/store-registration.hh"

using namespace nix;

namespace store_plugin {

struct MyLocalStoreConfig : std::enable_shared_from_this<MyLocalStoreConfig>, virtual StoreConfig
{
private:
    void anchor() override;

public:
    ref<LocalStoreConfig> localStoreConfig;

    MyLocalStoreConfig(const std::filesystem::path & path, const StoreReference::Params & params)
        : StoreConfig(params, FilePathType::Native)
        , localStoreConfig(make_ref<LocalStoreConfig>(path, params)) {};

    MyLocalStoreConfig(const StoreReference::Params & params)
        : StoreConfig(params, FilePathType::Native)
        , localStoreConfig(make_ref<LocalStoreConfig>(params)) {};

    static StringSet uriSchemes()
    {
        return {"mystore"};
    }

    static std::string name()
    {
        return "My Store";
    };

    ref<Store> openStore() const override;

    bool getReadOnly() const override
    {
        return localStoreConfig->getReadOnly();
    };

    StoreReference getReference() const override
    {
        auto r = localStoreConfig->getReference();
        r.variant = StoreReference::Specified{.scheme = "mystore"};
        return r;
    };
};

void MyLocalStoreConfig::anchor() {};

class MyLocalStore : public virtual Store, public virtual BuildingStore
{
    void anchor() override;

    ref<const MyLocalStoreConfig> config;
    ref<LocalStore> localStore;
public:
    MyLocalStore(ref<const MyLocalStoreConfig> config)
        : Store{*config}
        , config(config)
        , localStore(make_ref<LocalStore>(config->localStoreConfig)) {};

    bool isValidPathUncached(const StorePath & path) override
    {
        return localStore->isValidPathUncached(path);
    };

    StorePathSet queryValidPaths(const StorePathSet & paths, SubstituteFlag maybeSubstitute = NoSubstitute) override
    {
        return localStore->queryValidPaths(paths, maybeSubstitute);
    };

    StorePathSet queryAllValidPaths() override
    {
        return localStore->queryAllValidPaths();
    };

    void queryPathInfoUncached(
        const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept override
    {
        return localStore->queryPathInfoUncached(path, std::move(callback));
    };

    void queryReferrers(const StorePath & path, StorePathSet & referrers) override
    {
        return localStore->queryReferrers(path, referrers);
    };

    StorePathSet queryValidDerivers(const StorePath & path) override
    {
        return localStore->queryValidDerivers(path);
    };

    std::map<std::string, std::optional<StorePath>>
    queryStaticPartialDerivationOutputMap(const StorePath & path) override
    {
        return localStore->queryStaticPartialDerivationOutputMap(path);
    };

    std::optional<StorePath>
    queryStaticPartialDerivationOutput(const StorePath & path, const std::string & outputName) override
    {
        return localStore->queryStaticPartialDerivationOutput(path, outputName);
    };

    std::optional<StorePath> queryPathFromHashPart(const std::string & hashPart) override
    {
        return localStore->queryPathFromHashPart(hashPart);
    };

    bool pathInfoIsUntrusted(const ValidPathInfo & info) override
    {
        return localStore->pathInfoIsUntrusted(info);
    };

    bool realisationIsUntrusted(const Realisation & realisation) override
    {
        return localStore->realisationIsUntrusted(realisation);
    };

    void addToStore(const ValidPathInfo & info, Source & source, RepairFlag repair, CheckSigsFlag checkSigs) override
    {
        return localStore->addToStore(info, source, repair, checkSigs);
    };

    StorePath addToStoreFromDump(
        Source & dump,
        std::string_view name,
        FileSerialisationMethod dumpMethod,
        ContentAddressMethod hashMethod,
        HashAlgorithm hashAlgo,
        const StorePathSet & references,
        RepairFlag repair) override
    {
        return localStore->addToStoreFromDump(dump, name, dumpMethod, hashMethod, hashAlgo, references, repair);
    };

    void addTempRoots(const StorePathSet & paths) override
    {
        return localStore->addTempRoots(paths);
    };

    ref<SourceAccessor> getFSAccessor(bool requireValidPath = true) override
    {
        return localStore->getFSAccessor(requireValidPath);
    };

    std::shared_ptr<SourceAccessor> getFSAccessor(const StorePath & path, bool requireValidPath = true) override
    {
        return localStore->getFSAccessor(path, requireValidPath);
    };

    std::filesystem::path getRealStoreDir() const override
    {
        return localStore->getRealStoreDir();
    };

    std::string getID() const override
    {
        return localStore->getID();
    };

    void optimiseStore() override
    {
        return localStore->optimiseStore();
    };

    bool verifyStore(bool checkContents, RepairFlag repair) override
    {
        return localStore->verifyStore(checkContents, repair);
    };

    unsigned int getProtocol() override
    {
        return localStore->getProtocol();
    };

    std::optional<TrustedFlag> isTrustedClient() override
    {
        return localStore->isTrustedClient();
    };

    void addSignatures(const StorePath & storePath, const std::set<Signature> & sigs) override
    {
        return localStore->addSignatures(storePath, sigs);
    };

    void registerDrvOutputUnchecked(const Realisation & info) override
    {
        return localStore->registerDrvOutputUnchecked(info);
    };

    void registerDrvOutput(const Realisation & info, CheckSigsFlag checkSigs) override
    {
        return localStore->registerDrvOutput(info, checkSigs);
    };

    void queryRealisationUncached(
        const DrvOutput & output, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept override
    {
        return localStore->queryRealisationUncached(output, std::move(callback));
    };

    std::optional<std::string> getVersion() override
    {
        return localStore->getVersion();
    };

    std::unique_ptr<ScratchDir> scratchBuildDir() override
    {
        return localStore->scratchBuildDir();
    };

    const LocalSettings & getLocalSettings() const override
    {
        return localStore->getLocalSettings();
    };

    ref<Store> makeRecursiveNixStore(RestrictionContext & ctx) override
    {
        return localStore->makeRecursiveNixStore(ctx);
    };

    std::unique_ptr<BuildingStore::RealWriteCap>
    directWriteAccess(const StorePathSet & paths, const std::string & waitMsg = "", bool wait = true) override
    {
        return localStore->directWriteAccess(paths, waitMsg, wait);
    };

    std::unique_ptr<ScratchDir> scratchStoreDir() override
    {
        return localStore->scratchStoreDir();
    };

    std::map<std::string, ValidPathInfo> addToStoreFromFS(
        std::map<std::string, ScratchPathInfo> scratchPaths,
        RepairFlag repair,
        std::function<std::map<std::string, ValidPathInfo>(
            const std::map<std::string, std::pair<HashResult, std::optional<ContentAddress>>> &)> getInfos) override
    {
        return localStore->addToStoreFromFS(scratchPaths, repair, getInfos);
    };
};

void MyLocalStore::anchor() {};

ref<Store> MyLocalStoreConfig::openStore() const
{
    return make_ref<MyLocalStore>(ref{shared_from_this()});
};

static RegisterStoreImplementation<MyLocalStoreConfig> regLocalStore;

} // namespace store_plugin
