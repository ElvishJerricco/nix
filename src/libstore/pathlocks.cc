#include "nix/store/pathlocks.hh"
#include "nix/util/util.hh"

#include <cerrno>
#include <cstdlib>

namespace nix {

PathLocks::PathLocks()
{
}

PathLocks::PathLocks(const std::set<std::filesystem::path> & paths, const std::string & waitMsg)
{
    lockPaths(paths, waitMsg);
}

PathLocks::~PathLocks()
{
    try {
        unlock();
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

} // namespace nix
