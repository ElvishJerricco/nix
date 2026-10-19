#include "nix/store/building-store.hh"

namespace nix {

BuildingStore::~BuildingStore() = default;

BuildingStore::RealWriteCap::~RealWriteCap() = default;

BuildingStore::ScratchDir::~ScratchDir() = default;

} // namespace nix
