#pragma once

#include <string>
#include <vector>

// Resolves the application's on-disk locations following the XDG Base Directory
// spec, with explicit overrides. Directory accessors create directories when
// requested. Profile resolution only reads the path configuration.
//
// Per-category precedence (highest first):
//   1. CLI flag / env var: --data-dir / --state-dir / --cache-dir / --config-dir
//                 (applied by ProfileArguments into MUZAITEN_{DATA,STATE,CACHE,CONFIG}_DIR)
//   2. combined root: --state-root flag or
//                 MUZAITEN_STATE_ROOT env -> <root>/{data,state,cache,config}
//   3. dev shortcut: --dev-state flag or
//                 MUZAITEN_DEV_STATE env -> combined root = <cwd>/dev-state
//   4. config:   [paths] values in muzaiten.conf (data, state, cache)
//   5. default:  $XDG_<KIND>_HOME (or the spec fallback ~/.local/share, ~/.local/state,
//                 ~/.cache, ~/.config) + /muzaiten
namespace AppPaths {

struct Profile {
    std::string root;
    std::string data;
    std::string state;
    std::string cache;
    std::string config;
    bool dataUsesConfig = false;
    bool stateUsesConfig = false;
    bool cacheUsesConfig = false;
    bool dataExplicit = false;
    bool stateExplicit = false;
    bool cacheExplicit = false;
    bool configExplicit = false;
    std::vector<std::string> protectedExplicitPaths = {};

    std::string installationPath() const { return root.empty() ? data : root; }
};

// Resolve without creating anything. The ordinary profile ignores explicit
// overrides and identifies the config/XDG profile that dark stores must avoid.
Profile resolveProfile();
Profile ordinaryProfile();
Profile xdgProfile();
// Empty when the data and state folders belong to each other: both are the usual
// ones in the account's home, or both lie directly in one combined root. Else the
// folder of the two that a second library is more likely to use as well.
std::string unpairedDir(const Profile &profile);
void useProcessProfile(const Profile &profile);
// Observe pending path configuration for cancellation of stale UI requests.
std::string requestedDataDir();
std::string dataDir(const Profile &profile, bool create, std::string *error = nullptr);
std::string stateDir(const Profile &profile, bool create, std::string *error = nullptr);
std::string cacheDir(const Profile &profile, bool create, std::string *error = nullptr);
std::string configDir(const Profile &profile, bool create, std::string *error = nullptr);

std::string stateDir();  // XDG_STATE_HOME - state.sqlite, pending-scrobble queues
std::string cacheDir();  // XDG_CACHE_HOME - artwork.sqlite, mpd-artwork/
std::string configDir(); // XDG_CONFIG_HOME - holds the config file

// Writes a fully-commented template config file if none exists yet (no-op
// otherwise). Reading uses the [paths] section as a precedence layer below
// CLI flags / env / --state-root and above the XDG default.
void writeDefaultConfigIfMissing(const Profile &profile);

} // namespace AppPaths
