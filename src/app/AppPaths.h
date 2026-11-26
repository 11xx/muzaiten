#pragma once

#include <QString>
#include <QStringList>

// Resolves the application's on-disk locations following the XDG Base Directory
// spec, with explicit overrides. Directory accessors create directories when
// requested. Profile resolution only reads the path configuration.
//
// Per-category precedence (highest first):
//   1. CLI flag:  --data-dir / --state-dir / --cache-dir / --config-dir
//                 (stored as qApp properties muzaiten.{data,state,cache,config}Dir)
//   2. env var:   MUZAITEN_DATA_DIR / MUZAITEN_STATE_DIR / MUZAITEN_CACHE_DIR / MUZAITEN_CONFIG_DIR
//   3. combined root: --state-root flag (qApp property muzaiten.stateRoot) or
//                 MUZAITEN_STATE_ROOT env -> <root>/{data,state,cache,config}
//   4. dev shortcut: --dev-state flag (qApp property muzaiten.devState) or
//                 MUZAITEN_DEV_STATE env -> combined root = <cwd>/dev-state
//   5. config:   [paths] values in muzaiten.conf (data, state, cache)
//   6. default:  $XDG_<KIND>_HOME (or the spec fallback ~/.local/share, ~/.local/state,
//                 ~/.cache, ~/.config) + /muzaiten
namespace AppPaths {

struct Profile {
    QString root;
    QString data;
    QString state;
    QString cache;
    QString config;
    bool dataUsesConfig = false;
    bool stateUsesConfig = false;
    bool cacheUsesConfig = false;
    bool dataExplicit = false;
    bool stateExplicit = false;
    bool cacheExplicit = false;
    bool configExplicit = false;
    QStringList protectedExplicitPaths = {};

    QString installationPath() const { return root.isEmpty() ? data : root; }
};

// Resolve without creating anything. The ordinary profile ignores explicit
// overrides and identifies the config/XDG profile that dark stores must avoid.
Profile resolveProfile();
Profile ordinaryProfile();
Profile xdgProfile();
void useProcessProfile(const Profile &profile);
// Observe pending path configuration for cancellation of stale UI requests.
QString requestedDataDir();
QString dataDir(const Profile &profile, bool create, QString *error = nullptr);
QString stateDir(const Profile &profile, bool create, QString *error = nullptr);
QString cacheDir(const Profile &profile, bool create, QString *error = nullptr);
QString configDir(const Profile &profile, bool create, QString *error = nullptr);

QString stateDir();  // XDG_STATE_HOME - state.sqlite, pending-scrobble queues
QString cacheDir();  // XDG_CACHE_HOME - artwork.sqlite, mpd-artwork/
QString configDir(); // XDG_CONFIG_HOME - holds the config file

// Writes a fully-commented template config file if none exists yet (no-op
// otherwise). Reading uses the [paths] section as a precedence layer below
// CLI flags / env / --state-root and above the XDG default.
void writeDefaultConfigIfMissing(const Profile &profile);

} // namespace AppPaths
