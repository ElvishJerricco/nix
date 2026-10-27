#include "nix/store/derivation/output.hh"
#include "nix/store/derivations.hh"
#include "nix/store/store-api.hh"
#include "nix/util/util.hh"

namespace nix {

namespace derivation {

std::optional<StorePath>
Output::path(const StoreDirConfig & store, std::string_view drvName, OutputNameView outputName) const
{
    return std::visit(
        overloaded{
            [](const Output::InputAddressed & doi) -> std::optional<StorePath> { return {doi.path}; },
            [&](const Output::CAFixed & dof) -> std::optional<StorePath> {
                return {dof.path(store, drvName, outputName)};
            },
            [](const Output::CAFloating & dof) -> std::optional<StorePath> { return std::nullopt; },
            [](const Output::Deferred &) -> std::optional<StorePath> { return std::nullopt; },
            [](const Output::Impure &) -> std::optional<StorePath> { return std::nullopt; },
        },
        raw);
}

std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> Output::caDetails() const
{
    return std::visit(
        overloaded{
            [](const Output::InputAddressed & doi) -> std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> {
                return std::nullopt;
            },
            [&](const Output::CAFixed & dof) -> std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> {
                return {{dof.ca.method, dof.ca.hash.algo}};
            },
            [](const Output::CAFloating & dof) -> std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> {
                return {{dof.method, dof.hashAlgo}};
            },
            [](const Output::Deferred &) -> std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> {
                return std::nullopt;
            },
            [](const Output::Impure & doi) -> std::optional<std::pair<ContentAddressMethod, HashAlgorithm>> {
                return {{doi.method, doi.hashAlgo}};
            },
        },
        raw);
}

bool Output::isFloating() const
{
    return std::visit(
        overloaded{
            [](const Output::InputAddressed & doi) -> bool { return false; },
            [&](const Output::CAFixed & dof) -> bool { return false; },
            [](const Output::CAFloating & dof) -> bool { return true; },
            [](const Output::Deferred &) -> bool { return false; },
            [](const Output::Impure & doi) -> bool { return true; },
        },
        raw);
}

StorePath Output::CAFixed::path(const StoreDirConfig & store, std::string_view drvName, OutputNameView outputName) const
{
    return store.makeFixedOutputPathFromCA(
        outputPathName(drvName, outputName), ContentAddressWithReferences::withoutRefs(ca));
}

} // namespace derivation

} // namespace nix
