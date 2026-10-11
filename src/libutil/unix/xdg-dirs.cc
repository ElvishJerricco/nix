#include "nix/util/error.hh"
#include "nix/util/fmt.hh"
#include "nix/util/strings.hh"
#include "nix/util/users.hh"
#include "nix/util/environment-variables.hh"

namespace nix::unix::xdg {

std::filesystem::path getCacheHome()
{
    auto xdgDir = getEnv("XDG_CACHE_HOME");
    if (xdgDir) {
        std::filesystem::path xdgDirPath{*xdgDir};
        if (!xdgDirPath.is_absolute())
            throw Error("XDG_CACHE_HOME path %s is not absolute", PathFmt(xdgDirPath));
        return *xdgDir;
    } else {
        return getHome() / ".cache";
    }
}

std::filesystem::path getConfigHome()
{
    auto xdgDir = getEnv("XDG_CONFIG_HOME");
    if (xdgDir) {
        std::filesystem::path xdgDirPath{*xdgDir};
        if (!xdgDirPath.is_absolute())
            throw Error("XDG_CONFIG_HOME path %s is not absolute", PathFmt(xdgDirPath));
        return *xdgDir;
    } else {
        return getHome() / ".config";
    }
}

std::vector<std::filesystem::path> getConfigDirs()
{
    auto configDirs = getEnv("XDG_CONFIG_DIRS").value_or("/etc/xdg");
    auto tokens = tokenizeString<std::vector<std::string>>(configDirs, ":");
    std::vector<std::filesystem::path> result;
    for (auto & token : tokens) {
        std::filesystem::path p{token};
        if (!p.is_absolute())
            throw Error("XDG_CONFIG_DIRS element %s is not absolute", PathFmt(p));
        result.push_back(std::filesystem::path{token});
    }
    return result;
}

std::filesystem::path getDataHome()
{
    auto xdgDir = getEnv("XDG_DATA_HOME");
    if (xdgDir) {
        std::filesystem::path xdgDirPath{*xdgDir};
        if (!xdgDirPath.is_absolute())
            throw Error("XDG_DATA_HOME path %s is not absolute", PathFmt(xdgDirPath));
        return *xdgDir;
    } else {
        return getHome() / ".local" / "share";
    }
}

std::filesystem::path getStateHome()
{
    auto xdgDir = getEnv("XDG_STATE_HOME");
    if (xdgDir) {
        std::filesystem::path xdgDirPath{*xdgDir};
        if (!xdgDirPath.is_absolute())
            throw Error("XDG_STATE_HOME path %s is not absolute", PathFmt(xdgDirPath));
        return *xdgDir;
    } else {
        return getHome() / ".local" / "state";
    }
}

} // namespace nix::unix::xdg
