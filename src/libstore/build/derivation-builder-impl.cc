#include "build/derivation-builder-impl.hh"
#include "build/derivation-check.hh"
#include "nix/store/globals.hh"
#include "nix/store/local-store.hh"
#include "nix/store/path-references.hh"
#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/store/restricted-store.hh"
#include "nix/util/archive.hh"
#include "nix/util/file-content-address.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/file-system.hh"
#include "nix/util/git.hh"
#include "nix/util/os-canon-path.hh"
#include "nix/util/processes.hh"
#include "nix/util/repair-flag.hh"
#include "nix/util/serialise.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/topo-sort.hh"
#include "nix/util/logging.hh"

#include <fcntl.h>
#include <exception>
#include <optional>

namespace nix {

void DerivationBuilderImpl::anchor() {}

class NotDeterministic final : public CloneableError<NotDeterministic, BuildError>
{
    void anchor() override;

public:
    template<typename... Args>
    NotDeterministic(FormatString<sizeof...(Args)> fs, const Args &... args)
        : CloneableError(BuildResult::Failure::NotDeterministic, fs, args...)
    {
        isNonDeterministic = true;
    }
};

void NotDeterministic::anchor() {}

static void handleDiffHook(
    const std::filesystem::path & diffHook,
#ifndef _WIN32
    std::optional<uid_t> uid,
    std::optional<uid_t> gid,
#endif
    const std::filesystem::path & tryA,
    const std::filesystem::path & tryB,
    const std::filesystem::path & drvPath,
    const std::filesystem::path & tmpDir)
{
    try {
        auto diffRes = runProgram(
            RunOptions{
                .spawnOptions =
                    {.program = diffHook,
                     .lookupPath = true,
                     .args = {tryA, tryB, drvPath, tmpDir},
#ifndef _WIN32
                     .uid = uid,
                     .gid = gid,
#endif
                     .chdir = "/"},
            });
        if (!statusOk(diffRes.first))
            throw ExecError(diffRes.first, "diff-hook program %s %s", PathFmt(diffHook), statusToString(diffRes.first));

        if (diffRes.second != "")
            printError(chomp(diffRes.second));
    } catch (Error & error) {
        ErrorInfo ei = error.info();
        // FIXME: wrap errors.
        ei.msg = HintFmt("diff hook execution failed: %s", ei.msg.str());
        logError(ei);
    }
}

SingleDrvOutputs DerivationBuilderImpl::registerOutputs()
{
    /* The paths that can be referenced are the input closures, the
       output paths, and any paths that have been built via recursive
       Nix calls. */
    StorePathSet referenceablePaths;
    for (auto & p : inputPaths)
        referenceablePaths.insert(p);
    for (auto & i : scratchOutputs)
        referenceablePaths.insert(i.second);
    for (auto & [p, _] : state_.lock()->addedPaths)
        referenceablePaths.insert(p);

    /* inverse map of scratchOutputs for efficient lookup */
    std::map<StorePath, std::string> scratchOutputsInverse;
    for (auto & [outputName, path] : scratchOutputs)
        scratchOutputsInverse.insert_or_assign(path, outputName);

    struct OutputFile
    {
        std::shared_ptr<BuildingStore::ScratchDir> dir;
        OsCanonPath relPath;
#ifndef _WIN32
        std::optional<std::pair<uid_t, uid_t>> uidRange;
#endif

        Descriptor rawFd() const
        {
            return dir->fd().get();
        }
    };

    std::shared_ptr<BuildingStore::ScratchDir> scratchDir;
    std::map<std::string, OutputFile> outputFiles;
    {
        std::map<std::string, OsCanonPath> movedOutputs;
        std::tie(scratchDir, movedOutputs) = moveOutputsToScratchDir();
        assert(scratchDir);
        for (auto & [outputName, relPath] : movedOutputs) {
            outputFiles.emplace(
                outputName,
                OutputFile{
                    .dir = scratchDir,
                    .relPath = relPath,
#ifndef _WIN32
                    .uidRange = buildUser ? std::optional(buildUser->getUIDRange()) : std::nullopt,
#endif
                });
        }
    }

    std::map<std::string, StorePath> selfReferencedCAPaths;

    StringSet wanted;

    // OUTPUT REWRITES
    {
        StringMap outputRewrites;

        auto rewriteRefs = [&outputRewrites](const StorePathSet & refs) -> StorePathSet {
            StorePathSet rewrittenRefs;
            for (auto & r : refs) {
                auto name = r.name();
                auto origHash = std::string{r.hashPart()};
                if (auto outputRewrite = get(outputRewrites, origHash)) {
                    std::string newRef = *outputRewrite;
                    newRef += '-';
                    newRef += name;
                    rewrittenRefs.insert(StorePath{newRef});
                } else {
                    rewrittenRefs.insert(r);
                }
            }
            return rewrittenRefs;
        };

        StringSet outputsToSort;

        /* DOES NOT include self-references as referrers. This
           includes outputs that need to have their hash calculated
           eagerly because their floating CA path CAUSES other outputs
           to be rewritten. */
        StringSet outputsWithReferrers;
        /* DOES include self-references. This includes outputs that
           need to be rewritten either because it references paths
           that must be renamed or because we assume it does to avoid
           scanning. */
        StringSet outputsWithReferences;

        /* First, assemble statically known information. */
        for (auto & [outputName, output] : drv.outputs) {
            auto optScratchPath = get(scratchOutputs, outputName);
            assert(optScratchPath);
            auto & scratchPath = *optScratchPath;

            auto optInitial = get(initialOutputs, outputName);
            assert(optInitial);
            auto & initial = *optInitial;

            if (buildMode != bmCheck && initial.known && initial.known->isValid()) {
                if (initial.known->path != scratchPath)
                    outputRewrites[std::string{scratchPath.hashPart()}] = std::string{initial.known->path.hashPart()};
                continue;
            }
            wanted.insert(outputName);

            auto path = output.path(*store, drv.name, outputName);
            assert(output.isFloating() != (bool) path);
            if (path) {
                if (path != scratchPath)
                    outputRewrites[std::string{scratchPath.hashPart()}] = std::string{path->hashPart()};
                /* Assume non-floating paths need to be rewritten to
                   avoid scanning. Will be skipped if there's no
                   rewrites. */
                outputsWithReferences.insert(outputName);
            }
            if (output.isFloating())
                outputsToSort.insert(outputName);
        }

        /* Next, scan the floating outputs for references, so that
           they can be rewritten after their dependencies' rewritten
           paths have been calculated. */
        std::map<std::string, StoreReferences> referencesByName;
        auto topoSortResult = topoSort(outputsToSort, [&](const std::string & outputName) -> StringSet {
            auto optOutputFile = get(outputFiles, outputName);
            assert(optOutputFile);
            auto & outputFile = *optOutputFile;

            auto optScratchPath = get(scratchOutputs, outputName);
            assert(optScratchPath);
            auto & scratchPath = *optScratchPath;

            auto refsSink = PathRefScanSink::fromPaths(referenceablePaths);
            auto freezer = outputFile.dir->freeze(
                outputFile.relPath
#ifndef _WIN32
                ,
                outputFile.uidRange
#endif
            );
            freezer->addSink(refsSink);

            std::tie(outputFile.dir, outputFile.relPath) = freezer->execute();
            auto references = refsSink.getResultPaths();

            StringSet referencedNames;
            StoreReferences refs;
            for (auto & refPath : references) {
                if (refPath == scratchPath) {
                    refs.self = true;
                    outputsWithReferences.insert(outputName);
                } else {
                    refs.others.insert(refPath);
                    if (auto optScratchRefName = get(scratchOutputsInverse, refPath)) {
                        outputsWithReferences.insert(outputName);

                        auto scratchRefName = *optScratchRefName;
                        outputsWithReferrers.insert(scratchRefName);
                        referencedNames.insert(scratchRefName);
                    }
                }
            }

            referencesByName.insert_or_assign(outputName, std::move(refs));

            return referencedNames;
        });

        auto sortedOutputNames = std::visit(
            overloaded{
                [&](Cycle<std::string> & cycle) -> std::vector<std::string> {
                    // TODO with more -vvvv also show the temporary paths for manual inspection.
                    throw BuildError(
                        BuildResult::Failure::OutputRejected,
                        "cycle detected in build of '%s' in the references of output '%s' from output '%s'",
                        store->printStorePath(drvPath),
                        cycle.path,
                        cycle.parent);
                },
                [](auto & sorted) { return sorted; }},
            topoSortResult);

        std::vector<std::string> toRewrite;
        for (auto & outputName : sortedOutputNames | std::views::reverse) {
            toRewrite.push_back(outputName);
        }
        for (auto & outputName : wanted) {
            if (!outputsToSort.contains(outputName))
                toRewrite.push_back(outputName);
        }

        /* Do the rewrites */
        for (auto & outputName : toRewrite) {
            auto optOutput = get(drv.outputs, outputName);
            assert(optOutput);
            auto & output = *optOutput;

            auto optScratchPath = get(scratchOutputs, outputName);
            assert(optScratchPath);
            auto & scratchPath = *optScratchPath;

            auto optOutputFile = get(outputFiles, outputName);
            assert(optOutputFile);
            auto & outputFile = *optOutputFile;

            std::optional<StoreReferences> optReferences = std::nullopt;
            if (auto refs = get(referencesByName, outputName)) {
                optReferences = StoreReferences{
                    .others = rewriteRefs(refs->others),
                    .self = refs->self,
                };
            }

            Sink * sink = nullptr;

            std::optional<HashSink> caSink = std::nullopt;
            std::string oldHashPart{scratchPath.hashPart()};
            auto scratchAccessor = SourcePath{makeFSSourceAccessorAt(outputFile.rawFd(), outputFile.relPath.path())};
            auto optCADetails = output.caDetails();
            std::function<Hash()> getCAHash = nullptr;

            /* Figure out the floating CA hash for referrers. */
            if (optReferences && optReferences->self) {
                /* For self-referencing paths, we have to do it up
                   front in its own traversal to calculate that hash
                   so the self-references can be rewritten in the main
                   rewriting traversal. */

                auto references = *optReferences;

                assert(optCADetails);
                auto & [method, hashAlgo] = *optCADetails;

                auto caSelfHash = [&]() {
                    auto fim = method.getFileIngestionMethod();
                    switch (fim) {
                    case FileIngestionMethod::Flat:
                    case FileIngestionMethod::NixArchive: {
                        MaskedHashSink caSelfSink{hashAlgo, oldHashPart};
                        RewritingSink rsink{outputRewrites, caSelfSink};
                        /* don't need to use freeze here because the
                           refscan already froze */
                        dumpPath(scratchAccessor, rsink, (FileSerialisationMethod) fim);
                        rsink.flush();
                        return caSelfSink.finish().hash;
                    }
                    case FileIngestionMethod::Git: {
                        /* git hashing does not allow references, but
                           we're in a branch where there's a self ref */
                        unreachable();
                    }
                    }
                    unreachable();
                }();

                auto path = store->makeFixedOutputPathFromCA(
                    outputPathName(drv.name, outputName),
                    ContentAddressWithReferences::fromParts(method, caSelfHash, references));

                outputRewrites[std::string{scratchPath.hashPart()}] = std::string{path.hashPart()};
                selfReferencedCAPaths.insert_or_assign(outputName, path);
            } else if (outputsWithReferrers.contains(outputName)) {
                /* Otherwise, we only need to calculate the CA hash if
                   there are actually referrers of this path that need
                   to be rewritten. This can tag along in the same
                   traversal as the rewrite of this output, so we'll
                   just set a sink and a callback to retrieve its
                   output hash. */

                assert(optCADetails);
                auto & [method, hashAlgo] = *optCADetails;

                auto fim = method.getFileIngestionMethod();
                /* Ideally all of these would use a sink / hook, but
                   we only have hooks for NARs right now. */
                switch (fim) {
                case FileIngestionMethod::NixArchive:
                    sink = &caSink.emplace(hashAlgo);
                    getCAHash = [&caSink]() { return caSink->finish().hash; };
                    break;
                case FileIngestionMethod::Flat:
                case FileIngestionMethod::Git:
                    getCAHash = [&scratchAccessor, fim, &hashAlgo]() {
                        return hashPath(scratchAccessor, fim, hashAlgo).first;
                    };
                    break;
                }
            }

            if (/* Nothing to calculate, */
                !outputsWithReferrers.contains(outputName)
                /* and nothing to rewrite. */
                && (!outputsWithReferences.contains(outputName) || outputRewrites.empty()))
                continue;

            std::unique_ptr<FinishSink> restoreSink = nullptr;
            std::optional<RewritingSink> rewriter = std::nullopt;
            std::optional<TeeSink> teeSink = std::nullopt;
            std::optional<OsFilename> optTmpFilename = std::nullopt;
            AutoCloseFD optParentFd;
            if (outputsWithReferences.contains(outputName) && !outputRewrites.empty()) {
                /* Create the restore sink. Note, this augments the
                   sink that was set for the CA hash above so that it
                   sees the rewritten output. If rewriting isn't
                   needed, that sink remains intact for the traversal
                   anyway. */
                auto optParentChild = outputFile.relPath.splitParent();
                assert(optParentChild);
                auto & [parentPath, filename] = *optParentChild;

                auto & tmpFilename = optTmpFilename.emplace(OsFilename::fromPathAsserting(filename.path() + ".tmp"));
                optParentFd = AutoCloseFD{::openat(
                    outputFile.rawFd(),
                    parentPath.empty() ? "." : parentPath.c_str(),
                    O_DIRECTORY | O_RDONLY | O_CLOEXEC)};
                if (!optParentFd)
                    throw SysError(
                        "opening directory %s", PathFmt(descriptorToPath(outputFile.rawFd()) / parentPath.path()));
                restoreSink = sourceToSink([&optParentFd, tmpFilename](Source & source) {
                    RestoreSink r{optParentFd.get(), tmpFilename};
                    parseDump(r, source);
                });
                assert(restoreSink);
                sink = &rewriter.emplace(
                    outputRewrites, sink ? static_cast<Sink &>(teeSink.emplace(*sink, *restoreSink)) : *restoreSink);
            }

            /* Finally, do the thing. */
            auto freezer = outputFile.dir->freeze(
                outputFile.relPath
#ifndef _WIN32
                ,
                outputFile.uidRange
#endif
            );
            if (sink)
                freezer->addSink(*sink);
            auto newFile = freezer->execute();
            if (rewriter)
                rewriter->flush();
            if (restoreSink) {
                assert(optTmpFilename);
                assert(optParentFd);
                restoreSink->finish();
                /* The freezer semantics are deliberately ambiguous
                   about the relationship between the original file
                   path and the returned file path, except that there
                   is exactly one file between them. Either the new
                   path is the same as the original path, or the
                   original path was vacated. In either case, once we
                   delete the new path, the original path will be
                   vacant for us to put the rewritten file at. */
                deletePathAt(newFile.first->fd().get(), newFile.second.path());
                movePathAt(optParentFd.get(), optTmpFilename->path(), outputFile.rawFd(), outputFile.relPath.path());
#ifndef _WIN32
                /* We've created these files ourselves, so checking
                   the build user IDs no longer applies for taking
                   ownership of them. */
                outputFile.uidRange = std::nullopt;
#endif
            } else {
                /* By contrast, if we didn't create a new rewritten
                   file, we should just point at the new file the
                   freezer returned. */
                std::tie(outputFile.dir, outputFile.relPath) = std::move(newFile);
            }

            if (getCAHash) {
                /* A self-referencing floating path already got put in
                   outputRewrites for its own rewrite, but any other
                   referenced floating path deferred to the freeze to
                   calculate its hash, which needs to be added to
                   outputRewrites now for the following rewrites. */
                assert(optCADetails);
                auto & [method, hashAlgo] = *optCADetails;

                assert(optReferences);
                auto & references = *optReferences;

                auto caHash = getCAHash();
                auto path = store->makeFixedOutputPathFromCA(
                    outputPathName(drv.name, outputName),
                    ContentAddressWithReferences::fromParts(method, caHash, references));

                outputRewrites[std::string{scratchPath.hashPart()}] = std::string{path.hashPart()};
            }
        }

        referenceablePaths = rewriteRefs(referenceablePaths);
    } // OUTPUT REWRITES

    /* refscanning is done here in the same traversal as the
       addToStoreFromFS by passing these sinks to it and getting their
       results in the ValidPathInfo callback. In principle, we could
       reuse any refscan results from the rewriting pass, but that
       would be more complicated and probably wouldn't meaningfully
       improve performance since the store is going to process the NAR
       serialisation of the path to calculate its narHash anyway. And
       anyway, rewrites are not the typical real world use case these
       days.

       TODO: Collapse rewriting into this one pass (except for
       floating self-refs). */
    std::map<std::string, BuildingStore::ScratchPathInfo> toAdd;
    std::map<std::string, std::shared_ptr<PathRefScanSink>> refScanners;
    std::vector<std::unique_ptr<BuildingStore::Freezer>> freezers;
    for (auto & outputName : wanted) {
        bool discardReferences = false;
        if (auto udr = get(drvOptions.unsafeDiscardReferences, outputName)) {
            discardReferences = *udr;
        }

        auto optOutputFile = get(outputFiles, outputName);
        assert(optOutputFile);
        auto & outputFile = *optOutputFile;

        auto & freezer = freezers.emplace_back(outputFile.dir->freeze(
            outputFile.relPath
#ifndef _WIN32
            ,
            outputFile.uidRange
#endif
            ));
        if (discardReferences)
            debug("discarding references of output '%s'", outputName);
        else {
            auto [iter, inserted] = refScanners.insert_or_assign(
                outputName, std::make_shared<PathRefScanSink>(PathRefScanSink::fromPaths(referenceablePaths)));
            freezer->addSink(*iter->second);
        }

        auto optOutput = get(drv.outputs, outputName);
        assert(optOutput);
        auto & output = *optOutput;

        auto optSelfRefPath = get(selfReferencedCAPaths, outputName);

        toAdd.emplace(
            outputName,
            BuildingStore::ScratchPathInfo{
                .freezer = *freezer,
                .caDetails = output.caDetails(),
                .maskedPart = optSelfRefPath ? std::optional(optSelfRefPath->hashPart()) : std::nullopt,
            });
    }

    std::exception_ptr registerableFailure = nullptr;
    auto addedInfos = store->addToStoreFromFS(
        toAdd,
        buildMode == bmRepair ? Repair : NoRepair,
        [&](const std::map<std::string, std::pair<HashResult, std::optional<ContentAddress>>> & hashes)
            -> std::map<std::string, ValidPathInfo> {
            std::map<std::string, ValidPathInfo> infos;
            for (auto & [outputName, hashPair] : hashes) {
                auto & [hash, caHash] = hashPair;

                auto optRefScanner = get(refScanners, outputName);
                auto references = optRefScanner ? (*optRefScanner)->getResultPaths() : StorePathSet();

                StorePath path = [&]() {
                    if (caHash) {
                        auto selfRef = get(selfReferencedCAPaths, outputName);
                        StoreReferences storeReferences{
                            .self = (bool) selfRef,
                        };
                        for (auto ref : references) {
                            if (!selfRef || ref != *selfRef)
                                storeReferences.others.insert(ref);
                        }

                        auto path = store->makeFixedOutputPathFromCA(
                            outputPathName(drv.name, outputName),
                            ContentAddressWithReferences::fromParts(caHash->method, caHash->hash, storeReferences));
                        assert(!selfRef || path == *selfRef);
                        return path;
                    } else {
                        auto optOutput = get(drv.outputs, outputName);
                        assert(optOutput);
                        auto & output = *optOutput;

                        auto path = output.path(*store, drv.name, outputName);
                        assert(path);
                        return *path;
                    }
                }();

                ValidPathInfo newInfo{path, {*store, hash.hash}};
                newInfo.deriver = drvPath;
                newInfo.narSize = hash.numBytesDigested;
                newInfo.references = references;
                newInfo.ca = caHash;
                newInfo.ultimate = true;

                if (buildMode == bmCheck) {
                    /* Check against already registered outputs */

                    if (store->isValidPath(newInfo.path)) {
                        ValidPathInfo oldInfo(*store->queryPathInfo(newInfo.path));
                        if (newInfo.narHash != oldInfo.narHash) {
                            auto * diffHook = localSettings.getDiffHook();
                            if (diffHook || settings.keepFailed) {
                                auto optOutputFile = get(outputFiles, outputName);
                                assert(optOutputFile);
                                auto & outputFile = *optOutputFile;

                                if (settings.keepFailed) {
                                    printInfo(
                                        "note: keeping nondeterministic output: %s",
                                        PathFmt(descriptorToPath(outputFile.rawFd()) / outputFile.relPath.path()));
                                    outputFile.dir->leak();
                                }

                                if (diffHook) {
                                    handleDiffHook(
                                        *diffHook,
#ifndef _WIN32
                                        buildUser ? std::optional(buildUser->getUID()) : std::nullopt,
                                        buildUser ? std::optional(buildUser->getGID()) : std::nullopt,
#endif
                                        store->printStorePath(newInfo.path),
                                        descriptorToPathThrowing(outputFile.dir->fd().get())
                                            / outputFile.relPath.path(),
                                        store->printStorePath(drvPath),
                                        tmpDir);
                                }

                                throw NotDeterministic(
                                    "derivation '%s' may not be deterministic: output %s differs from %s",
                                    store->printStorePath(drvPath),
                                    PathFmt(store->toRealPath(newInfo.path)),
                                    PathFmt(descriptorToPath(outputFile.rawFd()) / outputFile.relPath.path()));
                            } else
                                throw NotDeterministic(
                                    "derivation '%s' may not be deterministic: output %s differs",
                                    store->printStorePath(drvPath),
                                    PathFmt(store->toRealPath(newInfo.path)));
                        }
                    }
                }

                infos.insert_or_assign(outputName, newInfo);
            }
            registerableFailure = checkOutputs(*store, drvPath, drv, drvOptions.outputChecks, infos);
            if (buildMode == bmCheck)
                return {};

            for (auto & [outputName, info] : infos)
                info.sign(*store);

            return infos;
        });

    if (registerableFailure)
        std::rethrow_exception(registerableFailure);

    if (buildMode == bmCheck)
        return {};

    /* If we made it this far, we are sure the output matches the
       derivation That means it's safe to link the derivation to the
       output hash. We must do that for floating CA derivations, which
       otherwise couldn't be cached, but it's fine to do in all cases.
       */
    SingleDrvOutputs builtOutputs;

    for (auto & [outputName, newInfo] : addedInfos) {
        auto oldinfo = get(initialOutputs, outputName);
        assert(oldinfo);
        auto thisRealisation = Realisation{
            {
                .outPath = newInfo.path,
            },
            DrvOutput{
                .drvPath = drvPath,
                .outputName = outputName,
            },
        };
        if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations) && !type(drv).isImpure()) {
            thisRealisation.sign();
            store->registerDrvOutput(thisRealisation, NoCheckSigs);
        }
        builtOutputs.emplace(outputName, thisRealisation);
    }

    return builtOutputs;
}

SingleDrvOutputs DerivationBuilderImpl::checkSubmittedOutputs()
{
    // Submitted outputs from the recursive nix daemon
    // It's fine to lock here since all other threads with the reference have been shut down.
    auto submittedOutputs(this->submittedOutputs.lock());

    SingleDrvOutputs builtOutputs;

    std::map<std::string, ValidPathInfo> infos;

    for (auto & [outputName, outputPath] : *submittedOutputs) {
        infos.emplace(outputName, *store->queryPathInfo(outputPath));
    }

    // checkOutputs only performs checks that make sense for both submitting and non-submitting derivations,
    // more verification steps needed afterward
    if (auto registerableFailure = checkOutputs(*store, drvPath, drv, drvOptions.outputChecks, infos))
        std::rethrow_exception(registerableFailure);

    for (auto & [outputName, output] : drv.outputs) {
        // For some reason cannot be moved to checkOutputs, needs debugging
        if (!submittedOutputs->contains(outputName)) {
            throw BuildError(
                BuildResult::Failure::OutputRejected,
                "builder for '%s' failed to submit output path for '%s'",
                store->printStorePath(drvPath),
                outputName);
        }

        // We should have already checked that the derivation is content-addressing in startBuild
        // and that the outputs of a content-addressing derivation is content-addressed in checkOutputs.
        // Add an assert here just in case, but it should never trigger.
        assert(
            std::get_if<DerivationOutput::CAFloating>(&output.raw)
            || std::get_if<DerivationOutput::CAFixed>(&output.raw));

        // No need to sign CA outputs, only the realisation matters
        auto realisation = Realisation{
            {
                .outPath = *get(*submittedOutputs, outputName),
            },
            DrvOutput{
                .drvPath = drvPath,
                .outputName = outputName,
            },
        };

        realisation.sign();
        store->registerDrvOutput(realisation, NoCheckSigs);
        builtOutputs.emplace(outputName, realisation);

        // TODO: handle --check
    }

    return builtOutputs;
}

} // namespace nix
