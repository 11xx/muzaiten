#include "app/ProfileArguments.h"
// muzaiten — command-line client for the muzaiten IPC socket.
//
// Talks newline-delimited JSON to the IpcServer inside a running muzaiten
// instance (same state-root resolution rules, so MUZAITEN_* env vars select
// which instance). Designed for scripting and compositor keybinds:
//   muzaiten rate 4 && notify-send "rated $(muzaiten status --format artist-title)"

#include "cli/SearchCli.h"
#include "cli/StorageCheck.h"
#include "cli/PortableCli.h"
#include "cli/CheckpointSurvivorCli.h"
#include "cli/IdentityCli.h"
#include "cli/AuthorityCli.h"
#include "cli/LegacyBridgeCli.h"
#include "app/LegacySource.h"
#include "app/RuntimeMain.h"
#include "app/StoreGeneration.h"
#include "core/AllocatorTuning.h"
#include "core/HelperPaths.h"
#include "core/TrackJson.h"
#include "domain/DomainCoordinator.h"
#include "domain/CheckpointRestore.h"
#include "projections/CatalogueSnapshot.h"
#include "reco/SelectedRadioLibrary.h"
#include <QSet>
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "native/SqliteDb.h"
#include "features/QueryEmbedding.h"
#include "features/QueryVectorCache.h"
#include "features/QualityRank.h"
#include "ipc/IpcSocket.h"
#include "cli/DesktopControlCli.h"
#include "reco/GenreCuration.h"
#include "reco/RadioProfile.h"
#include "reco/RadioProfileExchange.h"
#include "reco/TrackScorer.h"
#include "reco/TasteProfile.h"
#include "reco/WeightLearner.h"
#include "reco/WeightLearnerData.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "core/Version.h"
#include "indexer/FeaturesMain.h"

#include "core/ConsoleWriter.h"
#include "runtime/JsonQt.h"
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"

#include <QMap>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace muzaiten::domain;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

bool pathExists(const QString &p)
{
    if (p.isEmpty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(p.toStdString()), ec);
}

QString absoluteCleanPath(const QString &p)
{
    if (p.isEmpty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(p.toStdString()), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
}

QString homeDirPath()
{
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return QString::fromUtf8(home);
    }
    if (const passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] == '/') {
        return QString::fromUtf8(pw->pw_dir);
    }
    return {};
}

QString findExecutableInPath(const QString &name)
{
    const std::string target = name.toStdString();
    if (target.empty()) return {};
    const auto isExecFile = [](const std::filesystem::path &candidate) {
        struct stat st{};
        return ::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0;
    };
    if (target.find('/') != std::string::npos) {
        std::filesystem::path p(target);
        return isExecFile(p) ? QString::fromStdString(p.string()) : QString{};
    }
    const char *pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || pathEnv[0] == '\0') return {};
    std::string_view remaining(pathEnv);
    while (!remaining.empty()) {
        const size_t sep = remaining.find(':');
        const std::string_view dir = (sep == std::string_view::npos) ? remaining : remaining.substr(0, sep);
        const std::filesystem::path candidate = (dir.empty() ? std::filesystem::path(".") : std::filesystem::path(dir)) / target;
        if (isExecFile(candidate)) {
            return QString::fromStdString(candidate.string());
        }
        if (sep == std::string_view::npos) break;
        remaining.remove_prefix(sep + 1);
    }
    return {};
}

qint64 nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

QString currentLocalDateCompact()
{
    const std::time_t now = std::time(nullptr);
    struct tm local{};
    ::localtime_r(&now, &local);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
    return QString::fromLatin1(buf);
}

QString formatLocalIsoDateTime(qint64 epochSecs)
{
    const std::time_t t = static_cast<std::time_t>(epochSecs);
    struct tm local{};
    ::localtime_r(&t, &local);
    char buf[80]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min, local.tm_sec);
    return QString::fromLatin1(buf);
}

bool startDetachedNullIo(const std::string &executable, qint64 &outPid)
{
    outPid = 0;
    int pidPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe2(pidPipe, O_CLOEXEC) != 0) return false;
    if (::pipe2(errPipe, O_CLOEXEC) != 0) {
        ::close(pidPipe[0]);
        ::close(pidPipe[1]);
        return false;
    }
    const pid_t mid = ::fork();
    if (mid < 0) {
        ::close(pidPipe[0]);
        ::close(pidPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        return false;
    }
    if (mid == 0) {
        ::close(pidPipe[0]);
        ::close(errPipe[0]);
        (void)::setsid();
        const int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            (void)::dup2(devNull, STDIN_FILENO);
            (void)::dup2(devNull, STDOUT_FILENO);
            (void)::dup2(devNull, STDERR_FILENO);
            if (devNull > STDERR_FILENO) ::close(devNull);
        }
        const pid_t grand = ::fork();
        if (grand < 0) {
            const int err = errno;
            (void)::write(errPipe[1], &err, sizeof(err));
            ::_exit(127);
        }
        if (grand == 0) {
            ::close(pidPipe[1]);
            char *const argv[] = {const_cast<char *>(executable.c_str()), nullptr};
            ::execv(executable.c_str(), argv);
            const int err = errno;
            (void)::write(errPipe[1], &err, sizeof(err));
            ::_exit(127);
        }
        (void)::write(pidPipe[1], &grand, sizeof(grand));
        ::_exit(0);
    }
    ::close(pidPipe[1]);
    ::close(errPipe[1]);
    pid_t grand = 0;
    const ssize_t pidRead = ::read(pidPipe[0], &grand, sizeof(grand));
    ::close(pidPipe[0]);
    int execErr = 0;
    const ssize_t errRead = ::read(errPipe[0], &execErr, sizeof(execErr));
    ::close(errPipe[0]);
    int status = 0;
    while (::waitpid(mid, &status, 0) < 0 && errno == EINTR) {}
    if (errRead > 0 || pidRead != static_cast<ssize_t>(sizeof(grand)) || grand <= 0) {
        return false;
    }
    outPid = static_cast<qint64>(grand);
    return true;
}

constexpr int connectTimeoutMs = 2000;
constexpr int replyTimeoutMs = 5000;
constexpr int radioStartServerTimeoutMs = 30000;
constexpr int radioStartClientTimeoutMs = 35000;
constexpr int semanticQueryTimeoutMs = 10 * 60 * 1000;
constexpr int defaultSemanticSearchLimit = 20;

void printUsage()
{
    std::fputs(
        "Usage: muzaiten [--json] <command> [args]\n"
        "       muzaiten gui [--ui umber] [GUI flags]\n"
        "       muzaiten features <command> [args]\n"
        "\n"
        "Commands:\n"
        "  gui [--ui umber]        open the Umber desktop\n"
        "  features                maintain and inspect audio features\n"
        "  status                  show the current track and player state\n"
        "  play | pause | stop     transport control\n"
        "  play-pause | toggle     toggle playback\n"
        "  next | prev             queue navigation\n"
        "  seek <pos>              absolute seconds or mm:ss; +N / -N seeks relative\n"
        "  volume <pct>            absolute 0-100; +N / -N adjusts relative\n"
        "  repeat <off|one|all>    set playback repeat mode\n"
        "  shuffle <off|queue|library|radio>  set playback shuffle mode\n"
        "  rate <stars>            rate the current track: 0-5 (halves allowed)\n"
        "  rate raw <0-100>        rate on the raw 0-100 scale\n"
        "  rate clear              remove the user rating\n"
        "  queue [--offset N] [--limit N] [--around-current]\n"
        "                          list the queue or a viewport slice (current row marked with >)\n"
        "  runtime start|status|stop  start, inspect, or cleanly stop the standalone runtime\n"
        "  telemetry-query status|enable|disable|artwork [--missing] [--limit N] [--view queue|current] [--json]\n"
        "                          inspect or toggle debug telemetry and explain artwork resolution\n"
        "  import FILE [--base FILE ...]  import portable data into the selected library\n"
        "  export playlist ID FILE | history LISTENER FILE | library FILE\n"
        "  proposals PLAYLIST [DIGEST [FIRST]]  inspect imported order proposals\n"
        "  matches RECORDING  inspect qualified recording matches\n"
        "  match accept|withdraw RECORDING OTHER BASIS\n"
        "  identity fingerprint [--all | --file ID | --path PATH] [--features-db PATH] [--force]\n"
        "                          compute or import MDM chromaprint/1 audio evidence (works offline)\n"
        "  identity match [--all | --file ID] [--no-auto-link]\n"
        "                          match local Chromaprint evidence and link identical audio (works offline)\n"
        "  identity matches [--state candidate|accepted|rejected|retracted|all]\n"
        "  identity accept|reject|retract <REC_A> <REC_B>\n"
        "  identity convert-extension-observations [--dry-run | --apply --confirm-digest <sha256>] [--extensions-path <dir>]\n"
        "                          preview or apply offline additive conversion of stored extension observations\n"
        "  authority status        show MusicBrainz authority and AcoustID resolution coverage (works offline)\n"
        "  authority resolve [--mbid UUID | --pending] [--base-url URL] [--cache-dir DIR] [--limit N] [--no-apply-bindings]\n"
        "                          resolve MusicBrainz recording MBIDs and unify authority recordings\n"
        "  authority lookup-acoustid [--file ID | --pending] [--api-key KEY] [--base-url URL] [--limit N]\n"
        "                          opt-in AcoustID lookup emitting candidate-only identifier links\n"
        "  queue <index|occurrence> | jump <index|occurrence> [--revision N]\n"
        "  prefer <like|dislike|clear> [--recording ID | --occurrence ID]\n"
        "  rate also takes --recording ID, --file ID, or --occurrence ID, and --revision N\n"
        "  play-file, enqueue and start-radio take --recording ID or --file ID\n"
        "  search [opts] [text]    fold-aware library search (TSV; works offline)\n"
        "  search --cache-info    resolve the search cache and report its decision as JSON\n"
        "                            with no text on a terminal: fzf picker; piped: full dump\n"
        "      --plain               human-readable block instead of TSV\n"
        "      --limit N             cap the number of results\n"
        "      --fuzzy               fuzzy match instead of exact substring\n"
        "      --refresh             rebuild the on-disk cache from the library\n"
        "      --clear-cache         delete the cache and exit\n"
        "  semantic-search [--limit N] [--no-cache] <text>\n"
        "                          CLAP text-to-library search (requires muzaiten-features-clap)\n"
        "  genre-report [--plain]  dump folded genre vocabulary stats (works offline)\n"
        "  features-status         show features.sqlite coverage (works offline)\n"
        "  duplicate-groups [--min-size N]  inspect features.sqlite duplicate groups\n"
        "  pin-copy <group-id> <path> | unpin-copy <group-id>\n"
        "                          prefer one library copy for radio playback\n"
        "  legacy-bridge inspect [--scratch DIRECTORY]  inspect a closed legacy profile\n"
        "  legacy-bridge prepare WORKSPACE OPERATION DIGEST [--media-root DIRECTORY]\n"
        "  legacy-bridge confirm|rollback|resume WORKSPACE OPERATION SOURCE_DIGEST PREPARATION_DIGEST --prior legacy [--media-root DIRECTORY]\n"
        "  legacy-bridge relink-preview [--include-differing]  inspect migrated local playback bindings\n"
        "  legacy-bridge relink-confirm REVIEW_DIGEST [--include-differing]\n"
        "  legacy-bridge reconcile-identities  link verified migrated and scanned recordings\n"
        "  legacy-bridge facts [AFTER_EVIDENCE_ID]  inspect recovered private facts\n"
        "  checkpoint advance|compact <private-directory>\n"
        "  checkpoint verify <private-directory> <installation> <core-origin> <history-origin>\n"
        "  checkpoint discover <private-directory>\n"
        "  checkpoint inspect <private-directory> <installation> <core-origin> <history-origin> <generation> <sha256>\n"
        "  checkpoint restore <private-directory> <installation> <core-origin> <history-origin> <generation> <sha256>\n"
        "      <new-private-root> <operation-id> --own-library [--accept-prefix] [--listener <id>]\n"
        "  checkpoint survivor <private-directory> <installation> <core-origin> <history-origin> <generation> <sha256>\n"
        "      <survivor-db-file> [--expect core|history] [--accept-prefix] [--max-changes N] [--max-pending N]\n"
        "      [--scratch <private-dir>] [--lease <lock-file>]\n"
        "  checkpoint preview <private-directory> <installation> <core-origin> <history-origin> <generation> <sha256>\n"
        "      <existing-private-root | --ordinary> [--prior-generation <localgen>] [--accept-prefix] [--listener <id>]\n"
        "  checkpoint activate <private-directory> <installation> <core-origin> <history-origin> <generation> <sha256>\n"
        "      <existing-private-root | --ordinary> <prior-generation> <operation-id> --own-library\n"
        "      [--link-listeners | --keep-separate] [--accept-prefix] [--listener <id>]\n"
        "      [--bridge-successor <adoption-generation>]\n"
        "  radio-genre ignore <genre> | unignore <genre> | list\n"
        "                          curate radio-only ignored folded genres (works offline)\n"
        "  radio-weights get | set <json> | save <name> | apply <name> | list | remove <name>\n"
        "                          inspect and curate radio scoring weights (works offline)\n"
        "  radio-weights export <file> [--profile <name>] [--allow-learned] [--replace]\n"
        "                          export name, origin, weights and session decay to a local JSON file\n"
        "  radio-weights import <file> [--dry-run] [--replace]\n"
        "                          preview or import a local tuning profile without selecting it\n"
        "  radio-taste export <file> --opt-in [--dry-run] [--decades] [--replace]\n"
        "  radio-taste import <file> --name <seed> [--dry-run] [--replace]\n"
        "  radio-taste list | remove <seed>\n"
        "                          exchange aggregate taste files locally; no saved consent\n"
        "  start-taste-radio <seed> start radio using an imported taste seed\n"
        "  radio-learn [--dry-run] [--min-samples N]\n"
        "                          suggest a learned radio-weight profile from local telemetry\n"
        "  genre-alias set <alias> <canonical> | remove <alias> | list\n"
        "                          curate folded genre aliases (works offline)\n"
        "  play-file <path>        append a file to the queue and play it\n"
        "  instance [--wait]        identify the profile owner and its readiness\n"
        "  startup [--wait PHASE]   show the startup timeline\n"
        "  navigate TARGET [--wait]  select a visible desktop tab\n"
        "  ui state                inspect the visible desktop state\n"
        "  quit [--wait]            request clean shutdown and optionally await exit\n"
        "  playback-timing [--wait STAGE] [--correlation ID|--last]\n"
        "                          show recorded playback stages\n"
        "  --timeout MS            deadline for desktop control commands (default 5000)\n"
        "  play-extension ID ITEM  append and play an extension item\n"
        "  enqueue [--play|--next] <path...>  add files to the queue\n"
        "  raise                   show and focus the running instance's window\n"
        "  scrobble-backfill <listenbrainz|lastfm>  import listening history / sync play counts\n"
        "  scrobble-backfill status                 show progress of the current/last backfill\n"
        "  scrobble-backfill cancel                 cancel a running backfill (stops auto-resume)\n"
        "  scrobble-backfill reset <listenbrainz|lastfm>  clear the completed marker so the next run re-walks history\n"
        "  start-radio <path>      start a radio session seeded from a library track\n"
        "  start-artist-radio <artist>  start a radio session seeded from an artist\n"
        "  start-mix <mode>        start rediscovery or deepcuts radio mix\n"
        "  radio-reasons          show live radio pick explanations\n"
        "  stop-radio              stop the current radio session\n"
        "  extensions list | status [id]  inspect Extensions without starting them\n"
        "  extensions-log ID       read bounded, redacted helper diagnostics\n"
        "  extensions enable <id> [--grant <capability>]  approve unsandboxed user code\n"
        "  extensions install <archive> [--signature <file>] [--confirm-key <fingerprint>] [--confirm-unsigned] [--adopt-local] [--allow-offline-activation]\n"
        "  extensions check-updates [id] | install-update <id> [--confirm-key <fingerprint>] [--allow-offline-activation]\n"
        "  extensions auto-update <id> on|off  update a signed managed extension when idle\n"
        "  extensions online-checks on|off  choose whether to check GitHub Releases\n"
        "  extensions update <id> [--grant <capability>]  update and keep the account\n"
        "  extensions disable <id> [--acknowledge-backlog]  retain pending reports\n"
        "  extensions connect <id>  start the approved helper to open a connection\n"
        "  extensions remove-connection <id> <connection> <generation>  retire a connection\n"
        "  extensions invoke <id> <action> [json-object]  submit an extension action\n"
        "\n"
        "Options:\n"
        "  --json                  print the raw JSON reply\n"
        "  --version               print the build version and exit\n",
        stderr);
}

QString formatSeconds(double seconds)
{
    const int total = static_cast<int>(std::lround(std::max(0.0, seconds)));
    return QStringLiteral("%1:%2").arg(total / 60).arg(total % 60, 2, 10, QLatin1Char('0'));
}

QString formatSampleRate(int hz)
{
    if (hz <= 0) {
        return {};
    }
    QString khz = QString::number(hz / 1000.0, 'f', 1);
    if (khz.endsWith(QStringLiteral(".0"))) {
        khz.chop(2);
    }
    return khz + QStringLiteral("kHz");
}

QString starsText(int rating0To100)
{
    // Mirror the in-app convention: 20 points per star, halves shown as ½.
    const int halves = (rating0To100 + 5) / 10;
    QString out;
    for (int i = 0; i < halves / 2; ++i) {
        out += QStringLiteral("★");
    }
    if (halves % 2 != 0) {
        out += QStringLiteral("½");
    }
    return out.isEmpty() ? QStringLiteral("unrated") : out;
}

void printStatus(const Json &status)
{
    // Canonical track JSON: the player state lives under "playback", the tags
    // under "track", and ratings under "library".
    const Json playback = jsonqt::fieldObject(status, "playback");
    const Json track = jsonqt::fieldObject(status, "track");
    const Json library = jsonqt::fieldObject(status, "library");
    const QString title = jsonqt::qstr(track, "title");
    const QString artist = jsonqt::qstr(track, "artist");
    const QString album = jsonqt::qstr(track, "album");

    const QString errorCode = jsonqt::qstr(playback, "error_code");
    const QString errorText = jsonqt::qstr(playback, "error");
    const auto printErrorLine = [&]() {
        if (errorCode.isEmpty() && errorText.isEmpty()) return;
        if (!errorText.isEmpty() && !errorCode.isEmpty() && errorText != errorCode) {
            std::printf("error: %s (%s)\n", qPrintable(errorText), qPrintable(errorCode));
        } else {
            std::printf("error: %s\n", qPrintable(!errorText.isEmpty() ? errorText : errorCode));
        }
    };

    if (title.isEmpty() && artist.isEmpty()) {
        std::printf("%s\n", qPrintable(jsonqt::qstr(playback, "state", QStringLiteral("stopped"))));
        printErrorLine();
        return;
    }
    std::printf("%s: %s - %s%s\n",
                qPrintable(jsonqt::qstr(playback, "state")),
                qPrintable(artist.isEmpty() ? QStringLiteral("?") : artist),
                qPrintable(title),
                qPrintable(album.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(album)));
    std::printf("%s/%s  vol %d%%  rating %s\n",
                qPrintable(formatSeconds(jsonqt::doubleField(playback, "elapsed"))),
                qPrintable(formatSeconds(jsonqt::doubleField(playback, "duration"))),
                static_cast<int>(jsonqt::doubleField(playback, "volume")),
                qPrintable(starsText(jsonqt::intField(library, "effective_rating", -1))));

    // Tech/quality line, when the scanned audio props are available (muzaiten
    // populates them; plain MPRIS sources leave them out).
    const Json audio = jsonqt::fieldObject(status, "audio");
    const QString codec = jsonqt::qstr(audio, "codec");
    const int bitDepth = jsonqt::intField(audio, "bit_depth");
    const int bitrate = jsonqt::intField(audio, "bitrate_kbps");
    QStringList quality;
    if (!jsonqt::boolField(audio, "verified", true))
        quality << QStringLiteral("Quality unverified");
    if (!codec.isEmpty()) {
        quality << codec;
    }
    QString rateDepth = formatSampleRate(jsonqt::intField(audio, "sample_rate_hz"));
    if (bitDepth > 0) {
        rateDepth += (rateDepth.isEmpty() ? QString() : QStringLiteral("/")) + QStringLiteral("%1bit").arg(bitDepth);
    }
    if (!rateDepth.isEmpty()) {
        quality << rateDepth;
    }
    if (bitrate > 0) {
        quality << QStringLiteral("~%1kbps").arg(bitrate);
    }
    if (!quality.isEmpty()) {
        std::printf("%s\n", qPrintable(quality.join(QStringLiteral("  "))));
    }

    // Only an output that needs attention earns a line.
    const Json output = jsonqt::fieldObject(status, "output");
    const QString route = jsonqt::qstr(output, "route");
    QString preferred = jsonqt::qstr(output, "preferred_label");
    if (preferred.isEmpty()) {
        preferred = jsonqt::qstr(output, "preferred");
    }
    if (route == QStringLiteral("waiting")) {
        std::printf("output: waiting for %s\n", qPrintable(preferred));
    } else if (route == QStringLiteral("fallback")) {
        std::printf("output: %s missing, playing through the system output\n", qPrintable(preferred));
    } else if (route == QStringLiteral("unsupported")) {
        std::printf("output: %s cannot use the chosen output\n",
                    qPrintable(jsonqt::qstr(output, "transport")));
    }
    printErrorLine();
}

// Returns -1 on parse failure. Accepts "90", "1:30"; a leading +/- marks the
// value relative (sign kept, `relative` set).
bool parseTime(QString text, double &seconds, bool &relative)
{
    relative = text.startsWith(QLatin1Char('+')) || text.startsWith(QLatin1Char('-'));
    const double sign = text.startsWith(QLatin1Char('-')) ? -1.0 : 1.0;
    if (relative) {
        text.remove(0, 1);
    }
    bool ok = false;
    if (text.contains(QLatin1Char(':'))) {
        const QStringList parts = text.split(QLatin1Char(':'));
        if (parts.size() != 2 || parts[0].startsWith(QLatin1Char('+')) || parts[0].startsWith(QLatin1Char('-'))
            || parts[1].startsWith(QLatin1Char('+')) || parts[1].startsWith(QLatin1Char('-'))) {
            return false;
        }
        bool okMin = false;
        bool okSec = false;
        const double mins = parts[0].toDouble(&okMin);
        const double secs = parts[1].toDouble(&okSec);
        if (!okMin || !okSec || !std::isfinite(mins) || !std::isfinite(secs) || mins < 0.0 || secs < 0.0 || secs >= 60.0) {
            return false;
        }
        seconds = sign * (mins * 60.0 + secs);
        return std::isfinite(seconds);
    }
    const double raw = text.toDouble(&ok);
    if (!ok || !std::isfinite(raw)) {
        return false;
    }
    seconds = sign * raw;
    return std::isfinite(seconds);
}

QString trackLine(const Json &track)
{
    const QString artist = jsonqt::qstr(track, "artist");
    const QString album = jsonqt::qstr(track, "album");
    QString line = QStringLiteral("%1 - %2").arg(artist.isEmpty() ? QStringLiteral("?") : artist,
                                                 jsonqt::qstr(track, "title"));
    if (!album.isEmpty()) {
        line += QStringLiteral(" [%1]").arg(album);
    }
    const double duration = jsonqt::doubleField(track, "duration");
    if (duration > 0) {
        line += QStringLiteral("  %1").arg(formatSeconds(duration));
    }
    return line;
}

int fail(const QString &message)
{
    std::fprintf(stderr, "muzaiten: %s\n", qPrintable(message));
    return 1;
}

// Tabs/newlines in a field would corrupt the TSV row layout; flatten them.
std::string tsvField(std::string_view value)
{
    std::string v(value);
    for (char &ch : v) {
        if (ch == '\t' || ch == '\n') {
            ch = ' ';
        }
    }
    return v;
}

std::string joinStd(const std::vector<std::string> &items, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(items[i]);
    }
    return out;
}

QString searchHumanLine(const Search::SearchRecord &r)
{
    const QString artist = r.artistName.empty() ? QStringLiteral("?") : QString::fromStdString(r.artistName);
    QString line = QStringLiteral("%1 - %2").arg(artist, QString::fromStdString(r.title));
    if (!r.albumTitle.empty()) {
        line += QStringLiteral(" [%1]").arg(QString::fromStdString(r.albumTitle));
    }
    if (!r.date.empty()) {
        line += QStringLiteral(" (%1)").arg(QString::fromStdString(r.date));
    }
    if (r.durationMs > 0) {
        line += QStringLiteral("  %1").arg(formatSeconds(static_cast<double>(r.durationMs) / 1000.0));
    }
    return line;
}

QString featuresDbPath()
{
    return QString::fromStdString(StoreGeneration::process().features());
}

Json featureStatusJson(const QString &path, bool found, bool open, const FeatureStore::Status &status,
                       int schemaVersion, const QString &message = {})
{
    Json object{
        {"path", jsonqt::jstr(path)},
        {"found", found},
        {"open", open},
        {"files", static_cast<int64_t>(status.files)},
        {"ok", static_cast<int64_t>(status.ok)},
        {"failed", static_cast<int64_t>(status.failed)},
        {"groups", static_cast<int64_t>(status.groups)},
        {"featured", static_cast<int64_t>(status.featured)},
        {"featured_fresh", static_cast<int64_t>(status.featuredFresh)},
        {"featured_stale", static_cast<int64_t>(status.featuredStale)},
        {"dsp_version", status.dspVersion},
        {"expected_dsp_version", status.expectedDspVersion},
        {"embedded_groups", static_cast<int64_t>(status.embeddedGroups)},
        {"embedding_model", status.embeddingModel},
        {"embedding_version", status.embeddingVersion},
        {"neighbor_rows", static_cast<int64_t>(status.neighborRows)},
    };
    if (schemaVersion > 0) {
        object["schema_version"] = schemaVersion;
    }
    if (!message.isEmpty()) {
        object["message"] = jsonqt::jstr(message);
    }
    return object;
}

std::vector<std::string> mediaTagsForPath(const Database &db, const std::string &path)
{
    std::vector<std::string> media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (const auto &[k, vals] : metadata.tags) {
        if (QString::fromStdString(k).compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) {
            for (const auto &v : vals) media.push_back(v);
        }
    }
    return media;
}

QualityRank::Copy qualityCopyForTrack(const Track &track, const std::vector<std::string> &mediaTags)
{
    return QualityRank::Copy{
        track.path,
        track.codec,
        track.bitDepth,
        track.sampleRateHz,
        track.bitrateKbps,
        mediaTags,
    };
}

struct DuplicateMember {
    Track track;
    std::vector<std::string> mediaTags;
    int qualityScore = 0;
    bool pinned = false;
};

QVector<DuplicateMember> duplicateMembers(Database &db, const FeatureStore &features,
                                          qint64 groupId, const std::string &pinnedPath,
                                          const SelectedRadioLibrary::Files *selected = nullptr,
                                          const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    QVector<DuplicateMember> members;
    const std::vector<std::string> paths = features.pathsInGroup(groupId);
    members.reserve(static_cast<qsizetype>(paths.size()));
    for (const std::string &path : paths) {
        Track track;
        std::vector<std::string> mediaTags;
        if (snapshot && snapshot->snapshot && !snapshot->hasBridged) {
            const auto idx = snapshot->snapshot->findFirstTrackByPath(path);
            if (!idx) continue;
            track = snapshot->snapshot->materializeRadioTrack(*idx, snapshot->delta.get());
            mediaTags = snapshot->snapshot->trackMediaTags(*idx);
        } else if (selected) {
            const auto file = selected->find(path);
            if (file == selected->cend()) continue;
            track = file->second.track;
            mediaTags = file->second.media;
        } else {
            track = db.trackForPath(path);
            if (track.path.empty()) continue;
            db.enrichTrackForStatus(track);
            mediaTags = mediaTagsForPath(db, path);
        }
        const QualityRank::Copy copy = qualityCopyForTrack(track, mediaTags);
        members.push_back({track, mediaTags, QualityRank::score(copy), path == pinnedPath});
    }
    std::sort(members.begin(), members.end(), [](const DuplicateMember &left, const DuplicateMember &right) {
        if (left.pinned != right.pinned) {
            return left.pinned;
        }
        if (left.qualityScore != right.qualityScore) {
            return left.qualityScore > right.qualityScore;
        }
        return left.track.path < right.track.path;
    });
    return members;
}

Json duplicateMemberJson(const DuplicateMember &member)
{
    return Json{
        {"path", member.track.path},
        {"codec", member.track.codec},
        {"bit_depth", member.track.bitDepth},
        {"sample_rate_hz", member.track.sampleRateHz},
        {"bitrate_kbps", member.track.bitrateKbps},
        {"quality_score", member.qualityScore},
        {"pinned", member.pinned},
        {"media", member.mediaTags},
    };
}

struct SemanticSearchResult {
    std::int64_t groupId = -1;
    double score = 0.0;
    DuplicateMember member;
};

DuplicateMember bestCopyForGroup(Database &db, const FeatureStore &features,
                                 std::int64_t groupId, const std::string &pinnedPath,
                                 const SelectedRadioLibrary::Files *files,
                                 const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    const QVector<DuplicateMember> members = duplicateMembers(db, features, groupId, pinnedPath, files, snapshot);
    if (members.isEmpty()) {
        return {};
    }

    std::vector<QualityRank::Copy> copies;
    copies.reserve(static_cast<std::size_t>(members.size()));
    for (const DuplicateMember &member : members) {
        copies.push_back(qualityCopyForTrack(member.track, member.mediaTags));
    }
    const std::string bestPath = QualityRank::bestPath(copies, pinnedPath);
    for (const DuplicateMember &member : members) {
        if (member.track.path == bestPath) {
            return member;
        }
    }
    return members.first();
}

QVector<SemanticSearchResult> rankSemanticMatches(const std::vector<float> &queryVector,
                                                  FeatureStore &features,
                                                  Database &db,
                                                  int limit,
                                                  QString *error,
                                                  const CoreStore *core,
                                                  const SelectedRadioLibrary::Files &files,
                                                  const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    const int maxCandidates = static_cast<int>(std::max<qsizetype>(static_cast<qsizetype>(limit) * 20, 500));
    std::size_t embeddingCount = 0;
    const auto ranked = features.rankSemantic(queryVector, maxCandidates, &embeddingCount);
    if (embeddingCount == 0) {
        if (error != nullptr) {
            *error = QStringLiteral("features.sqlite has no active embeddings; run muzaiten features refresh --semantic");
        }
        return {};
    }
    if (ranked.empty()) {
        if (error != nullptr) {
            *error = QStringLiteral("features.sqlite has no embeddings matching query dimension %1")
                         .arg(queryVector.size());
        }
        return {};
    }

    const bool useSnapshot = core != nullptr && snapshot != nullptr && snapshot->snapshot != nullptr && !snapshot->hasBridged;
    const std::unordered_map<std::int64_t, std::string> pins = core ? std::unordered_map<std::int64_t, std::string>{} : db.contentGroupPins();
    QVector<SemanticSearchResult> results;
    results.reserve(static_cast<qsizetype>(std::min<std::size_t>(static_cast<std::size_t>(limit), ranked.size())));
    for (const auto &match : ranked) {
        std::string pin;
        if (const auto pit = pins.find(match.groupId); pit != pins.end()) {
            pin = pit->second;
        }
        if (core) {
            for (const auto &path : features.pathsInGroup(match.groupId)) {
                bool pinned = false;
                if (useSnapshot) {
                    if (const auto idx = snapshot->snapshot->findFirstTrackByPath(path)) {
                        bool never = false, noLearn = false;
                        snapshot->snapshot->resolveRadioFlags(*idx, snapshot->delta.get(), never, noLearn, pinned);
                    }
                } else {
                    const auto it = files.find(path);
                    pinned = (it != files.cend() && it->second.contentPin);
                }
                if (pinned) {
                    pin = path;
                    break;
                }
            }
        }
        const DuplicateMember member = bestCopyForGroup(
            db, features, match.groupId, pin,
            (core && !useSnapshot) ? &files : nullptr,
            useSnapshot ? snapshot : nullptr);
        if (member.track.path.empty()) {
            continue;
        }
        results.push_back({match.groupId, match.score, member});
        if (results.size() >= limit) {
            break;
        }
    }
    if (results.isEmpty() && error != nullptr) {
        *error = QStringLiteral("semantic search found embeddings, but no matching groups are present in library.sqlite");
    }
    return results;
}

Json semanticResultJson(const SemanticSearchResult &result)
{
    Json object = duplicateMemberJson(result.member);
    object["content_group_id"] = static_cast<int64_t>(result.groupId);
    object["score"] = result.score;
    object["title"] = result.member.track.title;
    object["artist"] = result.member.track.artistName;
    object["album_artist"] = result.member.track.albumArtistName;
    object["album"] = result.member.track.albumTitle;
    object["date"] = result.member.track.date;
    object["duration"] = std::round(static_cast<double>(result.member.track.durationMs) / 10.0) / 100.0;
    object["rating"] = result.member.track.rating0To100;
    return object;
}

QString qualitySummary(const DuplicateMember &member)
{
    QStringList parts;
    if (!member.track.codec.empty()) {
        parts << QString::fromStdString(member.track.codec);
    }
    if (member.track.bitDepth > 0 || member.track.sampleRateHz > 0) {
        QString rateDepth;
        if (member.track.bitDepth > 0) {
            rateDepth += QStringLiteral("%1bit").arg(member.track.bitDepth);
        }
        if (member.track.sampleRateHz > 0) {
            if (!rateDepth.isEmpty()) {
                rateDepth += QLatin1Char('/');
            }
            rateDepth += QStringLiteral("%1Hz").arg(member.track.sampleRateHz);
        }
        parts << rateDepth;
    }
    if (member.track.bitrateKbps > 0) {
        parts << QStringLiteral("%1kbps").arg(member.track.bitrateKbps);
    }
    if (!member.mediaTags.empty()) {
        parts << QStringLiteral("MEDIA=%1").arg(QString::fromStdString(joinStd(member.mediaTags, "|")));
    }
    parts << QStringLiteral("score=%1").arg(member.qualityScore);
    return parts.join(QLatin1Char(' '));
}

QString oneLine(const QString &value)
{
    QString v = value;
    v.replace(QLatin1Char('\n'), QLatin1Char(' '));
    v.replace(QLatin1Char('\r'), QLatin1Char(' '));
    return v;
}

bool hasNonAscii(const QString &s)
{
    for (const QChar c : s) {
        if (c.unicode() > 127) {
            return true;
        }
    }
    return false;
}

Json genreRowsToJson(const std::vector<GenreCuration::ReportRow> &rows)
{
    Json array = Json::array();
    for (const GenreCuration::ReportRow &row : rows) {
        array.push_back(Json{
            {"genre", row.genre},
            {"df", row.df},
            {"idf", row.idf},
            {"canonical", row.canonical},
            {"status", row.status},
            {"sample_artists", row.sampleArtists},
            {"flags", row.flags},
        });
    }
    return array;
}

void printGenreReportTable(const std::vector<GenreCuration::ReportRow> &rows, int taggedTrackTotal)
{
    int genreWidth = 5;
    int canonicalWidth = 9;
    int sampleWidth = 14;
    for (const GenreCuration::ReportRow &row : rows) {
        genreWidth = std::max(genreWidth, static_cast<int>(QString::fromStdString(row.genre).size()));
        canonicalWidth = std::max(canonicalWidth, static_cast<int>(QString::fromStdString(row.canonical).size()));
        sampleWidth = std::max(sampleWidth, static_cast<int>(QString::fromStdString(joinStd(row.sampleArtists, ", ")).size()));
    }

    muzaiten::core::ConsoleWriter out(stdout);
    out << "genre-report: " << rows.size() << " genres, " << taggedTrackTotal << " tagged tracks\n";
    out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7\n")
               .arg(QStringLiteral("genre"), -genreWidth)
               .arg(QStringLiteral("df"), 6)
               .arg(QStringLiteral("idf"), 6)
               .arg(QStringLiteral("canonical"), -canonicalWidth)
               .arg(QStringLiteral("status"), -8)
               .arg(QStringLiteral("sample_artists"), -sampleWidth)
               .arg(QStringLiteral("flags"));
    for (const GenreCuration::ReportRow &row : rows) {
        out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7\n")
                   .arg(QString::fromStdString(row.genre), -genreWidth)
                   .arg(row.df, 6)
                   .arg(QString::number(row.idf, 'f', 3), 6)
                   .arg(QString::fromStdString(row.canonical), -canonicalWidth)
                   .arg(QString::fromStdString(row.status), -8)
                   .arg(QString::fromStdString(joinStd(row.sampleArtists, ", ")), -sampleWidth)
                   .arg(QString::fromStdString(joinStd(row.flags, ",")));
    }
    out << "genre-report: end, " << rows.size() << " genres, " << taggedTrackTotal << " tagged tracks\n";
}

void printGenreReportTsv(const std::vector<GenreCuration::ReportRow> &rows, int taggedTrackTotal)
{
    muzaiten::core::ConsoleWriter out(stdout);
    out << "# vocabulary_size\t" << rows.size() << "\ttagged_track_total\t" << taggedTrackTotal << '\n';
    out << "genre\tdf\tidf\tcanonical\tstatus\tsample_artists\tflags\n";
    for (const GenreCuration::ReportRow &row : rows) {
        out << tsvField(row.genre) << '\t'
            << row.df << '\t'
            << QString::number(row.idf, 'f', 6) << '\t'
            << tsvField(row.canonical) << '\t'
            << row.status << '\t'
            << tsvField(joinStd(row.sampleArtists, ", ")) << '\t'
            << tsvField(joinStd(row.flags, ",")) << '\n';
    }
    out << "# end\tvocabulary_size\t" << rows.size() << "\ttagged_track_total\t" << taggedTrackTotal << '\n';
}

void printRadioReasons(const Json &response)
{
    muzaiten::core::ConsoleWriter out(stdout);

    if (!jsonqt::boolField(response, "active")) {
        out << "radio: inactive\n";
        return;
    }

    const QString kind = jsonqt::qstr(response, "kind", QStringLiteral("radio"));
    const Json picks = jsonqt::fieldArray(response, "picks");
    out << "radio: " << (kind.isEmpty() ? QStringLiteral("active") : kind)
        << " (" << static_cast<qsizetype>(picks.size()) << " explained picks)\n";
    for (size_t i = 0; i < picks.size(); ++i) {
        const Json &pick = picks.at(i);
        const QString path = jsonqt::qstr(pick, "path");
        const QString artist = jsonqt::qstr(pick, "artist");
        const QString title = jsonqt::qstr(pick, "title");
        QString label = path;
        if (!artist.isEmpty() || !title.isEmpty()) {
            label = QStringLiteral("%1 - %2").arg(artist.isEmpty() ? QStringLiteral("?") : artist,
                                                  title.isEmpty() ? QStringLiteral("?") : title);
        }
        out << QStringLiteral("%1. %2\n").arg(static_cast<int>(i + 1), 3).arg(label);
        if (label != path && !path.isEmpty()) {
            out << "    " << path << '\n';
        }
        const QString sentence = jsonqt::qstr(pick, "sentence");
        if (!sentence.isEmpty()) {
            out << "    " << sentence << '\n';
        }
        const QString breakdown = jsonqt::qstr(pick, "breakdown");
        if (!breakdown.isEmpty()) {
            out << "    " << breakdown << '\n';
        }
    }
}

constexpr const char kRadioScoringWeightsKey[] = "radio.scoringWeights";

Json jsonObjectFromBytes(std::string_view json)
{
    const auto parsed = muzaiten::native::parseJson(json);
    return (parsed && parsed->is_object()) ? *parsed : Json::object();
}

QString prettyJson(std::string_view json)
{
    const auto document = muzaiten::native::parseJson(json);
    return document ? QString::fromStdString(muzaiten::native::dumpJson(*document, 4)).trimmed() : QString();
}

bool parseWeightsForCli(std::string_view json, TrackScorer::Weights *weights, QString *error)
{
    std::string parseError;
    const TrackScorer::Weights parsed = TrackScorer::weightsFromJson(json, &parseError);
    if (!parseError.empty()) {
        if (error != nullptr) {
            *error = QString::fromStdString(parseError);
        }
        return false;
    }
    if (weights != nullptr) {
        *weights = parsed;
    }
    return true;
}

bool loadRadioProfiles(const StoreGeneration &generation, RadioProfileStore *profiles)
{
    if (profiles == nullptr) {
        return false;
    }

    std::string legacyWeights;
    const std::string libraryPath = generation.library().path();
    if (pathExists(QString::fromStdString(libraryPath))) {
        Database db("muzaiten-radio-profiles-" + muzaiten::native::randomUuidV4());
        if (!(generation.selectedCore() ? db.openReadOnly(libraryPath) : db.open(libraryPath))) {
            return false;
        }
        legacyWeights = db.setting(kRadioScoringWeightsKey);
    }
    return profiles->load(legacyWeights);
}

bool loadRadioProfilesForExchange(const StoreGeneration &generation, RadioProfileStore *profiles)
{
    if (pathExists(QString::fromStdString(RadioProfileStore::storagePath()))) {
        return profiles->load();
    }
    std::string legacyWeights;
    const std::string libraryPath = generation.library().path();
    if (pathExists(QString::fromStdString(libraryPath))) {
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(libraryPath), opts);
        if (!opened) {
            return false;
        }
        if (auto stmt = opened->prepare("SELECT value FROM app_settings WHERE key = ?;")) {
            stmt->bind(1, std::string_view(kRadioScoringWeightsKey));
            if (auto row = stmt->step(); row && *row) {
                legacyWeights = stmt->columnText(0);
            }
        }
    }
    return profiles->load(legacyWeights, false);
}

std::string activeWeightsJson(const RadioProfileStore &profiles)
{
    return TrackScorer::weightsToJson(profiles.activeProfile().weights);
}

Json weightsDiffJson(std::string_view activeJson, std::string_view suggestedJson)
{
    const Json active = jsonObjectFromBytes(activeJson);
    const Json suggested = jsonObjectFromBytes(suggestedJson);
    QStringList keys = jsonqt::objectKeys(active);
    for (const QString &key : jsonqt::objectKeys(suggested)) {
        if (!keys.contains(key)) {
            keys.push_back(key);
        }
    }
    keys.sort(Qt::CaseInsensitive);

    Json diff = Json::object();
    for (const QString &key : keys) {
        const std::string keyStr = jsonqt::jstr(key);
        const Json *activePtr = jsonqt::findField(active, keyStr);
        const Json *suggestedPtr = jsonqt::findField(suggested, keyStr);
        bool changed = false;
        if (activePtr && suggestedPtr) {
            const bool bothNumeric = activePtr->is_number() && suggestedPtr->is_number();
            changed = bothNumeric
                ? std::abs(activePtr->get<double>() - suggestedPtr->get<double>()) > 0.000001
                : *activePtr != *suggestedPtr;
        } else {
            changed = (activePtr != nullptr) != (suggestedPtr != nullptr);
        }
        if (changed) {
            diff[keyStr] = Json{
                {"active", activePtr ? *activePtr : Json(nullptr)},
                {"suggested", suggestedPtr ? *suggestedPtr : Json(nullptr)},
            };
        }
    }
    return diff;
}

Json componentResultJson(const WeightLearner::ComponentResult &row,
                         const TrackScorer::Weights &activeWeights)
{
    double activeWeight = 0.0;
    WeightLearner::componentWeight(activeWeights, row.componentName, &activeWeight);
    return Json{
        {"component", row.componentName},
        {"weight_key", row.weightKey},
        {"coefficient", row.coefficient},
        {"multiplier", row.multiplier},
        {"default_weight", row.defaultWeight},
        {"active_weight", activeWeight},
        {"suggested_weight", row.suggestedWeight},
        {"non_zero_samples", row.nonZeroSamples},
    };
}

Json componentResultsJson(const std::vector<WeightLearner::ComponentResult> &components,
                          const TrackScorer::Weights &activeWeights)
{
    Json array = Json::array();
    for (const WeightLearner::ComponentResult &row : components) {
        array.push_back(componentResultJson(row, activeWeights));
    }
    return array;
}

void printRadioLearnPlain(const WeightLearner::Result &learned,
                          const TrackScorer::Weights &activeWeights,
                          std::string_view activeJson,
                          const WeightLearnerData::LoadResult &load,
                          const QString &profileName,
                          bool dryRun)
{
    muzaiten::core::ConsoleWriter out(stdout);
    out << "radio-learn: " << learned.sampleCount << " labeled picks ("
        << learned.positiveLabels << " early skips)\n";
    out << "samples: " << load.playSamples << " from plays, " << load.removalSamples
        << " from unheard queue removals (label weight " << WeightLearnerData::kRemovalWeight << ")\n";
    out << "join window: " << WeightLearnerData::kJoinWindowSecs << " seconds\n";
    if (load.skippedInvalidWeights > 0 || load.skippedNoSignals > 0) {
        out << "skipped rows: " << load.skippedInvalidWeights << " invalid weights, "
            << load.skippedNoSignals << " without learnable components\n";
    }

    out << "component        multiplier  default   active    suggested  samples\n";
    for (const WeightLearner::ComponentResult &row : learned.components) {
        double activeWeight = 0.0;
        WeightLearner::componentWeight(activeWeights, row.componentName, &activeWeight);
        out << QStringLiteral("%1  %2  %3  %4  %5  %6\n")
                   .arg(QString::fromStdString(row.componentName), -14)
                   .arg(QString::number(row.multiplier, 'f', 3), 10)
                   .arg(QString::number(row.defaultWeight, 'f', 3), 8)
                   .arg(QString::number(activeWeight, 'f', 3), 8)
                   .arg(QString::number(row.suggestedWeight, 'f', 3), 9)
                   .arg(row.nonZeroSamples, 7);
    }

    out << "suggested weights:\n" << prettyJson(learned.suggestedWeightsJson) << '\n';
    const Json diff = weightsDiffJson(activeJson, learned.suggestedWeightsJson);
    out << "diff vs active:\n";
    if (diff.empty()) {
        out << "  (none)\n";
    } else {
        for (const auto &[key, row] : diff.items()) {
            out << "  " << QString::fromStdString(key) << ": "
                << QString::number(jsonqt::doubleField(row, "active"), 'f', 6)
                << " -> "
                << QString::number(jsonqt::doubleField(row, "suggested"), 'f', 6)
                << '\n';
        }
    }

    if (dryRun) {
        out << "radio-learn: dry run; no profile saved\n";
    } else {
        out << "radio-learn: saved profile " << profileName
            << "; apply later with radio-weights apply " << profileName << '\n';
    }
}

int runRadioLearn(QStringList arguments, bool json)
{
    bool dryRun = false;
    int minSamples = 200;
    for (int i = 0; i < arguments.size(); ++i) {
        const QString word = arguments.at(i);
        if (word == QLatin1String("--dry-run")) {
            dryRun = true;
        } else if (word == QLatin1String("--min-samples")) {
            bool ok = false;
            if (i + 1 >= arguments.size() || (minSamples = arguments.at(++i).toInt(&ok)) <= 0 || !ok) {
                return fail(QStringLiteral("radio-learn --min-samples needs a positive number"));
            }
        } else if (word.startsWith(QLatin1String("--"))) {
            return fail(QStringLiteral("unknown radio-learn option \"%1\"").arg(word));
        } else {
            return fail(QStringLiteral("radio-learn does not take positional arguments"));
        }
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    const auto history = generation.history(!selected);
    const QString historyPath = QString::fromStdString(history.path());
    if (!selected && !pathExists(historyPath)) {
        return fail(QStringLiteral("history database not found at %1").arg(historyPath));
    }

    RadioProfileStore profiles;
    if (!loadRadioProfiles(generation, &profiles)) {
        return fail(QStringLiteral("could not load radio profiles"));
    }
    const std::string activeJson = activeWeightsJson(profiles);
    std::string activeError;
    const TrackScorer::Weights activeWeights = TrackScorer::weightsFromJson(activeJson, &activeError);
    if (!activeError.empty()) {
        return fail(QString::fromStdString(activeError));
    }

    WeightLearnerData::LoadResult load;
    if (selected) {
        const auto snapshot = HistoryStore::open(*selected);
        if (!snapshot) return fail(QString::fromStdString(snapshot.error().detail));
        load = WeightLearnerData::loadSamples(*snapshot);
    } else {
        load = WeightLearnerData::loadSamplesFromFile(history);
    }
    if (!load.error.empty()) {
        return fail(QString::fromStdString(load.error));
    }

    WeightLearner::Options options;
    options.minSamples = minSamples;
    options.minPositiveLabels = minSamples == 200 ? 20 : std::max(1, minSamples / 10);
    const WeightLearner::Result learned = WeightLearner::learn(load.samples, options);
    if (!learned.ok) {
        return fail(QString::fromStdString(learned.error));
    }

    QString profileName;
    if (!dryRun) {
        profileName = QStringLiteral("learned-%1").arg(currentLocalDateCompact());
        RadioProfile learnedProfile = profiles.activeProfile();
        learnedProfile.weights = learned.suggestedWeights;
        learnedProfile.origin = RadioProfile::Origin::Learned;
        if (!profiles.saveProfile(profileName.toStdString(), learnedProfile) || !profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
    }

    if (json) {
        muzaiten::core::ConsoleWriter out(stdout);
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"dry_run", dryRun},
            {"profile", profileName.isEmpty() ? Json(nullptr) : Json(jsonqt::jstr(profileName))},
            {"sample_count", learned.sampleCount},
            {"positive_labels", learned.positiveLabels},
            {"play_samples", load.playSamples},
            {"removal_samples", load.removalSamples},
            {"removal_weight", WeightLearnerData::kRemovalWeight},
            {"min_samples", options.minSamples},
            {"min_positive_labels", options.minPositiveLabels},
            {"join_window_seconds", WeightLearnerData::kJoinWindowSecs},
            {"skipped_invalid_weights", load.skippedInvalidWeights},
            {"skipped_no_signals", load.skippedNoSignals},
            {"components", componentResultsJson(learned.components, activeWeights)},
            {"active", jsonObjectFromBytes(activeJson)},
            {"suggested", jsonObjectFromBytes(learned.suggestedWeightsJson)},
            {"diff", weightsDiffJson(activeJson, learned.suggestedWeightsJson)},
        }) << '\n';
    } else {
        printRadioLearnPlain(learned, activeWeights, activeJson, load, profileName, dryRun);
    }
    return 0;
}

int runRadioTaste(QStringList arguments)
{
    if (arguments.isEmpty()) {
        return fail(QStringLiteral("radio-taste needs export, import, list or remove."));
    }
    const QString verb = arguments.takeFirst();
    std::string error;
    if (verb == QLatin1String("list") || verb == QLatin1String("remove")) {
        if (verb == QLatin1String("remove")) {
            if (arguments.size() != 1) return fail(QStringLiteral("radio-taste remove needs one seed name."));
            StoreGeneration::process();
            if (!TasteProfiles::remove(arguments.first().toStdString(), &error)) {
                return fail(error.empty() ? QStringLiteral("radio-taste remove needs one seed name.") : QString::fromStdString(error));
            }
            return 0;
        }
        if (!arguments.isEmpty()) {
            return fail(QStringLiteral("radio-taste list takes no arguments."));
        }
        StoreGeneration::process();
        std::map<std::string, TasteProfile> profiles;
        if (!TasteProfiles::load(&profiles, &error)) {
            return fail(QString::fromStdString(error));
        }
        muzaiten::core::ConsoleWriter out(stdout);
        for (const auto &[k, v] : profiles) {
            out << k << '\n';
        }
        return 0;
    }
    const bool exporting = verb == QLatin1String("export");
    if (!exporting && verb != QLatin1String("import")) {
        return fail(QStringLiteral("Unknown radio-taste verb."));
    }
    bool optIn = false;
    bool dryRun = false;
    bool replace = false;
    bool decades = false;
    QString name;
    QStringList files;
    for (int i = 0; i < arguments.size(); ++i) {
        const QString word = arguments.at(i);
        if (word == QLatin1String("--dry-run")) {
            dryRun = true;
        } else if (word == QLatin1String("--replace")) {
            replace = true;
        } else if (exporting && word == QLatin1String("--opt-in")) {
            optIn = true;
        } else if (exporting && word == QLatin1String("--decades")) {
            decades = true;
        } else if (!exporting && word == QLatin1String("--name") && i + 1 < arguments.size()) {
            name = arguments.at(++i);
            if (name.startsWith(QLatin1String("--"))) {
                return fail(QStringLiteral("radio-taste import --name needs a seed name."));
            }
        } else if (word.startsWith(QLatin1String("--"))) {
            return fail(QStringLiteral("Unknown radio-taste option: %1.").arg(word));
        } else {
            files.append(word);
        }
    }
    if (files.size() != 1 || files.first().isEmpty() || (!exporting && !TasteProfiles::validName(name.toStdString()))) {
        return fail(QStringLiteral("radio-taste needs one local file; import also needs --name <seed>."));
    }
    TasteProfile profile;
    if (exporting) {
        if (!optIn) {
            return fail(QStringLiteral("Taste export requires explicit opt-in on every invocation: --opt-in."));
        }
        const auto generation = StoreGeneration::process();
        if (!TasteProfiles::fromLibrary(generation.library(), generation.features(), optIn,
                                       decades, &profile, &error, generation.selectedCore().get())) {
            return fail(QString::fromStdString(error));
        }
    } else {
        StoreGeneration::process();
        if (!TasteProfiles::read(files.first().toStdString(), &profile, &error)) return fail(QString::fromStdString(error));
    }
    std::string preview;
    if (!TasteProfiles::encode(profile, &preview, &error)) {
        return fail(QString::fromStdString(error));
    }
    muzaiten::core::ConsoleWriter out(stdout);
    out << preview;
    out.flush();
    muzaiten::core::ConsoleWriter diagnostics(stderr);
    diagnostics << TasteProfiles::contentsDescription() << '\n';
    diagnostics.flush();
    if (exporting) {
        if (!dryRun && !TasteProfiles::write(files.first().toStdString(), preview, replace, &error)) {
            return fail(QString::fromStdString(error));
        }
    } else if (!TasteProfiles::importProfile(name.toStdString(), profile, replace, dryRun, &error)) {
        return fail(QString::fromStdString(error));
    }
    diagnostics << (dryRun ? "Preview only; no file or seed saved.\n"
                          : exporting ? "Taste file saved locally.\n" : "Taste seed imported; selection is unchanged.\n");
    return 0;
}

int runRadioProfileExchange(const QString &verb, QStringList arguments, bool json)
{
    const bool exporting = verb == QLatin1String("export");
    bool dryRun = false;
    bool replace = false;
    bool allowLearned = false;
    QString profileName;
    QStringList files;
    for (int i = 0; i < arguments.size(); ++i) {
        const QString word = arguments.at(i);
        if (word == QLatin1String("--replace")) {
            replace = true;
        } else if (!exporting && word == QLatin1String("--dry-run")) {
            dryRun = true;
        } else if (exporting && word == QLatin1String("--allow-learned")) {
            allowLearned = true;
        } else if (exporting && word == QLatin1String("--profile")) {
            if (++i >= arguments.size() || arguments.at(i).trimmed().isEmpty()
                || arguments.at(i).startsWith(QLatin1String("--"))) {
                return fail(QStringLiteral("radio-weights export --profile needs a profile name"));
            }
            profileName = arguments.at(i);
        } else if (word.startsWith(QLatin1String("--"))) {
            return fail(QStringLiteral("unknown radio-weights %1 option: %2").arg(verb, word));
        } else {
            files.append(word);
        }
    }
    if (files.size() != 1 || files.first().isEmpty()) {
        return fail(QStringLiteral("radio-weights %1 needs exactly one local file").arg(verb));
    }
    RadioProfile profile;
    std::string error;
    if (!exporting && !RadioProfileExchange::read(files.first().toStdString(), &profile, &error)) {
        return fail(QString::fromStdString(error));
    }
    const auto generation = StoreGeneration::process();
    const std::string stateDir = AppPaths::stateDir(generation.profile(), true);
    muzaiten::native::LockFile instanceLock{std::filesystem::path(IpcSocket::lockPath(stateDir))};
    if (!exporting && !dryRun) {
        if (!muzaiten::native::ensureDir(std::filesystem::path(stateDir))) {
            return fail(QStringLiteral("Could not prepare the muzaiten state directory"));
        }
        if (!instanceLock.tryLock()) {
            return fail(QStringLiteral("Close the running muzaiten app before importing a radio profile"));
        }
    }
    RadioProfileStore profiles;
    if (!loadRadioProfilesForExchange(generation, &profiles)) {
        return fail(QStringLiteral("could not load radio profiles"));
    }
    bool exists = false;
    if (exporting) {
        if (profileName.isEmpty()) {
            profileName = QString::fromStdString(profiles.activeProfileName());
        }
        const std::string profileNameStd = profileName.toStdString();
        const auto it = std::find_if(profiles.profiles().cbegin(), profiles.profiles().cend(),
                                    [&profileNameStd](const RadioProfile &entry) { return entry.name == profileNameStd; });
        if (it == profiles.profiles().cend()) {
            return fail(QStringLiteral("radio-weights profile not found: %1").arg(profileName));
        }
        profile = *it;
        if (!RadioProfileExchange::write(files.first().toStdString(), profile, allowLearned, replace, &error)) {
            return fail(QString::fromStdString(error));
        }
    } else {
        exists = std::any_of(profiles.profiles().cbegin(), profiles.profiles().cend(),
                             [&profile](const RadioProfile &entry) { return entry.name == profile.name; });
        if (!profiles.importProfile(profile, replace, dryRun, &error)) {
            return fail(QString::fromStdString(error));
        }
    }
    std::string preview;
    RadioProfileExchange::encode(profile, true, &preview, &error);
    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"action", jsonqt::jstr(verb)},
            {"dry_run", dryRun},
            {"requires_replace", !exporting && exists},
            {"contents", RadioProfileExchange::contentsDescription()},
            {"profile", jsonObjectFromBytes(preview)},
        }) << '\n';
    } else {
        out << "radio-weights: " << (exporting ? "exported " : dryRun ? "preview " : "imported ")
            << profile.name << '\n' << RadioProfileExchange::contentsDescription() << '\n';
        out << preview;
        if (profile.origin == RadioProfile::Origin::Unknown) {
            out << "Unknown origin is exported as learned to preserve the taste warning.\n";
        }
        if (!exporting) {
            out << (dryRun ? "Dry run: no profile saved.\n" : "Active profile selection is unchanged.\n");
            if (exists && dryRun) {
                out << "A profile with this name exists; import requires --replace.\n";
            }
        }
    }
    return 0;
}

int runRadioWeights(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return fail(QStringLiteral("radio-weights needs a verb: get, set, save, apply, list, or remove"));
    }
    const QString verb = arguments.takeFirst();
    if (verb == QLatin1String("export") || verb == QLatin1String("import")) {
        return runRadioProfileExchange(verb, arguments, json);
    }
    const QSet<QString> validVerbs{
        QStringLiteral("get"),
        QStringLiteral("set"),
        QStringLiteral("save"),
        QStringLiteral("apply"),
        QStringLiteral("list"),
        QStringLiteral("remove"),
    };
    if (!validVerbs.contains(verb)) {
        return fail(QStringLiteral("radio-weights verb must be get, set, save, apply, list, or remove"));
    }
    if ((verb == QLatin1String("get") || verb == QLatin1String("list")) && !arguments.isEmpty()) {
        return fail(QStringLiteral("radio-weights %1 does not take arguments").arg(verb));
    }
    if ((verb == QLatin1String("save") || verb == QLatin1String("apply") || verb == QLatin1String("remove"))
        && arguments.size() != 1) {
        return fail(QStringLiteral("radio-weights %1 needs exactly one profile name").arg(verb));
    }
    if (verb == QLatin1String("set") && arguments.size() != 1) {
        return fail(QStringLiteral("radio-weights set needs exactly one JSON object"));
    }
    const auto generation = StoreGeneration::process();
    RadioProfileStore profiles;
    if (!loadRadioProfiles(generation, &profiles)) {
        return fail(QStringLiteral("could not load radio profiles"));
    }

    muzaiten::core::ConsoleWriter out(stdout);

    if (verb == QLatin1String("get")) {
        const std::string active = activeWeightsJson(profiles);
        if (json) {
            out << jsonqt::toJsonQString(Json{
                {"profile", profiles.activeProfileName()},
                {"active", jsonObjectFromBytes(active)},
                {"effective", jsonObjectFromBytes(active)},
            }) << '\n';
        } else {
            out << "active profile: " << profiles.activeProfileName() << '\n';
            out << "weights:\n" << prettyJson(active) << '\n';
        }
        return 0;
    }

    if (verb == QLatin1String("list")) {
        if (json) {
            Json array = Json::array();
            for (const RadioProfile &profile : profiles.profiles()) {
                array.push_back(Json{
                    {"name", profile.name},
                    {"weights", jsonObjectFromBytes(TrackScorer::weightsToJson(profile.weights))},
                    {"updated_at", profile.modifiedAtUtc},
                    {"active", profile.name == profiles.activeProfileName()},
                });
            }
            out << jsonqt::toJsonQString(array) << '\n';
        } else {
            for (const RadioProfile &profile : profiles.profiles()) {
                out << (profile.name == profiles.activeProfileName() ? "* " : "  ")
                    << profile.name << '\t' << profile.modifiedAtUtc << '\n';
            }
        }
        return 0;
    }

    if (verb == QLatin1String("set")) {
        const std::string raw = arguments.first().toStdString();
        TrackScorer::Weights weights;
        QString error;
        if (!parseWeightsForCli(raw, &weights, &error)) {
            return fail(error);
        }
        RadioProfile activeProfile = profiles.activeProfile();
        activeProfile.weights = weights;
        if (!profiles.previewActiveProfile(activeProfile)
            || !profiles.commitActivePreview()
            || !profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
        const std::string compact = TrackScorer::weightsToJson(weights);
        if (json) {
            out << jsonqt::toJsonQString(Json{
                {"ok", true},
                {"action", "set"},
                {"active", jsonObjectFromBytes(compact)},
                {"effective", jsonObjectFromBytes(TrackScorer::weightsToJson(weights))},
                {"takes_effect", "next application launch"},
            }) << '\n';
        } else {
            out << "radio-weights: set active profile weights; takes effect on next application launch\n";
        }
        return 0;
    }

    const QString profileName = arguments.first().trimmed();
    if (profileName.isEmpty()) {
        return fail(QStringLiteral("radio-weights %1 needs a non-empty profile name").arg(verb));
    }

    if (verb == QLatin1String("save")) {
        const std::string snapshot = activeWeightsJson(profiles);
        if (!profiles.saveProfile(profileName.toStdString(), profiles.activeProfile()) || !profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
        if (json) {
            out << jsonqt::toJsonQString(Json{
                {"ok", true},
                {"action", "save"},
                {"name", jsonqt::jstr(profileName)},
                {"weights", jsonObjectFromBytes(snapshot)},
            }) << '\n';
        } else {
            out << "radio-weights: saved profile " << profileName << '\n';
        }
        return 0;
    }

    if (verb == QLatin1String("apply")) {
        if (!profiles.setActiveProfileName(profileName.toStdString())) {
            return fail(QStringLiteral("radio-weights profile not found: %1").arg(profileName));
        }
        if (!profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
        if (json) {
            out << jsonqt::toJsonQString(Json{
                {"ok", true},
                {"action", "apply"},
                {"name", jsonqt::jstr(profileName)},
                {"active", jsonObjectFromBytes(activeWeightsJson(profiles))},
                {"takes_effect", "next application launch"},
            }) << '\n';
        } else {
            out << "radio-weights: selected profile " << profileName
                << "; takes effect on next application launch\n";
        }
        return 0;
    }

    if (profileName == QLatin1String("Default")) {
        return fail(QStringLiteral("radio-weights cannot remove the Default profile"));
    }
    if (!profiles.deleteProfile(profileName.toStdString())) {
        return fail(QStringLiteral("radio-weights profile not found: %1").arg(profileName));
    }
    if (!profiles.save()) {
        return fail(QStringLiteral("could not save radio profile"));
    }
    if (json) {
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"action", "remove"},
            {"name", jsonqt::jstr(profileName)},
        }) << '\n';
    } else {
        out << "radio-weights: removed profile " << profileName << '\n';
    }
    return 0;
}

// One NUL-terminated fzf record. Newline-separated lines:
//   1: clean path — hidden (--with-nth=2..), extracted by the queue/play actions
//   2..: pretty, colored display lines (artist/album/title/path)
//   last (only when the row has non-ASCII text): the folded romaji norm, dimmed
// fzf searches everything it displays, so the romaji line is what lets a romaji
// query match a kanji/accented row; for pure-ASCII rows the visible text already
// matches, so we omit it to keep them clean. Colors use the standard 16-color
// palette so they respect the terminal theme.
QByteArray pickerRecord(const Search::SearchRecord &r)
{
    const QString artist = oneLine(r.artistName.empty() ? QStringLiteral("Unknown Artist") : QString::fromStdString(r.artistName));
    const QString album  = oneLine(r.albumTitle.empty() ? QStringLiteral("Unknown Album") : QString::fromStdString(r.albumTitle));
    const QString title  = oneLine(r.title.empty() ? QString::fromStdString(r.filename) : QString::fromStdString(r.title));
    const QString path   = oneLine(QString::fromStdString(r.path));

    // ♪ and ▸ render one column wide, 💿 and 📁 two — so the narrow ones get an
    // extra space to align the text column across all rows (cf. ndl's
    // align_prefixes). The dim reading line is indented to match.
    QString block = path + QLatin1Char('\n');                                 // line 1: hidden, for actions
    block += QStringLiteral("\033[36m♪  %1\033[0m\n").arg(artist);            // cyan
    block += QStringLiteral("\033[33m💿 %1\033[0m").arg(album);               // yellow
    if (!r.date.empty()) {
        block += QStringLiteral(" \033[90m(%1)\033[0m").arg(oneLine(QString::fromStdString(r.date)));
    }
    block += QLatin1Char('\n');
    block += QStringLiteral("\033[32m▸  %1\033[0m").arg(title);               // green
    if (r.durationMs > 0) {
        block += QStringLiteral(" \033[90m[%1]\033[0m").arg(formatSeconds(static_cast<double>(r.durationMs) / 1000.0));
    }
    block += QLatin1Char('\n');
    block += QStringLiteral("\033[90m📁 %1\033[0m").arg(path);                // dim path (searchable)

    if (hasNonAscii(title + artist + album)) {
        const QString norm = oneLine(QString::fromStdString(r.normTitle) + QLatin1Char(' ')
                                     + QString::fromStdString(r.normArtist) + QLatin1Char(' ')
                                     + QString::fromStdString(r.normAlbum)).replace(QChar(Search::Fold::kSegmentSeparator), QLatin1Char(' '));
        if (!norm.trimmed().isEmpty()) {
            block += QStringLiteral("\n\033[90m   %1\033[0m").arg(norm);      // dim romaji reading, aligned
        }
    }

    QByteArray bytes = block.toUtf8();
    bytes.append('\0');
    return bytes;
}

// Interactive fzf picker over the whole library. fzf does the fuzzy matching
// (against our pre-folded field), so romaji finds kanji; Return queues the
// selection, Alt-Return plays it — both via `muzaiten enqueue` over IPC.
// fzf is launched before the index loads and records are streamed in, so the
// TUI appears instantly and fills progressively.
int runPicker(const QString &fzfPath, bool fuzzy, bool refresh)
{
    const auto generation = StoreGeneration::process();
    const auto library = generation.library();
    const QString libraryPath = QString::fromStdString(library.path());
    if (!pathExists(libraryPath)) {
        return fail(QStringLiteral("library database not found at %1").arg(libraryPath));
    }
    const auto shellQuote = [](const QString &value) {
        QString escaped = value;
        escaped.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
        return QLatin1Char('\'') + escaped + QLatin1Char('\'');
    };
    std::error_code selfEc;
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", selfEc);
    const QString selfPath = (!selfEc && !selfExe.empty())
        ? QString::fromStdString(selfExe.string())
        : QStringLiteral("muzaiten");
    const QString quotedSelf = shellQuote(selfPath);
    // From the selected NUL records ({+f}), emit each path (line 1) NUL-separated
    // and pipe to `enqueue --stdin0`, so even thousands of marks fit (no ARG_MAX).
    const QString extract = QStringLiteral(
        "awk 'BEGIN{RS=\"\\0\"} NF{split($0,a,\"\\n\"); printf \"%s\\0\", a[1]}' {+f}");
    const QString queueAction = QStringLiteral("execute-silent(%1 | %2 enqueue --stdin0)+clear-selection")
                                    .arg(extract, quotedSelf);
    const QString playAction = QStringLiteral("execute-silent(%1 | %2 enqueue --stdin0 --play)+clear-selection")
                                   .arg(extract, quotedSelf);

    QStringList args{
        QStringLiteral("--read0"), QStringLiteral("--ansi"), QStringLiteral("--multi"),
        QStringLiteral("--height=100%"), QStringLiteral("--cycle"), QStringLiteral("--gap=1"),
        QStringLiteral("--highlight-line"), QStringLiteral("--delimiter=\n"),
        QStringLiteral("--with-nth=2.."),
        QStringLiteral("--prompt=♪ "), QStringLiteral("--marker-multi-line=╻┃╹"),
        QStringLiteral("--preview=printf '%s\\n' {} | tail -n +2"),
        QStringLiteral("--preview-window=down:4:wrap:hidden"),
        QStringLiteral("--bind=return:") + queueAction,
        QStringLiteral("--bind=alt-return:") + playAction,
        QStringLiteral("--bind=tab:toggle+down"),
        QStringLiteral("--bind=ctrl-space:toggle"),
        QStringLiteral("--bind=ctrl-a:select-all"),
        QStringLiteral("--bind=ctrl-/:toggle-preview"),
        QStringLiteral("--bind=esc:cancel"),
    };
    if (!fuzzy) {
        args.prepend(QStringLiteral("--exact"));
    }

    const std::string fzfExe = fzfPath.toStdString();
    std::vector<std::string> argStrings;
    argStrings.reserve(static_cast<size_t>(args.size()) + 1);
    argStrings.push_back(fzfExe);
    for (const QString &a : args) {
        argStrings.push_back(a.toStdString());
    }
    std::vector<char *> argv;
    argv.reserve(argStrings.size() + 1);
    for (std::string &s : argStrings) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    int stdinPipe[2] = {-1, -1};
    int execErrPipe[2] = {-1, -1};
    if (::pipe2(stdinPipe, O_CLOEXEC) != 0) {
        return fail(QStringLiteral("could not start fzf"));
    }
    if (::pipe2(execErrPipe, O_CLOEXEC) != 0) {
        ::close(stdinPipe[0]);
        ::close(stdinPipe[1]);
        return fail(QStringLiteral("could not start fzf"));
    }

    const pid_t fzfPid = ::fork();
    if (fzfPid < 0) {
        ::close(stdinPipe[0]);
        ::close(stdinPipe[1]);
        ::close(execErrPipe[0]);
        ::close(execErrPipe[1]);
        return fail(QStringLiteral("could not start fzf"));
    }
    if (fzfPid == 0) {
        ::close(stdinPipe[1]);
        ::close(execErrPipe[0]);
        if (::dup2(stdinPipe[0], STDIN_FILENO) < 0) {
            const int err = errno;
            (void)::write(execErrPipe[1], &err, sizeof(err));
            ::_exit(127);
        }
        if (stdinPipe[0] != STDIN_FILENO) {
            ::close(stdinPipe[0]);
        }
        ::execv(fzfExe.c_str(), argv.data());
        const int err = errno;
        (void)::write(execErrPipe[1], &err, sizeof(err));
        ::_exit(127);
    }

    ::close(stdinPipe[0]);
    ::close(execErrPipe[1]);
    int execErr = 0;
    const ssize_t errRead = ::read(execErrPipe[0], &execErr, sizeof(execErr));
    ::close(execErrPipe[0]);
    if (errRead > 0) {
        ::close(stdinPipe[1]);
        int st = 0;
        while (::waitpid(fzfPid, &st, 0) < 0 && errno == EINTR) {}
        return fail(QStringLiteral("could not start fzf"));
    }

    int stdinFd = stdinPipe[1];
    bool pipeClosed = false;
    auto oldSigPipe = std::signal(SIGPIPE, SIG_IGN);
    const auto restoreSigPipe = muzaiten::native::makeScopeGuard([oldSigPipe] {
        std::signal(SIGPIPE, oldSigPipe);
    });
    const auto closeStdin = [&stdinFd] {
        if (stdinFd >= 0) {
            ::close(stdinFd);
            stdinFd = -1;
        }
    };

    // fzf is now visible (empty). Stream records into it as they load so rows
    // appear progressively instead of after a blocking full read.
    const auto sink = [&stdinFd, &pipeClosed](const Search::SearchRecord &r) {
        if (pipeClosed || stdinFd < 0) {
            return; // user already quit; stop feeding
        }
        const QByteArray payload = pickerRecord(r);
        size_t offset = 0;
        const size_t total = static_cast<size_t>(payload.size());
        while (offset < total) {
            const ssize_t n = ::write(stdinFd, payload.constData() + offset, total - offset);
            if (n > 0) {
                offset += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            pipeClosed = true;
            return;
        }
    };
    const SearchCli::LoadResult load = SearchCli::streamRecords(library, sink, refresh, generation.selectedCore());
    closeStdin();
    if (!load.ok) {
        (void)::kill(fzfPid, SIGTERM);
        const muzaiten::native::Deadline grace(2000);
        int st = 0;
        while (::waitpid(fzfPid, &st, WNOHANG) == 0) {
            if (grace.hasExpired()) {
                (void)::kill(fzfPid, SIGKILL);
                while (::waitpid(fzfPid, &st, 0) < 0 && errno == EINTR) {}
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return fail(load.error);
    }
    int st = 0;
    while (::waitpid(fzfPid, &st, 0) < 0 && errno == EINTR) {}
    return 0;
}

// `muzaiten search` — standalone, fold-aware library search. Opens the
// library DB directly and queries the folded-index cache (no running instance
// required). With no query in a terminal it launches an fzf picker; piped, it
// dumps the whole library. Default output is TSV; --plain a human block; --json
// an array.
int runSearch(QStringList arguments, bool json)
{
    bool refresh = false, plain = false, fuzzy = false, clearCache = false, cacheInfo = false;
    int limit = 0;
    QStringList queryWords;
    for (int i = 0; i < arguments.size(); ++i) {
        const QString w = arguments.at(i);
        if (w == QLatin1String("--limit")) {
            bool ok = false;
            if (i + 1 >= arguments.size() || (limit = arguments.at(++i).toInt(&ok)) <= 0 || !ok) {
                return fail(QStringLiteral("search --limit needs a positive number"));
            }
        } else if (w == QLatin1String("--refresh")) {
            refresh = true;
        } else if (w == QLatin1String("--cache-info")) {
            cacheInfo = true;
        } else if (w == QLatin1String("--plain")) {
            plain = true;
        } else if (w == QLatin1String("--fuzzy")) {
            fuzzy = true;
        } else if (w == QLatin1String("--clear-cache")) {
            clearCache = true;
        } else if (w.startsWith(QLatin1String("--"))) {
            return fail(QStringLiteral("unknown search option \"%1\"").arg(w));
        } else {
            queryWords.push_back(w);
        }
    }

    if (clearCache) {
        const auto generation = StoreGeneration::process();
        QString path;
        const bool removed = SearchCli::clearCache(&path, generation.selectedCore());
        std::fprintf(stderr, removed ? "cleared cache: %s\n" : "no cache to clear: %s\n", qPrintable(path));
        return 0;
    }

    // No query on a terminal with fzf → interactive picker. It loads (and streams)
    // its own data, so we dispatch before the blocking loadIndex below.
    if (cacheInfo && !queryWords.isEmpty()) return fail(QStringLiteral("search --cache-info takes no query"));
    if (queryWords.isEmpty() && !cacheInfo) {
        const bool isTty = ::isatty(fileno(stdout)) != 0;
        const QString fzf = findExecutableInPath(QStringLiteral("fzf"));
        if (isTty && !fzf.isEmpty() && !plain && !json) {
            return runPicker(fzf, fuzzy, refresh);
        }
        if (isTty && fzf.isEmpty()) {
            return fail(QStringLiteral("no query given and fzf not found; install fzf for the "
                                       "interactive picker, pass a query, or pipe for a full dump"));
        }
        // Piped / --plain / --json with no query → fall through to the full dump.
    }

    Search::SearchIndex index;
    const auto generation = StoreGeneration::process();
    const SearchCli::LoadResult load = SearchCli::loadIndex(generation.library(), index, refresh, generation.selectedCore());
    if (!load.ok) {
        return fail(load.error);
    }
    if (cacheInfo) {
        const Json info{
            {"schema", "muzaiten-search-cache/1"},
            {"reason", jsonqt::jstr(load.cacheReason)},
            {"used_cache", load.usedCache},
            {"rebuilt", load.rebuilt},
            {"source_revision", static_cast<int64_t>(load.sourceRevision)},
            {"track_count", load.trackCount},
        };
        muzaiten::core::ConsoleWriter(stdout) << muzaiten::native::dumpJson(info) << '\n';
        return 0;
    }

    // Select which records to emit: the matched set, or the whole library (dump).
    std::vector<Search::ScoredResult> results; // owns the matched records; outlives the pointers below
    QVector<const Search::SearchRecord *> records;
    if (queryWords.isEmpty()) {
        for (const Search::SearchRecord &r : index.records()) {
            records.push_back(&r);
        }
    } else {
        const Search::SearchQuery query = Search::SearchQuery::parse(queryWords.join(QLatin1Char(' ')).toStdString());
        int total = 0;
        results = index.match(query, fuzzy, {}, &total);
        records.reserve(static_cast<qsizetype>(results.size()));
        for (const Search::ScoredResult &sr : results) {
            records.push_back(&sr.rec);
        }
    }
    if (limit > 0 && records.size() > limit) {
        records.resize(limit);
    }

    muzaiten::core::ConsoleWriter out(stdout);

    if (json) {
        Json array = Json::array();
        for (const Search::SearchRecord *r : records) {
            Json row{
                {"path", TrackJson::publicPath(r->path)},
                {"title", r->title},
                {"artist", r->artistName},
                {"album", r->albumTitle},
                {"date", r->date},
                {"duration", std::round(static_cast<double>(r->durationMs) / 10.0) / 100.0},
                {"rating", r->rating0To100},
            };
            const auto portable = TrackJson::portable(Search::trackFromRecord(*r));
            if (!portable.empty()) row["portable"] = portable;
            array.push_back(std::move(row));
        }
        out << jsonqt::toJsonQString(array) << '\n';
        return 0;
    }

    for (const Search::SearchRecord *r : records) {
        if (plain) {
            out << searchHumanLine(*r) << '\n' << "  " << r->path << '\n';
        } else {
            const QString rating = r->rating0To100 >= 0 ? QString::number(r->rating0To100) : QString();
            out << tsvField(r->path) << '\t' << tsvField(r->title) << '\t' << tsvField(r->artistName) << '\t'
                << tsvField(r->albumTitle) << '\t' << tsvField(r->date) << '\t'
                << r->durationMs << '\t' << rating << '\n';
        }
    }
    return 0;
}

int runSemanticSearch(QStringList arguments, bool json)
{
    bool jsonOut = json;
    bool useCache = true;
    int limit = defaultSemanticSearchLimit;
    QByteArray queryVectorJson;
    QStringList queryWords;

    for (int i = 0; i < arguments.size(); ++i) {
        const QString word = arguments.at(i);
        if (word == QLatin1String("--json")) {
            jsonOut = true;
        } else if (word == QLatin1String("--no-cache")) {
            useCache = false;
        } else if (word == QLatin1String("--limit")) {
            bool ok = false;
            if (i + 1 >= arguments.size() || (limit = arguments.at(++i).toInt(&ok)) <= 0 || !ok) {
                return fail(QStringLiteral("semantic-search --limit needs a positive number"));
            }
        } else if (word == QLatin1String("--query-vector-json")) {
            if (i + 1 >= arguments.size()) {
                return fail(QStringLiteral("semantic-search --query-vector-json needs a JSON vector"));
            }
            queryVectorJson = arguments.at(++i).toUtf8();
        } else if (word.startsWith(QLatin1String("--"))) {
            return fail(QStringLiteral("unknown semantic-search option \"%1\"").arg(word));
        } else {
            queryWords.push_back(word);
        }
    }

    if (queryWords.isEmpty()) {
        return fail(QStringLiteral("semantic-search needs a text query"));
    }
    const QString queryText = queryWords.join(QLatin1Char(' ')).trimmed();
    if (queryText.isEmpty()) {
        return fail(QStringLiteral("semantic-search needs a non-empty text query"));
    }

    const auto stores = StoreGeneration::process();
    const auto selected = stores.selectedCore();
    const QString featurePath = QString::fromStdString(stores.features(false));
    if (!pathExists(featurePath)) {
        return fail(QStringLiteral("features.sqlite not found at %1").arg(featurePath));
    }
    FeatureStore rawFeatures(featurePath.toStdString());
    if (!rawFeatures.isOpen()) {
        return fail(QStringLiteral("features.sqlite unsupported or unreadable at %1").arg(featurePath));
    }
    const auto library = stores.library(false);
    const QString libraryPath = QString::fromStdString(library.path());
    if (!pathExists(libraryPath)) {
        return fail(QStringLiteral("library database not found at %1").arg(libraryPath));
    }
    Database db("muzaiten-semantic-search-" + muzaiten::native::randomUuidV4());
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) return fail(QString::fromStdString(db.lastError()));
    std::optional<CoreStore> core;
    SelectedRadioLibrary::SnapshotHandle snapHandle;
    SelectedRadioLibrary::Files files;
    std::unique_ptr<FeatureStore> selectedFeatures;
    if (selected) {
        auto snapshot = CoreStore::open(*selected);
        if (!snapshot) return fail(QString::fromStdString(snapshot.error().detail));
        core.emplace(std::move(*snapshot));
        auto handle = SelectedRadioLibrary::openSnapshot(*core, db, *selected, /*allowCompile=*/true);
        if (!handle) return fail(QString::fromStdString(handle.error().detail));
        snapHandle = std::move(*handle);
        if (snapHandle.snapshot && !snapHandle.hasBridged) {
            selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, *snapHandle.snapshot);
        } else {
            auto available = SelectedRadioLibrary::read(*core, db, &*selected);
            if (!available) return fail(QString::fromStdString(available.error().detail));
            files = std::move(*available);
            selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, files);
        }
        if (!selectedFeatures->activeSemanticGeneration().valid() || !selectedFeatures->hasUsableEmbedding())
            return fail(QStringLiteral("No qualified audio embeddings are available for the selected library"));
    }
    auto &features = selectedFeatures ? *selectedFeatures : rawFeatures;

    // The cache key is the active generation's model identity: a hit is by
    // construction provenance-correct, so it skips both the provider process
    // and the metadata comparison below.
    QueryVectorCache::Identity cacheIdentity;
    if (features.schemaVersion() >= 5) {
        const auto generation = features.activeSemanticGeneration();
        if (generation.valid()) {
            cacheIdentity = {generation.capability, generation.model, generation.checkpointSha256,
                             generation.featureRevision, generation.vectorDimension};
        }
    }

    std::string vectorError;
    Json queryMetadata = Json::object();
    std::vector<float> queryVector;
    bool fromCache = false;
    const std::string queryTextStd = queryText.toStdString();
    if (!queryVectorJson.isEmpty()) {
        queryVector = QueryEmbedding::parseVectorJson(
            std::string_view(queryVectorJson.constData(), static_cast<std::size_t>(queryVectorJson.size())), &vectorError);
    } else if (useCache && cacheIdentity.valid()) {
        QueryVectorCache cache(QueryVectorCache::defaultPath());
        queryVector = cache.lookup(cacheIdentity, queryTextStd);
        fromCache = !queryVector.empty();
    }
    if (queryVector.empty() && queryVectorJson.isEmpty()) {
        QueryEmbedding::Result embedded = QueryEmbedding::viaFeatures(queryTextStd, stores.settings(false),
            featurePath.toStdString(), semanticQueryTimeoutMs);
        queryVector = std::move(embedded.vector);
        queryMetadata = std::move(embedded.metadata);
        vectorError = std::move(embedded.error);
    }
    if (queryVector.empty()) {
        return fail(vectorError.empty() ? QStringLiteral("semantic-search could not build a query embedding")
                                        : QString::fromStdString(vectorError));
    }
    if (queryVectorJson.isEmpty() && !fromCache && features.schemaVersion() >= 5) {
        const auto generation = features.activeSemanticGeneration();
        const bool matches = generation.valid()
            && jsonqt::qstr(queryMetadata, "capability").toStdString() == generation.capability
            && jsonqt::qstr(queryMetadata, "model").toStdString() == generation.model
            && jsonqt::qstr(queryMetadata, "checkpoint_sha256").toStdString() == generation.checkpointSha256
            && jsonqt::qstr(queryMetadata, "feature_revision").toStdString() == generation.featureRevision
            && jsonqt::intField(queryMetadata, "dim") == generation.vectorDimension;
        if (!matches) {
            return fail(QStringLiteral(
                "semantic query generation does not match the active features.sqlite generation; refresh semantic features"));
        }
        if (useCache && cacheIdentity.valid()) {
            QueryVectorCache cache(QueryVectorCache::defaultPath());
            cache.store(cacheIdentity, queryTextStd, queryVector);
        }
    }

    QString rankError;
    const QVector<SemanticSearchResult> results = rankSemanticMatches(queryVector, features, db, limit, &rankError,
        core ? &*core : nullptr, files, core ? &snapHandle : nullptr);
    if (results.isEmpty() && !rankError.isEmpty()) {
        return fail(rankError);
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (jsonOut) {
        Json array = Json::array();
        for (const SemanticSearchResult &result : results) {
            array.push_back(semanticResultJson(result));
        }
        out << jsonqt::toJsonQString(array) << '\n';
        return 0;
    }

    for (const SemanticSearchResult &result : results) {
        const Track &track = result.member.track;
        out << QString::number(result.score, 'f', 6) << '\t'
            << tsvField(track.path) << '\t'
            << tsvField(track.title) << '\t'
            << tsvField(track.artistName) << '\t'
            << tsvField(track.albumTitle) << '\n';
    }
    return 0;
}

int runGenreReport(QStringList arguments, bool json)
{
    bool plain = false;
    for (const QString &word : arguments) {
        if (word == QLatin1String("--plain")) {
            plain = true;
        } else if (word.startsWith(QLatin1String("--"))) {
            return fail(QStringLiteral("unknown genre-report option \"%1\"").arg(word));
        } else {
            return fail(QStringLiteral("genre-report does not take positional arguments"));
        }
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    const auto library = generation.library();
    const QString libraryPath = QString::fromStdString(library.path());
    if (!pathExists(libraryPath)) {
        return fail(QStringLiteral("library database not found at %1").arg(libraryPath));
    }

    Database db("muzaiten-genre-report-" + muzaiten::native::randomUuidV4());
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) {
        return fail(QString::fromStdString(db.lastError()));
    }

    int taggedTrackTotal = 0;
    std::vector<GenreCuration::ReportRow> rows;
    if (selected) {
        const auto core = CoreStore::open(*selected);
        if (!core) return fail(QString::fromStdString(core.error().detail));
        const auto settings = core->genreSettings();
        if (!settings) return fail(QString::fromStdString(settings.error().detail));
        auto report = GenreCuration::buildReportRows(*core, db, *settings, &taggedTrackTotal);
        if (!report) return fail(QString::fromStdString(report.error().detail));
        rows = std::move(*report);
    } else {
        rows = GenreCuration::buildReportRows(db, &taggedTrackTotal);
    }
    if (json) {
        muzaiten::core::ConsoleWriter out(stdout);
        out << jsonqt::toJsonQString(genreRowsToJson(rows)) << '\n';
    } else if (plain) {
        printGenreReportTsv(rows, taggedTrackTotal);
    } else {
        printGenreReportTable(rows, taggedTrackTotal);
    }
    return 0;
}

int runFeaturesStatus(QStringList arguments, bool json)
{
    if (!arguments.isEmpty()) {
        return fail(QStringLiteral("features-status does not take arguments"));
    }

    muzaiten::core::ConsoleWriter out(stdout);
    const QString path = featuresDbPath();
    if (!pathExists(path)) {
        const QString message = QStringLiteral("features.sqlite not found");
        if (json) {
            out << jsonqt::toJsonQString(featureStatusJson(path, false, false, {}, -1, message)) << '\n';
        } else {
            out << message << " at " << path << '\n';
        }
        return 0;
    }

    FeatureStore store(path.toStdString());
    if (!store.isOpen()) {
        const QString message = QStringLiteral("features.sqlite unsupported or unreadable");
        if (json) {
            out << jsonqt::toJsonQString(featureStatusJson(path, true, false, {}, -1, message)) << '\n';
        }
        return fail(QStringLiteral("%1 at %2").arg(message, path));
    }

    const FeatureStore::Status status = store.status();
    if (json) {
        out << jsonqt::toJsonQString(featureStatusJson(path, true, true, status, store.schemaVersion())) << '\n';
        return 0;
    }

    out << "features.sqlite: " << path << '\n';
    out << "schema: " << store.schemaVersion() << '\n';
    out << "files: " << status.files << " (" << status.ok << " ok, "
        << status.failed << " failed)\n";
    out << "groups: " << status.groups << '\n';
    out << "featured: " << status.featured;
    if (status.featuredStale > 0) {
        out << " (" << status.featuredStale << " stale, awaiting re-analysis)";
    }
    out << '\n';
    out << "dsp version: " << (status.dspVersion.empty() ? std::string("unknown") : status.dspVersion);
    if (!status.expectedDspVersion.empty() && status.dspVersion != status.expectedDspVersion) {
        out << " (this build expects " << status.expectedDspVersion << ')';
    }
    out << '\n';
    out << "embedded groups: " << status.embeddedGroups;
    if (!status.embeddingModel.empty() || !status.embeddingVersion.empty()) {
        out << " (" << (status.embeddingModel.empty() ? std::string("unknown-model") : status.embeddingModel)
            << ' ' << (status.embeddingVersion.empty() ? std::string("unknown-version") : status.embeddingVersion)
            << ')';
    }
    out << '\n';
    out << "neighbor rows: " << status.neighborRows << '\n';
    return 0;
}

int runDuplicateGroups(QStringList arguments, bool json)
{
    int minSize = 2;
    while (!arguments.isEmpty()) {
        const QString word = arguments.takeFirst();
        if (word == QLatin1String("--min-size")) {
            if (arguments.isEmpty()) {
                return fail(QStringLiteral("duplicate-groups --min-size needs a value"));
            }
            bool ok = false;
            minSize = arguments.takeFirst().toInt(&ok);
            if (!ok || minSize < 1) {
                return fail(QStringLiteral("duplicate-groups --min-size needs a positive integer"));
            }
        } else {
            return fail(QStringLiteral("unknown duplicate-groups option \"%1\"").arg(word));
        }
    }

    const QString featurePath = featuresDbPath();
    if (!pathExists(featurePath)) {
        return fail(QStringLiteral("features.sqlite not found at %1").arg(featurePath));
    }
    FeatureStore features(featurePath.toStdString());
    if (!features.isOpen()) {
        return fail(QStringLiteral("features.sqlite unsupported or unreadable at %1").arg(featurePath));
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    const auto library = generation.library();
    const QString libraryPath = QString::fromStdString(library.path());
    if (!pathExists(libraryPath)) {
        return fail(QStringLiteral("library database not found at %1").arg(libraryPath));
    }
    Database db("muzaiten-duplicate-groups-" + muzaiten::native::randomUuidV4());
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) {
        return fail(QString::fromStdString(db.lastError()));
    }

    muzaiten::core::ConsoleWriter out(stdout);
    std::optional<CoreStore> core;
    SelectedRadioLibrary::Files files;
    std::unordered_map<std::int64_t, std::string> pins;
    if (selected) {
        auto snapshot = CoreStore::open(*selected);
        if (!snapshot) return fail(QString::fromStdString(snapshot.error().detail));
        core = std::move(*snapshot);
        auto read = SelectedRadioLibrary::read(*core, db, &*selected);
        if (!read) return fail(QString::fromStdString(read.error().detail));
        files = std::move(*read);
    } else {
        pins = db.contentGroupPins();
    }
    const auto qualified = core ? SelectedRadioLibrary::analysis(features, files) : nullptr;
    const auto &analysis = qualified ? *qualified : features;
    Json groupsJson = Json::array();
    int printed = 0;
    for (std::int64_t groupId : analysis.contentGroupIds(minSize)) {
        std::string pinnedPath;
        if (const auto pit = pins.find(groupId); pit != pins.end()) {
            pinnedPath = pit->second;
        }
        if (core) {
            for (const auto &path : analysis.pathsInGroup(groupId)) {
                const auto file = files.find(path);
                if (file != files.cend() && (pinnedPath.empty() || path < pinnedPath)
                    && file->second.contentPin)
                    pinnedPath = path;
            }
        }
        const auto members = duplicateMembers(db, analysis, groupId, pinnedPath, core ? &files : nullptr);
        if (members.size() < minSize) {
            continue;
        }
        std::vector<QualityRank::Copy> copies;
        copies.reserve(static_cast<std::size_t>(members.size()));
        for (const DuplicateMember &member : members) {
            copies.push_back(qualityCopyForTrack(member.track, member.mediaTags));
        }
        const std::string bestPath = QualityRank::bestPath(copies, pinnedPath);
        if (json) {
            Json memberArray = Json::array();
            for (const DuplicateMember &member : members) {
                memberArray.push_back(duplicateMemberJson(member));
            }
            groupsJson.push_back(Json{
                {"content_group_id", static_cast<int64_t>(groupId)},
                {"pin", pinnedPath},
                {"best_path", bestPath},
                {"members", std::move(memberArray)},
            });
        } else {
            out << "group " << groupId << " (" << members.size() << " copies";
            if (!bestPath.empty()) {
                out << ", best " << bestPath;
            }
            if (!pinnedPath.empty()) {
                out << ", pinned " << pinnedPath;
            }
            out << ")\n";
            for (const DuplicateMember &member : members) {
                out << "  " << (member.pinned ? '*' : ' ') << ' '
                    << qualitySummary(member) << '\t' << member.track.path << '\n';
            }
        }
        ++printed;
    }

    if (json) {
        out << jsonqt::toJsonQString(groupsJson) << '\n';
    } else if (printed == 0) {
        out << "duplicate-groups: no groups with at least " << minSize << " library members\n";
    }
    return 0;
}

QString editCoreContentPin(const StoreGeneration &generation, const FeatureStore &features,
    qint64 groupId, const QString &path)
{
    Database config("muzaiten-core-pin-" + muzaiten::native::randomUuidV4());
    if (!config.openReadOnly(generation.library(false).path())) return QString::fromStdString(config.lastError());
    const std::string pathStd = path.toStdString();
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    QString error;
    DomainCoordinator owner(*generation.selectedHistory(), DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        const auto finish = [&](QString message) {
            error = std::move(message);
            owner.close([&] { loop.quit(); });
        };
        if (!opened) return finish(QString::fromStdString(opened.error().detail));
        const auto core = CoreStore::open(*generation.selectedCore());
        if (!core) return finish(QString::fromStdString(core.error().detail));
        const auto files = SelectedRadioLibrary::read(*core, config);
        if (!files) return finish(QString::fromStdString(files.error().detail));
        const auto installation = core->installation();
        if (!installation) return finish(QString::fromStdString(installation.error().detail));
        EditRadioAnnotations edit{RadioAnnotation::ContentPin, nowEpochMs(), {}};
        bool matched = pathStd.empty();
        const auto analysis = SelectedRadioLibrary::analysis(features, *files);
        for (const auto &member : analysis->pathsInGroup(groupId)) {
            const auto file = files->find(member);
            if (file == files->cend() || !file->second.track.localFile) continue;
            const bool chosen = member == pathStd;
            matched |= chosen;
            edit.values.emplace_back(file->second.track.localFile->id, chosen);
        }
        if (!matched) return finish(QStringLiteral("The path is not a Core file in the content group"));
        if (edit.values.empty()) return finish({});
        const auto commandId = muzaiten::native::randomUuidV4();
        const auto sent = owner.submit({}, CoreCommand{commandId, std::move(edit), installation->frontier},
            [finish](CoreResult<CoreCommandOutcome> saved) {
                finish(saved ? QString() : QString::fromStdString(saved.error().detail));
            });
        if (!sent) finish(QString::fromStdString(sent.error().detail));
    });
    loop.run();
    return error;
}

Json checkpointLineage(const CheckpointLineage &lineage)
{
    return Json{
        {"installation", lineage.installation},
        {"core_origin", lineage.coreOrigin},
        {"history_origin", lineage.historyOrigin},
    };
}

Json checkpointSegment(const muzaiten::musicdata::BundleRecoveryPoint &segment)
{
    const QByteArray digest(reinterpret_cast<const char *>(segment.digest.data()), segment.digest.size());
    return Json{
        {"generation", segment.generation},
        {"sha256", digest.toHex().toStdString()},
    };
}

Json checkpointSegments(const std::vector<muzaiten::musicdata::BundleRecoveryPoint> &segments)
{
    Json output = Json::array();
    for (const auto &segment : segments) output.push_back(checkpointSegment(segment));
    return output;
}

Json checkpointSuffix(const std::optional<std::vector<muzaiten::musicdata::BundleRecoveryPoint>> &suffix)
{
    return suffix ? checkpointSegments(*suffix) : Json(nullptr);
}

Json checkpointSummary(const CheckpointManifest &manifest)
{
    Json output = checkpointLineage(manifest.lineage);
    output["local_listener"] = manifest.localListener.empty() ? Json(nullptr) : Json(manifest.localListener);
    output["core_frontier"] = std::to_string(manifest.cut.coreFrontier);
    output["history_frontier"] = std::to_string(manifest.cut.historyFrontier);
    output["pair_frontier"] = std::to_string(manifest.cut.applied);
    output["captured_at_ms"] = static_cast<int64_t>(manifest.capturedAtMs);
    output["completed_at_ms"] = static_cast<int64_t>(manifest.completedAtMs);
    output["segments"] = checkpointSegments(manifest.segments);
    return output;
}

Json recoveryPointSummary(const CheckpointRecoveryPoint &point)
{
    Json output = checkpointSummary(point.manifest);
    constexpr const char *kinds[]{"current", "retained", "prefix"};
    output["kind"] = kinds[static_cast<int>(point.kind)];
    output["tip"] = checkpointSegment(point.manifest.segments.back());
    output["unrecovered_suffix"] = point.suffixThrough
        ? checkpointSegments(point.unrecoveredSuffix) : Json(nullptr);
    output["suffix_through"] = point.suffixThrough
        ? checkpointSegment(*point.suffixThrough) : Json(nullptr);
    if (point.kind == CheckpointPointKind::Prefix)
        output["completed_at_ms"] = nullptr;
    return output;
}

Json recoveryScanSummary(const CheckpointRecoveryScan &scan)
{
    Json lineages = Json::array();
    for (const auto &lineage : scan.lineages) {
        constexpr const char *states[]{"verified", "missing", "damaged"};
        Json output = checkpointLineage(lineage.lineage);
        output["current"] = states[static_cast<int>(lineage.current)];
        if (!lineage.currentIssue.empty())
            output["issue"] = lineage.currentIssue;
        output["unverified_current_suffix"] = checkpointSuffix(lineage.unverifiedCurrentSuffix);
        Json points = Json::array();
        for (const auto &point : lineage.points) points.push_back(recoveryPointSummary(point));
        output["points"] = std::move(points);
        lineages.push_back(std::move(output));
    }
    return Json{
        {"lineages", std::move(lineages)},
        {"metrics", Json{
            {"serialized_bytes", static_cast<int64_t>(scan.serializedBytes)},
            {"decoded_bytes", static_cast<int64_t>(scan.decodedBytes)},
            {"segments_verified", static_cast<int64_t>(scan.segmentsVerified)},
        }},
    };
}

int checkpointError(const CoreError &error)
{
    if (error.code == CoreErrorCode::ResourceRefused) {
        fail(QStringLiteral("RESOURCE-REFUSED: %1").arg(QString::fromStdString(error.detail)));
        return 3;
    }
    return fail(QString::fromStdString(error.detail));
}

int recoveryInspectionError(const CoreError &error)
{
    if (error.code != CoreErrorCode::Cancelled && error.code != CoreErrorCode::Busy)
        return checkpointError(error);
    fail(QString::fromStdString(error.detail));
    return error.code == CoreErrorCode::Cancelled ? 130 : 4;
}

volatile std::sig_atomic_t recoveryInterrupted = 0;

void interruptRecovery(int)
{
    recoveryInterrupted = 1;
}

bool installRecoveryCancellation()
{
    struct sigaction action{};
    action.sa_handler = interruptRecovery;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGINT, &action, nullptr) == 0 && sigaction(SIGTERM, &action, nullptr) == 0;
}

std::optional<muzaiten::musicdata::BundleRecoveryPoint> checkpointChoice(const QStringList &args)
{
    const auto encoded = args[6].toLatin1();
    const auto digest = QByteArray::fromHex(encoded);
    muzaiten::musicdata::BundleRecoveryPoint wanted{args[5].toStdString(), {}};
    if (digest.size() != static_cast<qsizetype>(wanted.digest.size()) || digest.toHex() != encoded)
        return std::nullopt;
    std::ranges::copy(digest, wanted.digest.begin());
    return wanted;
}

int runRecoveryInspection(const QStringList &args, const std::filesystem::path &directory)
{
    if (!installRecoveryCancellation())
        return fail(QStringLiteral("Cannot install checkpoint cancellation handler"));
    const auto stopped = [] { return recoveryInterrupted != 0; };
    Json output = Json::object();
    if (args[0] == QLatin1String("discover")) {
        const auto scan = discoverCheckpoints(directory, {}, stopped);
        if (!scan) return recoveryInspectionError(scan.error());
        output = recoveryScanSummary(*scan);
    } else {
        const CheckpointLineage lineage{args[2].toStdString(), args[3].toStdString(), args[4].toStdString()};
        const auto wanted = checkpointChoice(args);
        if (!wanted) return fail(QStringLiteral("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits"));
        const auto point = inspectCheckpoint(directory, lineage, *wanted, {}, stopped);
        if (!point) return recoveryInspectionError(point.error());
        output = recoveryPointSummary(*point);
    }
    if (stopped()) return recoveryInspectionError({CoreErrorCode::Cancelled, "Checkpoint inspection cancelled"});
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runCheckpointRestore(QStringList args, const std::filesystem::path &source)
{
    if (args.size() < 10) return fail(QStringLiteral("Use checkpoint restore with an exact choice and --own-library"));
    auto options = args.mid(9);
    if (options.removeAll(QStringLiteral("--own-library")) != 1)
        return fail(QStringLiteral("Confirm the source is your own library with --own-library"));
    const auto prefix = options.removeAll(QStringLiteral("--accept-prefix"));
    std::string listener;
    if (options.size() == 2 && options[0] == QLatin1String("--listener")) {
        listener = options[1].toStdString();
        if (!listener.starts_with("listener_")) return fail(QStringLiteral("Invalid restore listener"));
        options.clear();
    }
    if (!options.empty() || prefix > 1) return fail(QStringLiteral("Invalid checkpoint restore options"));
    const auto point = checkpointChoice(args);
    if (!point) return fail(QStringLiteral("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits"));
    if (!installRecoveryCancellation()) return fail(QStringLiteral("Cannot install checkpoint cancellation handler"));
    const RestoreCheckpoint command{source, args[7].toStdString(),
        {args[2].toStdString(), args[3].toStdString(), args[4].toStdString()}, *point,
        args[8].toStdString(), std::move(listener), prefix == 1};
    const auto result = restoreCheckpoint(command, {}, [] { return recoveryInterrupted != 0; });
    if (!result) return recoveryInspectionError(result.error());
    const Json output{
        {"operation", result->operation},
        {"local_listener", result->listener},
        {"source", checkpointLineage(result->source)},
        {"tip", checkpointSegment(result->point)},
        {"installed", checkpointLineage(result->installed)},
        {"replayed", result->replayed},
    };
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

QString personalStateName(PersonalState state)
{
    switch (state) {
    case PersonalState::Unobserved: return QStringLiteral("unobserved");
    case PersonalState::Set: return QStringLiteral("set");
    case PersonalState::Cleared: return QStringLiteral("cleared");
    case PersonalState::Erased: return QStringLiteral("erased");
    case PersonalState::Withheld: return QStringLiteral("withheld");
    }
    return QStringLiteral("unobserved");
}

QString ratingReasonName(RatingReason reason)
{
    switch (reason) {
    case RatingReason::None: return QStringLiteral("none");
    case RatingReason::Causal: return QStringLiteral("causal");
    case RatingReason::OriginPreference: return QStringLiteral("origin_preference");
    case RatingReason::Time: return QStringLiteral("time");
    case RatingReason::AllCleared: return QStringLiteral("all_cleared");
    case RatingReason::NumberOverClear: return QStringLiteral("number_over_clear");
    case RatingReason::Highest: return QStringLiteral("highest");
    case RatingReason::Id: return QStringLiteral("id");
    }
    return QStringLiteral("none");
}

Json preferenceValueJson(const std::optional<Preference> &value)
{
    if (!value) return nullptr;
    return *value == Preference::Like ? Json("like") : Json("dislike");
}

QString reconciliationJsonName(ListenerReconciliation value)
{
    switch (value) {
    case ListenerReconciliation::None: return QStringLiteral("none");
    case ListenerReconciliation::Link: return QStringLiteral("link");
    case ListenerReconciliation::KeepSeparate: return QStringLiteral("keep-separate");
    }
    return QStringLiteral("none");
}

Json restoreListenersJson(const std::vector<RestoreListenerSummary> &items)
{
    Json out = Json::array();
    for (const auto &item : items) {
        out.push_back(Json{
            {"listener", item.listener},
            {"role", item.role},
            {"ratings", static_cast<int64_t>(item.ratings)},
            {"preferences", static_cast<int64_t>(item.preferences)},
            {"listens", static_cast<int64_t>(item.listens)},
        });
    }
    return out;
}

bool parseUsedCheckpointDestination(const QString &argument, std::filesystem::path &destination,
    std::optional<AppPaths::Profile> &targetProfile, QString &error)
{
    if (argument != QLatin1String("--ordinary")) {
        destination = argument.toStdString();
        targetProfile.reset();
        return true;
    }
    const auto resolved = AppPaths::resolveProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    if (!resolved.root.empty() || resolved.data != ordinary.data || resolved.state != ordinary.state
        || resolved.cache != ordinary.cache || resolved.config != ordinary.config) {
        error = QStringLiteral("Cannot use --ordinary with isolated or overridden storage paths");
        return false;
    }
    destination.clear();
    targetProfile = resolved;
    return true;
}

int runCheckpointPreview(const QStringList &args, const std::filesystem::path &source)
{
    if (args.size() < 8)
        return fail(QStringLiteral("Use checkpoint preview with an exact choice and existing private root or --ordinary"));
    const auto point = checkpointChoice(args);
    if (!point) return fail(QStringLiteral("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits"));

    std::filesystem::path destination;
    std::optional<AppPaths::Profile> targetProfile;
    QString destinationError;
    if (!parseUsedCheckpointDestination(args[7], destination, targetProfile, destinationError))
        return fail(destinationError);

    QStringList options = args.mid(8);
    bool acceptPrefix = false;
    std::string priorGeneration, listener;
    while (!options.isEmpty()) {
        const auto opt = options.takeFirst();
        if (opt == QLatin1String("--accept-prefix")) {
            if (acceptPrefix) return fail(QStringLiteral("Duplicate --accept-prefix option"));
            acceptPrefix = true;
        } else if (opt == QLatin1String("--prior-generation")) {
            if (options.isEmpty() || !priorGeneration.empty())
                return fail(QStringLiteral("Invalid --prior-generation option"));
            priorGeneration = options.takeFirst().toStdString();
        } else if (opt == QLatin1String("--listener")) {
            if (options.isEmpty() || !listener.empty())
                return fail(QStringLiteral("Invalid --listener option"));
            listener = options.takeFirst().toStdString();
            if (!listener.starts_with("listener_")) return fail(QStringLiteral("Invalid preview listener"));
        } else {
            return fail(QStringLiteral("Invalid checkpoint preview option"));
        }
    }

    if (!installRecoveryCancellation()) return fail(QStringLiteral("Cannot install checkpoint cancellation handler"));
    const PreviewCheckpointRestore command{source, std::move(destination),
        {args[2].toStdString(), args[3].toStdString(), args[4].toStdString()}, *point,
        std::move(priorGeneration), std::move(listener), acceptPrefix, std::move(targetProfile)};
    const auto result = previewCheckpointRestore(command, {}, [] { return recoveryInterrupted != 0; });
    if (!result) return recoveryInspectionError(result.error());

    constexpr const char *kinds[]{"current", "retained", "prefix"};
    Json ratings = Json::array();
    for (const auto &row : result->ratings) {
        ratings.push_back(Json{
            {"subject", row.subject},
            {"local_state", jsonqt::jstr(personalStateName(row.localState))},
            {"local_score", row.localScore ? Json(static_cast<int>(*row.localScore)) : Json(nullptr)},
            {"source_state", jsonqt::jstr(personalStateName(row.sourceState))},
            {"source_score", row.sourceScore ? Json(static_cast<int>(*row.sourceScore)) : Json(nullptr)},
            {"linked_active_state", jsonqt::jstr(personalStateName(row.linkedActiveState))},
            {"linked_active_score", row.linkedActiveScore ? Json(static_cast<int>(*row.linkedActiveScore)) : Json(nullptr)},
            {"linked_reason", jsonqt::jstr(ratingReasonName(row.linkedReason))},
            {"linked_conflict", row.linkedConflict},
            {"linked_competing_heads", static_cast<int64_t>(row.linkedCompetingHeads)},
            {"equal_score", row.equalScore},
            {"outcome", row.outcome},
        });
    }
    Json preferences = Json::array();
    for (const auto &row : result->preferences) {
        preferences.push_back(Json{
            {"subject", row.subject},
            {"local_state", jsonqt::jstr(personalStateName(row.localState))},
            {"local_value", preferenceValueJson(row.localValue)},
            {"source_state", jsonqt::jstr(personalStateName(row.sourceState))},
            {"source_value", preferenceValueJson(row.sourceValue)},
            {"linked_state", jsonqt::jstr(personalStateName(row.linkedState))},
            {"linked_value", preferenceValueJson(row.linkedValue)},
            {"linked_conflict", row.linkedConflict},
            {"linked_competing_heads", static_cast<int64_t>(row.linkedCompetingHeads)},
            {"outcome", row.outcome},
        });
    }
    Json foreign = Json::array();
    for (const auto &row : result->foreignAnnotations) {
        foreign.push_back(Json{
            {"listener", row.listener},
            {"subject", row.subject},
            {"kind", row.kind},
            {"state", jsonqt::jstr(personalStateName(row.state))},
            {"score", row.score ? Json(static_cast<int>(*row.score)) : Json(nullptr)},
            {"preference", preferenceValueJson(row.preference)},
            {"origin", row.origin},
        });
    }

    static constexpr const char *genreChoices[] = {"uncaptured", "keep_prior", "use_checkpoint", "replace_prior"};
    Json output{
        {"genre_curation", genreChoices[static_cast<int>(result->genreCuration)]},
        {"prior_generation", result->priorGeneration},
        {"local_listener", result->localListener},
        {"source_listener", result->sourceListener ? Json(*result->sourceListener) : Json(nullptr)},
        {"source_listener_known", result->sourceListenerKnown},
        {"selected_source_listener", result->selectedSourceListener ? Json(*result->selectedSourceListener) : Json(nullptr)},
        {"already_linked", result->alreadyLinked},
        {"requires_reconciliation_choice", result->requiresReconciliationChoice},
        {"link_eligible", result->linkEligible},
        {"source", checkpointLineage(result->source)},
        {"tip", checkpointSegment(result->point)},
        {"kind", kinds[static_cast<int>(result->pointKind)]},
        {"unrecovered_suffix", checkpointSegments(result->unrecoveredSuffix)},
        {"local_listeners", restoreListenersJson(result->localListeners)},
        {"source_listeners", restoreListenersJson(result->sourceListeners)},
        {"ratings", std::move(ratings)},
        {"preferences", std::move(preferences)},
        {"foreign_annotations", std::move(foreign)},
        {"listens", Json{
            {"prior", static_cast<int64_t>(result->priorListens)},
            {"source", static_cast<int64_t>(result->sourceListens)},
            {"merged", static_cast<int64_t>(result->mergedListens)},
        }},
    };
    if (!result->legacyAdoption.empty())
        output["legacy_adoption"] = result->legacyAdoption;
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runCheckpointActivate(const QStringList &args, const std::filesystem::path &source)
{
    if (args.size() < 11)
        return fail(QStringLiteral("Use checkpoint activate with an exact choice, destination, prior generation, operation ID and --own-library"));
    const auto point = checkpointChoice(args);
    if (!point) return fail(QStringLiteral("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits"));

    QStringList options = args.mid(10);
    bool ownLibrary = false;
    bool acceptPrefix = false;
    bool sawLink = false;
    bool sawKeepSeparate = false;
    std::string listener, legacyAdoption;
    while (!options.isEmpty()) {
        const auto opt = options.takeFirst();
        if (opt == QLatin1String("--own-library")) {
            if (ownLibrary) return fail(QStringLiteral("Duplicate --own-library option"));
            ownLibrary = true;
        } else if (opt == QLatin1String("--accept-prefix")) {
            if (acceptPrefix) return fail(QStringLiteral("Duplicate --accept-prefix option"));
            acceptPrefix = true;
        } else if (opt == QLatin1String("--link-listeners")) {
            if (sawLink) return fail(QStringLiteral("Duplicate --link-listeners option"));
            sawLink = true;
        } else if (opt == QLatin1String("--keep-separate")) {
            if (sawKeepSeparate) return fail(QStringLiteral("Duplicate --keep-separate option"));
            sawKeepSeparate = true;
        } else if (opt == QLatin1String("--bridge-successor")) {
            if (options.isEmpty() || !legacyAdoption.empty())
                return fail(QStringLiteral("Invalid --bridge-successor option"));
            legacyAdoption = options.takeFirst().toStdString();
            if (!GenerationId::parse(legacyAdoption)) return fail(QStringLiteral("Invalid legacy adoption generation"));
        } else if (opt == QLatin1String("--listener")) {
            if (options.isEmpty() || !listener.empty())
                return fail(QStringLiteral("Invalid --listener option"));
            listener = options.takeFirst().toStdString();
            if (!listener.starts_with("listener_")) return fail(QStringLiteral("Invalid activation listener"));
        } else {
            return fail(QStringLiteral("Invalid checkpoint activate option"));
        }
    }
    if (!ownLibrary) return fail(QStringLiteral("Confirm the source is your own library with --own-library"));
    if (sawLink && sawKeepSeparate)
        return fail(QStringLiteral("Choose either --link-listeners or --keep-separate, not both"));

    const auto reconciliation = sawLink ? ListenerReconciliation::Link
        : sawKeepSeparate ? ListenerReconciliation::KeepSeparate : ListenerReconciliation::None;
    if (!installRecoveryCancellation()) return fail(QStringLiteral("Cannot install checkpoint cancellation handler"));
    std::filesystem::path destination;
    std::optional<AppPaths::Profile> targetProfile;
    QString destinationError;
    if (!parseUsedCheckpointDestination(args[7], destination, targetProfile, destinationError))
        return fail(destinationError);
    const ActivateCheckpointRestore command{source, std::move(destination),
        {args[2].toStdString(), args[3].toStdString(), args[4].toStdString()}, *point,
        args[8].toStdString(), args[9].toStdString(), std::move(listener), reconciliation, acceptPrefix,
        std::move(legacyAdoption), std::move(targetProfile)};
    const auto result = activateCheckpointRestore(command, {}, [] { return recoveryInterrupted != 0; });
    if (!result) return recoveryInspectionError(result.error());

    const Json output{
        {"operation", result->operation},
        {"prior_generation", result->priorGeneration},
        {"local_listener", result->localListener},
        {"reconciled_listener", result->reconciledListener ? Json(*result->reconciledListener) : Json(nullptr)},
        {"reconciliation", jsonqt::jstr(reconciliationJsonName(result->reconciliation))},
        {"source", checkpointLineage(result->source)},
        {"tip", checkpointSegment(result->point)},
        {"installed", checkpointLineage(result->installed)},
        {"replayed", result->replayed},
    };
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runCheckpoint(const QStringList &args)
{
    const auto verb = args.value(0);
    const auto directory = std::filesystem::path(args.value(1).toStdString());
    if (verb == QLatin1String("restore")) return runCheckpointRestore(args, directory);
    if (verb == QLatin1String("survivor")) return runCheckpointSurvivor(args, directory);
    if (verb == QLatin1String("preview")) return runCheckpointPreview(args, directory);
    if (verb == QLatin1String("activate")) return runCheckpointActivate(args, directory);
    if ((verb == QLatin1String("discover") && args.size() == 2)
        || (verb == QLatin1String("inspect") && args.size() == 7))
        return runRecoveryInspection(args, directory);
    Json output = Json::object();
    if (verb == QLatin1String("verify") && args.size() == 5) {
        const CheckpointLineage lineage{args[2].toStdString(), args[3].toStdString(), args[4].toStdString()};
        const auto manifest = verifyCheckpoint(directory, lineage);
        if (!manifest) return checkpointError(manifest.error());
        output = checkpointSummary(*manifest);
    } else if ((verb == QLatin1String("advance") || verb == QLatin1String("compact")) && args.size() == 2) {
        const auto path = StoreGeneration::process().selectedHistory();
        if (!path) return fail(QStringLiteral("Checkpoint publication requires a selected isolated generation"));
        const auto mode = verb == QLatin1String("compact") ? CheckpointMode::Compact : CheckpointMode::Advance;
        muzaiten::native::EventLoop loop;
        muzaiten::native::EventLoopScope loopScope(&loop);
        CoreResult<CheckpointOutcome> written = std::unexpected(CoreError{CoreErrorCode::Unopened, "Checkpoint producer is unopened"});
        DomainCoordinator owner(*path, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            const auto complete = [&](CoreResult<CheckpointOutcome> result) {
                written = std::move(result);
                owner.close([&] { loop.quit(); });
            };
            if (!opened) return complete(std::unexpected(opened.error()));
            const auto started = checkpoint(owner, {}, directory, mode, complete);
            if (!started) complete(std::unexpected(started.error()));
        });
        loop.run();
        if (!written) return checkpointError(written.error());
        output = checkpointSummary(written->manifest);
        const auto &metrics = written->metrics;
        output["published"] = written->published;
        output["metrics"] = Json{
            {"drain_ms", static_cast<int64_t>(metrics.drain.count())},
            {"pin_ms", static_cast<int64_t>(metrics.pin.count())},
            {"snapshot_ms", static_cast<int64_t>(metrics.snapshot.count())},
            {"materialize_ms", static_cast<int64_t>(metrics.materialize.count())},
            {"verify_ms", static_cast<int64_t>(metrics.verify.count())},
            {"wal_growth_bytes", static_cast<int64_t>(metrics.walGrowthBytes)},
            {"scratch_bytes", static_cast<int64_t>(metrics.scratchBytes)},
            {"decoded_bytes", static_cast<int64_t>(metrics.decodedBytes)},
            {"serialized_bytes", static_cast<int64_t>(metrics.serializedBytes)},
        };
    } else {
        return fail(QStringLiteral("Use checkpoint advance, compact, verify, discover, inspect, restore, preview, activate or survivor with the required arguments"));
    }
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runPinCopy(QStringList arguments, bool json)
{
    if (arguments.size() != 2) {
        return fail(QStringLiteral("pin-copy needs <group-id> <path>"));
    }
    bool ok = false;
    const qint64 groupId = arguments.at(0).toLongLong(&ok);
    if (!ok || groupId < 0) {
        return fail(QStringLiteral("pin-copy needs a non-negative group id"));
    }
    const QString path = arguments.at(1);
    const auto generation = StoreGeneration::process();
    const QString featurePath = QString::fromStdString(generation.features());
    if (!pathExists(featurePath)) {
        return fail(QStringLiteral("features.sqlite not found at %1").arg(featurePath));
    }
    FeatureStore features(featurePath.toStdString());
    if (!features.isOpen()) {
        return fail(QStringLiteral("features.sqlite unsupported or unreadable at %1").arg(featurePath));
    }
    if (generation.selectedCore()) {
        const auto error = editCoreContentPin(generation, features, groupId, path);
        if (!error.isEmpty()) return fail(error);
    } else {
        const auto groupPaths = features.pathsInGroup(groupId);
        const std::string pathStd = path.toStdString();
        if (std::find(groupPaths.begin(), groupPaths.end(), pathStd) == groupPaths.end())
            return fail(QStringLiteral("path is not a member of content group %1").arg(groupId));
        const auto library = generation.library();
        const QString libraryPath = QString::fromStdString(library.path());
        if (!pathExists(libraryPath)) {
            return fail(QStringLiteral("library database not found at %1").arg(libraryPath));
        }
        Database db("muzaiten-pin-copy-" + muzaiten::native::randomUuidV4());
        if (!db.open(library.path())) {
            return fail(QString::fromStdString(db.lastError()));
        }
        if (!db.setContentGroupPin(groupId, pathStd)) {
            return fail(QString::fromStdString(db.lastError()));
        }
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"content_group_id", static_cast<int64_t>(groupId)},
            {"pinned_path", jsonqt::jstr(path)},
        }) << '\n';
    } else {
        out << "pin-copy: group " << groupId << " -> " << path << '\n';
    }
    return 0;
}

int runUnpinCopy(QStringList arguments, bool json)
{
    if (arguments.size() != 1) {
        return fail(QStringLiteral("unpin-copy needs <group-id>"));
    }
    bool ok = false;
    const qint64 groupId = arguments.at(0).toLongLong(&ok);
    if (!ok || groupId < 0) {
        return fail(QStringLiteral("unpin-copy needs a non-negative group id"));
    }
    const auto generation = StoreGeneration::process();
    if (generation.selectedCore()) {
        FeatureStore features(generation.features(false));
        if (!features.isOpen()) return fail(QStringLiteral("Analysis features are unavailable"));
        const auto error = editCoreContentPin(generation, features, groupId, {});
        if (!error.isEmpty()) return fail(error);
    } else {
        const auto library = generation.library();
        const QString libraryPath = QString::fromStdString(library.path());
        if (!pathExists(libraryPath)) {
            return fail(QStringLiteral("library database not found at %1").arg(libraryPath));
        }
        Database db("muzaiten-unpin-copy-" + muzaiten::native::randomUuidV4());
        if (!db.open(library.path())) {
            return fail(QString::fromStdString(db.lastError()));
        }
        if (!db.removeContentGroupPin(groupId)) {
            return fail(QString::fromStdString(db.lastError()));
        }
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"content_group_id", static_cast<int64_t>(groupId)},
        }) << '\n';
    } else {
        out << "unpin-copy: removed pin for group " << groupId << '\n';
    }
    return 0;
}

template<class Read>
auto legacyGenreSettings(const StoreGeneration &generation, Read read)
{
    using Result = decltype(read(std::declval<Database &>()));
    const auto library = generation.library();
    const QString libraryPath = QString::fromStdString(library.path());
    if (!pathExists(libraryPath)) {
        return Result(std::unexpected(QStringLiteral("library database not found at %1").arg(libraryPath)));
    }
    if (!pathExists(QString::fromStdString(IpcSocket::lockPath(generation.profile().state)))) {
        LegacySource::inspectForStartup(LegacySource::Store::Library, libraryPath, QString::fromStdString(generation.profile().cache));
    }
    Database db("muzaiten-genre-settings-" + muzaiten::native::randomUuidV4());
    if (!db.open(library.path())) return Result(std::unexpected(QString::fromStdString(db.lastError())));
    return read(db);
}

std::expected<GenreSettings, QString> readGenreSettings(const StoreGeneration &generation)
{
    if (const auto selected = generation.selectedCore()) {
        const auto core = CoreStore::open(*selected);
        if (!core) return std::unexpected(QString::fromStdString(core.error().detail));
        auto settings = core->genreSettings();
        if (!settings) return std::unexpected(QString::fromStdString(settings.error().detail));
        return std::move(*settings);
    }
    return legacyGenreSettings(generation, [](Database &db) -> std::expected<GenreSettings, QString> {
        return GenreCuration::legacySettings(db);
    });
}

std::expected<QString, QString> editGenreSettings(const StoreGeneration &generation, GenreSettingsEdit edit,
    const QString &action, const QString &term, const QString &canonical = {})
{
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return legacyGenreSettings(generation, [&](Database &db) -> std::expected<QString, QString> {
            std::string error;
            auto saved = GenreCuration::editLegacySettings(db, edit, error);
            if (saved.empty()) return std::unexpected(QString::fromStdString(error));
            return QString::fromStdString(saved);
        });
    }

    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), false));
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, connectTimeoutMs)) {
        const Json args{
            {"store_generation", selected->corePath().generationId().text()},
            {"action", jsonqt::jstr(action)},
            {"term", jsonqt::jstr(term)},
            {"canonical", jsonqt::jstr(canonical)},
        };
        const Json request{{"command", "genre-settings-edit"}, {"args", args}};
        const std::string encodedReq = muzaiten::native::dumpJsonSafe(request) + '\n';
        if (!socket.writeAll(encodedReq, replyTimeoutMs))
            return std::unexpected(QStringLiteral("No genre settings reply from muzaiten"));
        const auto replyLine = socket.readLine(4 * 1024 * 1024, replyTimeoutMs);
        if (!replyLine.has_value())
            return std::unexpected(QStringLiteral("No genre settings reply from muzaiten"));
        const auto parsed = muzaiten::native::parseJson(*replyLine);
        const Json reply = (parsed && parsed->is_object()) ? *parsed : Json::object();
        if (!jsonqt::boolField(reply, "ok"))
            return std::unexpected(jsonqt::qstr(reply, "error", QStringLiteral("Invalid genre settings reply")));
        return jsonqt::qstr(reply, "term");
    }
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return std::unexpected(QString::fromStdString(socket.lastErrorString()));

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    CoreResult<std::string> result;
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        const auto finish = [&](CoreResult<std::string> saved) {
            result = std::move(saved);
            owner.close([&] { loop.quit(); });
        };
        if (!opened) return finish(std::unexpected(opened.error()));
        const auto sent = owner.submit({}, std::move(edit), finish);
        if (!sent) finish(std::unexpected(sent.error()));
    });
    loop.run();
    if (!result) return std::unexpected(QString::fromStdString(result.error().detail));
    return QString::fromStdString(*result);
}

int runRadioGenre(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return fail(QStringLiteral("radio-genre needs a verb: ignore, unignore, or list"));
    }
    const QString verb = arguments.takeFirst();
    if (verb != QLatin1String("ignore") && verb != QLatin1String("unignore") && verb != QLatin1String("list")) {
        return fail(QStringLiteral("radio-genre verb must be ignore, unignore, or list"));
    }
    if (verb == QLatin1String("list") && !arguments.isEmpty()) {
        return fail(QStringLiteral("radio-genre list does not take arguments"));
    }
    if (verb != QLatin1String("list") && arguments.size() != 1) {
        return fail(QStringLiteral("radio-genre %1 needs exactly one genre").arg(verb));
    }
    const auto generation = StoreGeneration::process();
    muzaiten::core::ConsoleWriter out(stdout);
    if (verb == QLatin1String("list")) {
        const auto settings = readGenreSettings(generation);
        if (!settings) return fail(settings.error());
        QStringList ignored;
        ignored.reserve(static_cast<qsizetype>(settings->ignored.size()));
        for (const auto &g : settings->ignored) ignored.push_back(QString::fromStdString(g));
        ignored.sort(Qt::CaseInsensitive);
        if (json) {
            out << jsonqt::toJsonQString(jsonqt::toJsonStringArray(ignored)) << '\n';
        } else {
            for (const QString &genre : ignored) {
                out << genre << '\n';
            }
        }
        return 0;
    }

    const std::string genreStd = GenreTags::folded(arguments.first().toStdString());
    if (genreStd.empty()) return fail(QStringLiteral("radio-genre %1 needs a non-empty genre").arg(verb));
    const QString genre = QString::fromStdString(genreStd);
    const bool ignored = verb == QLatin1String("ignore");
    const auto saved = editGenreSettings(generation, EditIgnoredRadioGenre{genreStd, ignored, true}, verb, genre);
    if (!saved) return fail(saved.error());
    const auto &canonical = *saved;
    if (json) {
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"action", ignored ? "ignore" : "unignore"},
            {"genre", jsonqt::jstr(canonical)},
        }) << '\n';
    } else {
        out << "radio-genre: " << (ignored ? QStringLiteral("ignored ") : QStringLiteral("unignored "))
            << canonical << '\n';
    }
    return 0;
}

int runGenreAlias(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return fail(QStringLiteral("genre-alias needs a verb: set, remove, or list"));
    }
    const QString verb = arguments.takeFirst();
    if (verb != QLatin1String("set") && verb != QLatin1String("remove") && verb != QLatin1String("list")) {
        return fail(QStringLiteral("genre-alias verb must be set, remove, or list"));
    }
    if (verb == QLatin1String("list") && !arguments.isEmpty()) {
        return fail(QStringLiteral("genre-alias list does not take arguments"));
    }
    if (verb == QLatin1String("remove") && arguments.size() != 1) {
        return fail(QStringLiteral("genre-alias remove needs exactly one alias"));
    }
    if (verb == QLatin1String("set") && arguments.size() != 2) {
        return fail(QStringLiteral("genre-alias set needs exactly alias and canonical arguments"));
    }
    const auto generation = StoreGeneration::process();
    muzaiten::core::ConsoleWriter out(stdout);
    if (verb == QLatin1String("list")) {
        const auto settings = readGenreSettings(generation);
        if (!settings) return fail(settings.error());
        const auto &aliases = settings->aliases;
        QStringList keys;
        keys.reserve(static_cast<qsizetype>(aliases.size()));
        for (const auto &[k, v] : aliases) keys.push_back(QString::fromStdString(k));
        keys.sort(Qt::CaseInsensitive);
        if (json) {
            Json array = Json::array();
            for (const QString &alias : keys) {
                const auto it = aliases.find(alias.toStdString());
                array.push_back(Json{
                    {"alias", jsonqt::jstr(alias)},
                    {"canonical", it != aliases.end() ? it->second : std::string{}},
                });
            }
            out << jsonqt::toJsonQString(array) << '\n';
        } else {
            for (const QString &alias : keys) {
                const auto it = aliases.find(alias.toStdString());
                out << alias << '\t' << (it != aliases.end() ? QString::fromStdString(it->second) : QString{}) << '\n';
            }
        }
        return 0;
    }

    const std::string aliasStd = GenreTags::folded(arguments.first().toStdString());
    if (aliasStd.empty()) {
        return fail(QStringLiteral("genre-alias %1 needs a non-empty alias").arg(verb));
    }
    const QString alias = QString::fromStdString(aliasStd);
    if (verb == QLatin1String("remove")) {
        const auto saved = editGenreSettings(generation, EditGenreAlias{aliasStd, std::nullopt}, verb, alias);
        if (!saved) return fail(saved.error());
        if (json) {
            out << jsonqt::toJsonQString(Json{
                {"ok", true},
                {"action", "remove"},
                {"alias", jsonqt::jstr(alias)},
            }) << '\n';
        } else {
            out << "genre-alias: removed " << alias << '\n';
        }
        return 0;
    }

    const GenreCuration::AliasValidation validation = GenreCuration::validateAlias(arguments.first().toStdString(), arguments.at(1).toStdString());
    if (!validation.ok()) {
        return fail(QString::fromStdString(validation.error));
    }
    const auto saved = editGenreSettings(
        generation, EditGenreAlias{validation.aliasFolded, validation.canonicalFolded},
        verb, QString::fromStdString(validation.aliasFolded), QString::fromStdString(validation.canonicalFolded));
    if (!saved) return fail(saved.error());
    if (json) {
        out << jsonqt::toJsonQString(Json{
            {"ok", true},
            {"action", "set"},
            {"alias", validation.aliasFolded},
            {"canonical", validation.canonicalFolded},
        }) << '\n';
    } else {
        out << "genre-alias: " << validation.aliasFolded << " -> " << validation.canonicalFolded << '\n';
    }
    return 0;
}

int openPeerPidFd(int socketFd)
{
    ucred peer{};
    socklen_t length = sizeof(peer);
    if (::getsockopt(socketFd, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 || peer.pid <= 0) {
        return -1;
    }
    int fd = -1;
#ifdef SO_PEERPIDFD
    socklen_t size = sizeof(fd);
    if (::getsockopt(socketFd, SOL_SOCKET, SO_PEERPIDFD, &fd, &size) == 0 && fd >= 0) {
        return fd;
    }
#endif
#ifdef SYS_pidfd_open
    fd = static_cast<int>(::syscall(SYS_pidfd_open, peer.pid, 0));
#endif
    return fd;
}

bool waitPidFdExit(int pidFd, const muzaiten::native::Deadline &deadline)
{
    if (pidFd < 0) return true;
    pollfd event{pidFd, POLLIN, 0};
    int ready = 0;
    do {
        const qint64 remaining = deadline.remainingTimeMs();
        if (remaining <= 0) return false;
        ready = ::poll(&event, 1, static_cast<int>(std::min<qint64>(remaining, std::numeric_limits<int>::max())));
    } while (ready < 0 && errno == EINTR);
    return ready > 0 && (event.revents & POLLIN) != 0;
}

} // namespace

namespace {

bool takeRevision(QStringList &arguments, Json &args)
{
    const auto index = arguments.indexOf(QStringLiteral("--revision"));
    if (index < 0) return true;
    arguments.removeAt(index);
    if (index >= arguments.size()) return false;
    bool ok = false;
    const auto revision = arguments.takeAt(index).toLongLong(&ok);
    if (!ok || revision < 0 || revision > 9007199254740991LL || arguments.contains(QStringLiteral("--revision")))
        return false;
    args["revision"] = static_cast<int64_t>(revision);
    return true;
}

bool takeTarget(QStringList &arguments, Json &args, const QStringList &allowed)
{
    for (qsizetype pos = 0; pos < arguments.size(); ++pos) {
        const auto option = arguments[pos];
        if (!option.startsWith(QStringLiteral("--")) || !allowed.contains(option.mid(2))) continue;
        const auto key = option.mid(2);
        for (const auto &other : allowed) if (args.contains(jsonqt::jstr(other))) return false;
        if (pos + 1 == arguments.size() || arguments[pos + 1].isEmpty()
            || arguments[pos + 1].startsWith(QStringLiteral("--"))) return false;
        arguments.removeAt(pos);
        args[jsonqt::jstr(key)] = jsonqt::jstr(arguments.takeAt(pos));
        --pos;
    }
    return true;
}

QString expandHomePath(const QString &path)
{
    if (path == QLatin1String("~")) {
        return homeDirPath();
    }
    if (path.startsWith(QLatin1String("~/"))) {
        return homeDirPath() + path.mid(1);
    }
    return path;
}

QString resolveLauncherConfigDir(int argc, char **argv, int guiCommand, const std::vector<bool> &skipArgs)
{
    QString cliConfigDir;
    QString cliStateRoot;
    bool cliDevState = false;

    for (int i = 1; i < argc; ++i) {
        if (i == guiCommand || (static_cast<size_t>(i) < skipArgs.size() && skipArgs[static_cast<size_t>(i)])) {
            continue;
        }
        const std::string_view word(argv[i]);
        if (word == "--") {
            break;
        }
        if (word == "--config-dir" && i + 1 < argc) {
            cliConfigDir = QString::fromLocal8Bit(argv[++i]).trimmed();
        } else if (word.starts_with("--config-dir=")) {
            cliConfigDir = QString::fromLocal8Bit(argv[i] + 13).trimmed();
        } else if (word == "--state-root" && i + 1 < argc) {
            cliStateRoot = QString::fromLocal8Bit(argv[++i]).trimmed();
        } else if (word.starts_with("--state-root=")) {
            cliStateRoot = QString::fromLocal8Bit(argv[i] + 13).trimmed();
        } else if (word == "--dev-state") {
            cliDevState = true;
        }
    }

    if (!cliConfigDir.isEmpty()) {
        return absoluteCleanPath(expandHomePath(cliConfigDir));
    }
    const QString envConfigDir = qEnvironmentVariable("MUZAITEN_CONFIG_DIR").trimmed();
    if (!envConfigDir.isEmpty()) {
        return absoluteCleanPath(expandHomePath(envConfigDir));
    }

    QString root;
    if (!cliStateRoot.isEmpty()) {
        root = absoluteCleanPath(expandHomePath(cliStateRoot));
    } else {
        const QString envRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT").trimmed();
        if (!envRoot.isEmpty()) {
            root = absoluteCleanPath(expandHomePath(envRoot));
        } else if (cliDevState || qEnvironmentVariableIsSet("MUZAITEN_DEV_STATE")) {
            root = absoluteCleanPath(QStringLiteral("dev-state"));
        }
    }
    if (!root.isEmpty()) {
        return QString::fromStdString((std::filesystem::path(root.toStdString()) / "config").string());
    }

    const QString xdgConfig = qEnvironmentVariable("XDG_CONFIG_HOME").trimmed();
    const QString base = !xdgConfig.isEmpty()
        ? absoluteCleanPath(expandHomePath(xdgConfig))
        : homeDirPath() + QStringLiteral("/.config");
    return QString::fromStdString((std::filesystem::path(base.toStdString()) / "muzaiten").string());
}

struct ConfigUiEntry {
    bool present = false;
    QString rawValue;
};

ConfigUiEntry readUiFromConfigFile(const QString &configPath)
{
    std::ifstream file(configPath.toStdString());
    if (!file.is_open()) {
        return {};
    }
    ConfigUiEntry entry;
    QString section;
    bool firstLine = true;
    for (std::string rawLine; std::getline(file, rawLine);) {
        QString line = QString::fromUtf8(rawLine.data(), static_cast<qsizetype>(rawLine.size()));
        if (firstLine) {
            firstLine = false;
            if (line.startsWith(QChar(0xFEFF))) {
                line.remove(0, 1);
            }
        }
        line = line.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')) || line.startsWith(QLatin1Char(';'))) {
            continue;
        }
        if (line.startsWith(QLatin1Char('['))) {
            const qsizetype close = line.indexOf(QLatin1Char(']'));
            if (close > 0) {
                section = line.mid(1, close - 1).trimmed().toLower();
            }
            continue;
        }
        if (!section.isEmpty() && section != QLatin1String("general") && section != QLatin1String("ui")) {
            continue;
        }
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq < 0) {
            continue;
        }
        const QString key = line.left(eq).trimmed().toLower();
        if (key != QLatin1String("ui")) {
            continue;
        }
        QString val = line.mid(eq + 1).trimmed();
        if (!val.isEmpty() && (val.at(0) == QLatin1Char('"') || val.at(0) == QLatin1Char('\''))) {
            const QChar quote = val.at(0);
            const qsizetype endQuote = val.indexOf(quote, 1);
            if (endQuote > 0) {
                const QString rest = val.mid(endQuote + 1).trimmed();
                if (rest.isEmpty() || rest.startsWith(QLatin1Char('#')) || rest.startsWith(QLatin1Char(';'))) {
                    val = val.mid(1, endQuote - 1).trimmed();
                }
            }
        } else {
            for (qsizetype pos = 0; pos < val.size(); ++pos) {
                if (val.at(pos) == QLatin1Char('#') || val.at(pos) == QLatin1Char(';')) {
                    val = val.left(pos).trimmed();
                    break;
                }
            }
        }
        entry.present = true;
        entry.rawValue = val;
    }
    return entry;
}

bool validateExplicitUi(const QString &value, const char *source)
{
    if (value.compare(QLatin1String("umber"), Qt::CaseInsensitive) == 0) return true;
    if (value.compare(QLatin1String("qt"), Qt::CaseInsensitive) == 0) {
        std::fprintf(stderr, "muzaiten: %s requests the retired Qt desktop. Use umber instead.\n", source);
    } else {
        std::fprintf(stderr, "muzaiten: invalid %s value \"%s\" (expected umber)\n", source, qPrintable(value));
    }
    return false;
}

bool validateGuiSelectors(int argc, char **argv, int guiCommand, std::vector<bool> &skipArgs)
{
    skipArgs.assign(static_cast<size_t>(argc), false);
    bool explicitUi = false;
    for (int i = 1; i < argc; ++i) {
        if (i == guiCommand) continue;
        const std::string_view word(argv[i]);
        if (word == "--") break;
        if (word != "--ui" && !word.starts_with("--ui=")) continue;
        skipArgs[i] = true;
        QString ui;
        if (word == "--ui") {
            if (++i < argc) {
                skipArgs[i] = true;
                ui = QString::fromLocal8Bit(argv[i]).trimmed();
            }
        } else {
            ui = QString::fromLocal8Bit(argv[i] + 5).trimmed();
        }
        if (ui.isEmpty()) {
            std::fputs("muzaiten: --ui requires a value (expected umber)\n", stderr);
            return false;
        }
        if (!validateExplicitUi(ui, "--ui")) return false;
        explicitUi = true;
    }
    if (explicitUi) return true;

    const QString envUi = qEnvironmentVariable("MUZAITEN_UI").trimmed();
    if (!envUi.isEmpty()) return validateExplicitUi(envUi, "MUZAITEN_UI");

    const QString configDir = resolveLauncherConfigDir(argc, argv, guiCommand, skipArgs);
    const QString configPath = QString::fromStdString((std::filesystem::path(configDir.toStdString()) / "muzaiten.conf").string());
    const ConfigUiEntry configured = readUiFromConfigFile(configPath);
    if (!configured.present || configured.rawValue.compare(QLatin1String("umber"), Qt::CaseInsensitive) == 0)
        return true;
    if (configured.rawValue.compare(QLatin1String("qt"), Qt::CaseInsensitive) == 0) {
        std::fprintf(stderr, "muzaiten: warning: ui=qt in %s is obsolete. Using umber without changing the file.\n",
                     qPrintable(configPath));
        return true;
    }
    std::fprintf(stderr, "muzaiten: invalid ui value \"%s\" in %s (expected umber)\n",
                 qPrintable(configured.rawValue), qPrintable(configPath));
    return false;
}

bool rejectRecoveryOption(std::string_view word)
{
    const auto name = word.substr(0, word.find('='));
    if (name == "--legacy-adoption") {
        std::fputs("muzaiten: --legacy-adoption is obsolete. Close the profile and run "
                   "'muzaiten legacy-bridge inspect' offline with the same profile options.\n", stderr);
    } else if (name == "--checkpoint-restore" || name == "--recovery-folder") {
        std::fprintf(stderr, "muzaiten: %.*s is obsolete. Inspect checkpoints offline with "
                     "'muzaiten checkpoint discover <private-directory>' before restoring.\n",
                     static_cast<int>(name.size()), name.data());
    } else {
        return false;
    }
    return true;
}

int checkGuiStorage(int argc, char **argv, int guiCommand, int checkOption, const std::vector<bool> &skipArgs)
{
    // The launcher parser leaves profile options after "gui" for the desktop.
    ProfileArguments::Selection profile;
    if (!profile.parse(argc, argv, false)) return 2;
    for (int i = 1; i < argc; ++i) {
        if (i == guiCommand || i == checkOption || skipArgs[i] || profile.consumed[i]) continue;
        std::fputs("muzaiten: --check-storage accepts only profile options and --ui umber\n", stderr);
        return 2;
    }
    if (!profile.apply()) return 1;
    return runStorageCheck();
}

bool guiOnlyOption(std::string_view word)
{
    constexpr std::string_view names[] = {
        "--ui", "--verbose", "--check-storage", "--legacy-adoption", "--checkpoint-restore",
        "--startup-probe", "--samples", "--input", "--no-tray", "--tray",
        "--attach-runtime", "--runtime-socket", "--start-runtime",
        "--recovery-folder", "--platform", "-platform", "--style", "-style",
    };
    for (const auto name : names) {
        if (word == name || word.starts_with(std::string(name) + "=")) return true;
    }
    return word.starts_with("--demo-");
}

int runStartupProbe(const QString &desktop, int argc, char **argv, int guiCommand, const std::vector<bool> &skipArgs)
{
    int samples = 1;
    bool json = false;
    QStringList forwarded;
    for (int i = 1; i < argc; ++i) {
        if (i == guiCommand || (static_cast<size_t>(i) < skipArgs.size() && skipArgs[static_cast<size_t>(i)])) continue;
        const QString word = QString::fromLocal8Bit(argv[i]);
        if (word == QStringLiteral("--samples")) {
            if (++i >= argc) { std::fputs("muzaiten: --samples needs a number\n", stderr); return 2; }
            bool valid = false;
            samples = QString::fromLocal8Bit(argv[i]).toInt(&valid);
            if (!valid || samples < 1 || samples > 20) { std::fputs("muzaiten: samples must be 1 to 20\n", stderr); return 2; }
        } else if (word == QStringLiteral("--json")) json = true;
        else forwarded.append(word);
    }
    if (!forwarded.contains(QStringLiteral("--no-tray"))) forwarded.append(QStringLiteral("--no-tray"));
    Json measurements = Json::array();
    QVector<double> times;
    for (int sample = 0; sample < samples; ++sample) {
        muzaiten::native::ProcessSpec spec;
        spec.executable = desktop.toStdString();
        spec.args.reserve(static_cast<size_t>(forwarded.size()));
        for (const QString &arg : forwarded) {
            spec.args.push_back(arg.toStdString());
        }
        spec.env.emplace_back("MUZAITEN_REFUSE_SECOND_INSTANCE", "1");
        const auto child = muzaiten::native::runSync(spec, std::chrono::milliseconds{45000});
        if (!child.error.empty() || child.timedOut) {
            std::fputs("muzaiten: startup probe could not finish\n", stderr);
            return 1;
        }
        const auto parsed = muzaiten::native::parseJson(child.stdoutData);
        const Json result = (parsed && parsed->is_object()) ? *parsed : Json::object();
        if (child.termSignal != 0 || child.exitCode != 0 || !jsonqt::boolField(result, "ok")) {
            const Json refusal{
                {"ok", false},
                {"error", "Startup probe failed or profile is already owned"},
                {"sample", sample + 1},
            };
            if (json) std::puts(muzaiten::native::dumpJsonSafe(refusal).c_str());
            else std::fputs("muzaiten: startup probe failed or profile is already owned\n", stderr);
            return 1;
        }
        measurements.push_back(result);
        for (const auto &row : jsonqt::fieldArray(result, "phases")) {
            if (jsonqt::qstr(row, "phase") == QStringLiteral("runtime_ready") && jsonqt::boolField(row, "ok")) {
                times.append(jsonqt::doubleField(row, "ms"));
                break;
            }
        }
    }
    if (times.size() != samples) return 1;
    std::sort(times.begin(), times.end());
    const double median = samples % 2 ? times[samples / 2] : (times[samples / 2 - 1] + times[samples / 2]) / 2;
    QMap<QString, QVector<double>> phases;
    for (const auto &sample : measurements) {
        for (const auto &row : jsonqt::fieldArray(sample, "phases")) {
            if (jsonqt::boolField(row, "ok"))
                phases[jsonqt::qstr(row, "phase")].append(jsonqt::doubleField(row, "ms"));
        }
    }
    Json medians = Json::object();
    for (auto it = phases.begin(); it != phases.end(); ++it) {
        auto values = it.value();
        if (values.size() != samples) continue;
        std::sort(values.begin(), values.end());
        medians[jsonqt::jstr(it.key())] = samples % 2 ? values[samples / 2]
            : (values[samples / 2 - 1] + values[samples / 2]) / 2;
    }
    const Json result{
        {"ok", true},
        {"samples", std::move(measurements)},
        {"median_ms", median},
        {"median_phases_ms", std::move(medians)},
    };
    if (json) std::puts(muzaiten::native::dumpJsonSafe(result).c_str());
    else std::printf("%d launches, median runtime_ready %.3f ms\n", samples, median);
    return 0;
}

void setProcessName(const char *name) noexcept
{
#ifdef __linux__
    (void)::prctl(PR_SET_NAME, name, 0, 0, 0);
#else
    (void)name;
#endif
}

std::string_view executableBasename(const char *argv0) noexcept
{
    if (!argv0) return {};
    const std::string_view path(argv0);
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

void printGuiUsage()
{
    std::fputs(
        "Usage: muzaiten [--state-root PATH | --dev-state] gui [--ui umber] [GUI flags]\n"
        "       muzaiten [--state-root PATH | --dev-state] [--data-dir PATH]"
        " [--state-dir PATH] [--cache-dir PATH] [--config-dir PATH] gui [--ui umber] [GUI flags]\n"
        "\n"
        "The launcher checks --ui umber first, then MUZAITEN_UI, then ui in muzaiten.conf.\n"
        "The launcher looks for muzaiten-umber beside muzaiten or in libexec/muzaiten.\n"
        "\n"
        "  --help                  show this help without starting the desktop\n"
        "  --check-storage         inspect storage as JSON without starting services (use alone)\n"
        "  --verbose               enable diagnostic logging\n"
        "  --tray                  enable the desktop tray icon\n"
        "  --no-tray               omit the desktop tray icon\n"
        "  --version               print the desktop build version\n"
        "  --protocol PATH         serve local agent controls on a private Unix socket\n"
        "\n"
        "Runtime attachment:\n"
        "  --runtime-socket PATH   attach to an existing runtime at PATH without starting one\n"
        "  --socket PATH           alias for --runtime-socket PATH\n"
        "  --attach-runtime        require a standalone runtime for this profile\n"
        "  --start-runtime         with --attach-runtime, start it if missing (profile socket only)\n"
        "  --no-start-runtime      disable automatic runtime startup for the profile\n"
        "\n"
        "Startup measurement:\n"
        "  --startup-probe         measure startup and exit after readiness\n"
        "  --samples N             sequential probe launches (1 to 20, default 1)\n"
        "  --input                 include a synthetic first input event in the probe\n"
        "  --json                  print probe samples and medians as JSON\n"
        "\n"
        "For offline recovery, use muzaiten legacy-bridge inspect or muzaiten checkpoint discover <private-directory>.\n",
        stdout);
}

std::optional<int> dispatchFront(int argc, char **argv, std::vector<char *> &clientArguments)
{
    clientArguments = {argv[0]};
    ProfileArguments::Selection profile;
    if (!profile.parse(argc, argv, true)) return 2;
    const auto &shared = profile.consumed;
    bool sawJson = false;
    bool sawBareUi = false;
    int command = -1;
    for (int i = 1; i < argc; ++i) {
        if (shared[static_cast<size_t>(i)]) continue;
        clientArguments.push_back(argv[i]);
        if (command < 0) {
            const std::string_view word(argv[i]);
            if (word == "--json") {
                sawJson = true;
                continue;
            }
            if (word == "--ui") {
                sawBareUi = true;
                if (i + 1 < argc && !shared[static_cast<size_t>(i + 1)]) {
                    ++i;
                    clientArguments.push_back(argv[i]);
                }
                continue;
            }
            if (word.starts_with("--ui=")) {
                sawBareUi = true;
                continue;
            }
            command = i;
        }
    }
    const std::string_view selected = command < 0 ? std::string_view{} : std::string_view(argv[command]);
    const bool hasDisplay = (std::getenv("WAYLAND_DISPLAY") && *std::getenv("WAYLAND_DISPLAY"))
        || (std::getenv("DISPLAY") && *std::getenv("DISPLAY"));
    const bool graphical = selected == "gui" || (selected.empty() && !sawJson && hasDisplay);
    if (graphical) {
        bool help = false;
        bool probe = false;
        int storage = -1;
        if (selected == "gui") {
            for (int i = command + 1; i < argc; ++i) {
                const std::string_view word(argv[i]);
                if (word == "--") break;
                if (word == "--help" || word == "-h") help = true;
                if (word == "--startup-probe") probe = true;
                if (word == "--check-storage") storage = i;
                if (word.starts_with("--check-storage=")) {
                    std::fputs("muzaiten: --check-storage takes no value\n", stderr);
                    return 2;
                }
                if (rejectRecoveryOption(word)) return 2;
            }
        }
        if (help && storage < 0) {
            printGuiUsage();
            return 0;
        }
        std::vector<bool> skipArgs;
        if (!validateGuiSelectors(argc, argv, command, skipArgs)) return 2;
        if (storage >= 0) return checkGuiStorage(argc, argv, command, storage, skipArgs);
        constexpr auto exeName = "muzaiten-umber";
        muzaiten::helper_paths::ResolveOptions umberOpts;
        umberOpts.allowPathFallback = true;
        const std::string resolvedUmber = muzaiten::helper_paths::resolveHelperExecutable(exeName, umberOpts);
        const QString desktop = QString::fromLocal8Bit(resolvedUmber.c_str(), static_cast<qsizetype>(resolvedUmber.size()));
        if (desktop.isEmpty()) {
            std::fprintf(stderr, "muzaiten: GUI is not installed (%s)\n", exeName);
            return 1;
        }
        if (probe) return runStartupProbe(desktop, argc, argv, command, skipArgs);
        const QByteArray executable = desktop.toUtf8();
        std::vector<char *> forwarded{const_cast<char *>(executable.constData())};
        for (int i = 1; i < argc; ++i) {
            if (i != command && !skipArgs[static_cast<size_t>(i)]) forwarded.push_back(argv[i]);
        }
        forwarded.push_back(nullptr);
        execv(executable.constData(), forwarded.data());
        std::fprintf(stderr, "muzaiten: could not start %s: %s\n", exeName, std::strerror(errno));
        return 1;
    }
    if (rejectRecoveryOption(selected)) return 2;
    if ((selected.empty() && !sawBareUi) || selected == "help") {
        printUsage();
        return selected.empty() && clientArguments.size() > 1 ? 1 : 0;
    }
    if (selected == "runtime") {
        bool hasPositionalVerb = false;
        for (int i = command + 1; i < argc; ++i) {
            if (shared[static_cast<size_t>(i)]) continue;
            const std::string_view word(argv[i]);
            if (!word.empty() && word.front() != '-') {
                hasPositionalVerb = true;
                break;
            }
        }
        if (!hasPositionalVerb) {
            setProcessName("muzaiten-runtime");
            static char runtimeArgv0[] = "muzaiten-runtime";
            std::vector<char *> runtimeArguments{runtimeArgv0};
            for (int i = 1; i < argc; ++i) {
                if (i != command) runtimeArguments.push_back(argv[i]);
            }
            runtimeArguments.push_back(nullptr);
            int runtimeArgc = static_cast<int>(runtimeArguments.size() - 1);
            return runMuzaitenRuntime(runtimeArgc, runtimeArguments.data());
        }
    }
    if (!profile.apply()) return 1;
    if (selected == "features") {
        setProcessName("muzaiten-features");
        std::vector<char *> featureArguments{argv[0]};
        for (size_t i = 1; i < clientArguments.size(); ++i)
            if (clientArguments[i] != argv[command]
                && std::string_view(clientArguments[i]) != "--json") featureArguments.push_back(clientArguments[i]);
        for (size_t i = 1; i < clientArguments.size(); ++i)
            if (std::string_view(clientArguments[i]) == "--json") featureArguments.push_back(clientArguments[i]);
        int featureArgc = static_cast<int>(featureArguments.size());
        featureArguments.push_back(nullptr);
        return runFeatures(featureArgc, featureArguments.data());
    }
    for (int i = 1; i < argc; ++i) {
        if (shared[static_cast<size_t>(i)]) continue;
        if (guiOnlyOption(argv[i]) && !(selected == "play-extension" && i > command && i <= command + 2)) {
            std::fprintf(stderr, "muzaiten: %s is a GUI flag; use muzaiten gui\n", argv[i]);
            return 2;
        }
    }
    clientArguments.push_back(nullptr);
    return std::nullopt;
}

}

int main(int argc, char **argv) try
{
    if (argc > 0 && executableBasename(argv[0]) == "muzaiten-runtime") {
        setProcessName("muzaiten-runtime");
        return runMuzaitenRuntime(argc, argv);
    }
    std::vector<char *> clientArguments;
    if (const auto front = dispatchFront(argc, argv, clientArguments)) return *front;
    muzaiten::AllocatorTuning::configureProcess();
    muzaiten::native::EventLoop cliLoop;
    muzaiten::native::EventLoopScope cliLoopScope(&cliLoop);
    const int clientArgc = static_cast<int>(clientArguments.size() - 1);
    QStringList arguments;
    arguments.reserve(std::max(0, clientArgc - 1));
    for (int i = 1; i < clientArgc; ++i) {
        arguments.push_back(QString::fromLocal8Bit(clientArguments[static_cast<size_t>(i)]));
    }
    // Answered locally from the compiled-in build identity, before any path,
    // store or socket is resolved: it describes this binary, not a running app.
    if (arguments.size() == 1 && arguments.first() == QLatin1String("--version")) {
        std::printf("muzaiten %s\n", muzaiten::buildVersion);
        return 0;
    }

    const bool json = arguments.removeAll(QStringLiteral("--json")) > 0;
    if (arguments.isEmpty() || arguments.first() == QLatin1String("--help") || arguments.first() == QLatin1String("-h")) {
        printUsage();
        return arguments.isEmpty() ? 1 : 0;
    }

    QString command = arguments.takeFirst();
    if (command == QLatin1String("ui")) {
        if (arguments != QStringList{QStringLiteral("state")}) return 2;
        command = QStringLiteral("ui-state");
        arguments.clear();
    }
    if (command == QLatin1String("instance") || command == QLatin1String("raise") || command == QLatin1String("startup")
        || command == QLatin1String("quit") || command == QLatin1String("playback-timing")
        || command == QLatin1String("navigate") || command == QLatin1String("ui-state"))
        return runDesktopControlCli(command, arguments, json);
    if (command == QLatin1String("import")) return runPortableImport(arguments, json);
    if (command == QLatin1String("export")) return runPortableExport(arguments, json);
    if (command == QLatin1String("matches")) return runPortableMatches(arguments, json, false);
    if (command == QLatin1String("match")) return runPortableMatches(arguments, json, true);
    if (command == QLatin1String("proposals")) return runPortableProposals(arguments, json);
    if (command == QLatin1String("identity")) return runIdentityCli(arguments, json);
    if (command == QLatin1String("authority")) return runAuthorityCli(arguments, json);
    Json args = Json::object();

    if (command == QLatin1String("toggle")) {
        command = QStringLiteral("play-pause");
    }
    if (command == QLatin1String("previous")) {
        command = QStringLiteral("prev");
    }

    // `search` is handled entirely client-side (opens the library DB directly),
    // so it works without a running instance and never touches the socket.
    // These offline commands can open a legacy library for migration or edits.
    const QStringList legacyOwners{QStringLiteral("search"), QStringLiteral("semantic-search"), QStringLiteral("genre-report"),
        QStringLiteral("duplicate-groups"), QStringLiteral("pin-copy"), QStringLiteral("unpin-copy"),
        QStringLiteral("radio-genre"), QStringLiteral("radio-weights"), QStringLiteral("radio-learn"),
        QStringLiteral("genre-alias")};
    std::optional<LegacySource::ProfileLease> legacyLease;
    if (legacyOwners.contains(command)) legacyLease.emplace(StoreGeneration::process(), false);
    if (command == QLatin1String("legacy-bridge")) return runLegacyBridge(arguments, json);
    if (command == QLatin1String("checkpoint")) {
        return runCheckpoint(arguments);
    }
    if (command == QLatin1String("search")) {
        return runSearch(arguments, json);
    }
    if (command == QLatin1String("semantic-search")) {
        return runSemanticSearch(arguments, json);
    }
    if (command == QLatin1String("genre-report")) {
        return runGenreReport(arguments, json);
    }
    if (command == QLatin1String("features-status")) {
        return runFeaturesStatus(arguments, json);
    }
    if (command == QLatin1String("duplicate-groups")) {
        return runDuplicateGroups(arguments, json);
    }
    if (command == QLatin1String("pin-copy")) {
        return runPinCopy(arguments, json);
    }
    if (command == QLatin1String("unpin-copy")) {
        return runUnpinCopy(arguments, json);
    }
    if (command == QLatin1String("radio-genre")) {
        return runRadioGenre(arguments, json);
    }
    if (command == QLatin1String("radio-taste")) {
        return runRadioTaste(arguments);
    }
    if (command == QLatin1String("radio-weights")) {
        return runRadioWeights(arguments, json);
    }
    if (command == QLatin1String("radio-learn")) {
        return runRadioLearn(arguments, json);
    }
    if (command == QLatin1String("genre-alias")) {
        return runGenreAlias(arguments, json);
    }

    if (command == QLatin1String("extensions")) {
        const QString verb = arguments.isEmpty() ? QStringLiteral("status") : arguments.takeFirst();
        if (verb == QLatin1String("list") || verb == QLatin1String("status")) {
            if (arguments.size() > (verb == QLatin1String("status") ? 1 : 0))
                return fail(QStringLiteral("extensions list takes no arguments; status accepts an optional id"));
            if (!arguments.isEmpty()) args["id"] = jsonqt::jstr(arguments.takeFirst());
        } else if (verb == QLatin1String("check-updates")) {
            if (arguments.size() > 1) return fail(QStringLiteral("check-updates accepts an optional extension ID"));
            if (!arguments.isEmpty()) args["id"] = jsonqt::jstr(arguments.takeFirst());
        } else if (verb == QLatin1String("auto-update")) {
            if (arguments.size() != 2 || (arguments[1] != QLatin1String("on") && arguments[1] != QLatin1String("off")))
                return fail(QStringLiteral("Use extensions auto-update <id> on|off"));
            args["id"] = jsonqt::jstr(arguments.first());
            args["enabled"] = (arguments[1] == QLatin1String("on"));
        } else if (verb == QLatin1String("online-checks")) {
            if (arguments != QStringList{"on"} && arguments != QStringList{"off"})
                return fail(QStringLiteral("Choose online-checks on or off"));
            args["enabled"] = (arguments.first() == QLatin1String("on"));
        } else if (verb == QLatin1String("install") || verb == QLatin1String("install-update")) {
            const bool local = verb == QLatin1String("install");
            if (arguments.isEmpty()) return fail(QStringLiteral("Supply the release archive or extension ID"));
            if (local) args["archive"] = jsonqt::jstr(absoluteCleanPath(arguments.takeFirst()));
            else args["id"] = jsonqt::jstr(arguments.takeFirst());
            while (!arguments.isEmpty()) {
                const auto option = arguments.takeFirst();
                if (local && option == QLatin1String("--confirm-unsigned")) args["confirm_unsigned"] = true;
                else if (local && option == QLatin1String("--adopt-local")) args["adopt_local"] = true;
                else if (option == QLatin1String("--allow-offline-activation")) args["allow_offline_activation"] = true;
                else if (local && option == QLatin1String("--signature") && !arguments.isEmpty())
                    args["signature"] = jsonqt::jstr(absoluteCleanPath(arguments.takeFirst()));
                else if (option == QLatin1String("--confirm-key") && !arguments.isEmpty())
                    args["confirm_key"] = jsonqt::jstr(arguments.takeFirst().toUpper());
                else return fail(QStringLiteral("Invalid extension install option"));
            }
        } else if (verb == QLatin1String("enable") || verb == QLatin1String("update") || verb == QLatin1String("disable")) {
            const bool enable = verb != QLatin1String("disable");
            const bool acknowledge = !enable && arguments.removeAll(QStringLiteral("--acknowledge-backlog")) > 0;
            if (arguments.isEmpty()) return fail(QStringLiteral("Extension id is required"));
            args["id"] = jsonqt::jstr(arguments.takeFirst());
            args["acknowledge_backlog"] = acknowledge;
            Json grants = Json::array();
            if (enable) {
                while (arguments.size() >= 2 && arguments.first() == QLatin1String("--grant")) {
                    arguments.removeFirst();
                    grants.push_back(jsonqt::jstr(arguments.takeFirst()));
                }
                if (!grants.empty()) args["grants"] = std::move(grants);
            }
            if (!arguments.isEmpty()) return fail(QStringLiteral("Invalid extension approval or disable option"));
        } else if (verb == QLatin1String("connect")) {
            if (arguments.size() != 1) return fail(QStringLiteral("extensions connect needs an id"));
            args["id"] = jsonqt::jstr(arguments.first());
        } else if (verb == QLatin1String("remove-connection")) {
            if (arguments.size() != 3)
                return fail(QStringLiteral("extensions remove-connection needs an id, connection and generation"));
            bool valid = false;
            const qint64 generation = arguments.at(2).toLongLong(&valid);
            if (!valid || generation <= 0 || generation > 9007199254740991LL)
                return fail(QStringLiteral("Invalid connection generation"));
            args["id"] = jsonqt::jstr(arguments.at(0));
            args["connection"] = jsonqt::jstr(arguments.at(1));
            args["generation"] = static_cast<int64_t>(generation);
        } else if (verb == QLatin1String("invoke")) {
            if (arguments.size() < 2 || arguments.size() > 3)
                return fail(QStringLiteral("extensions invoke needs an id, action and optional JSON object"));
            args["id"] = jsonqt::jstr(arguments.takeFirst());
            args["action"] = jsonqt::jstr(arguments.takeFirst());
            Json input = Json::object();
            if (!arguments.isEmpty()) {
                const auto parsed = jsonqt::parseJsonString(arguments.first());
                if (!parsed || !parsed->is_object())
                    return fail(QStringLiteral("Extension input must be a JSON object"));
                input = *parsed;
            }
            args["input"] = std::move(input);
        } else return fail(QStringLiteral("Unknown extensions verb"));
        command = QStringLiteral("extensions-") + verb;
    }
    if (command == QLatin1String("extensions-log")) {
        if (arguments.size() != 1) return fail(QStringLiteral("extensions-log needs an extension ID"));
        args["id"] = jsonqt::jstr(arguments.takeFirst());
    }

    if (command == QLatin1String("play-extension")) {
        if (arguments.size() != 2) return fail(QStringLiteral("play-extension needs an extension ID and item ID"));
        args["extension"] = jsonqt::jstr(arguments[0]);
        args["item"] = jsonqt::jstr(arguments[1]);
    }
    bool runtimeStopWait = false;
    int runtimeStopTimeoutMs = 15000;
    if (command == QLatin1String("runtime")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("runtime needs a subcommand: start, status, or stop"));
        }
        const QString verb = arguments.takeFirst();
        if (verb == QLatin1String("start")) {
            bool wait = true;
            bool sawWaitFlag = false;
            int timeoutMs = 15000;
            while (!arguments.isEmpty()) {
                const QString opt = arguments.takeFirst();
                if (opt == QLatin1String("--wait") && !sawWaitFlag) {
                    wait = true;
                    sawWaitFlag = true;
                } else if (opt == QLatin1String("--no-wait") && !sawWaitFlag) {
                    wait = false;
                    sawWaitFlag = true;
                } else if (opt == QLatin1String("--timeout") && !arguments.isEmpty()) {
                    bool ok = false;
                    timeoutMs = arguments.takeFirst().toInt(&ok);
                    if (!ok || timeoutMs < 0 || timeoutMs > 3600000) {
                        return fail(QStringLiteral("runtime start --timeout must be 0 to 3600000 ms"));
                    }
                } else {
                    return fail(QStringLiteral("runtime start accepts [--wait | --no-wait] [--timeout MS]"));
                }
            }
            const auto reportStartError = [json](const QString &message) {
                if (json) {
                    const Json out{{"ok", false}, {"error", jsonqt::jstr(message)}};
                    std::printf("%s\n", muzaiten::native::dumpJsonSafe(out).c_str());
                    return 1;
                }
                return fail(message);
            };
            const auto generation = StoreGeneration::process();
            const QString expectedGen = generation.selectedCore()
                ? QString::fromStdString(generation.selectedCore()->generationId().text())
                : QString();
            const std::string stateDir = AppPaths::stateDir(generation.profile(), true);
            const QString serverPath = QString::fromStdString(IpcSocket::serverPath(stateDir));

            const auto probeRuntimeInfo = [&](Json &outInfo, int connectMs, int readMs) -> bool {
                const std::string encodedServer = serverPath.toStdString();
                muzaiten::native::UnixClientSocket probe;
                if (!probe.connect(encodedServer, connectMs)) {
                    return false;
                }
                const Json req{{"command", "runtime-info"}};
                const std::string encodedReq = muzaiten::native::dumpJsonSafe(req) + '\n';
                if (!probe.writeAll(encodedReq, readMs)) {
                    return false;
                }
                const auto line = probe.readLine(4 * 1024 * 1024, readMs);
                if (!line.has_value()) {
                    return false;
                }
                const auto parsed = muzaiten::native::parseJson(*line);
                outInfo = (parsed && parsed->is_object()) ? *parsed : Json::object();
                return jsonqt::boolField(outInfo, "ok");
            };

            Json existing = Json::object();
            if (probeRuntimeInfo(existing, 250, 1000)) {
                const QString runningGen = jsonqt::qstr(existing, "generation");
                if (!expectedGen.isEmpty() && !runningGen.isEmpty() && runningGen != expectedGen) {
                    return reportStartError(QStringLiteral("The running instance has a different store generation"));
                }
                existing["started"] = false;
                existing["already_running"] = true;
                existing["waited"] = false;
                if (json) {
                    std::printf("%s\n", muzaiten::native::dumpJsonSafe(existing).c_str());
                } else {
                    std::printf("runtime already running (pid %lld, mode %s)\n",
                                static_cast<long long>(jsonqt::int64Field(existing, "pid")),
                                jsonqt::boolField(existing, "headless") ? "headless" : "desktop");
                    std::printf("runtime_socket: %s\n",
                                qPrintable(jsonqt::qstr(existing, "runtime_socket", serverPath)));
                }
                return 0;
            }

            muzaiten::helper_paths::ResolveOptions runtimeOpts;
            runtimeOpts.envVar = "MUZAITEN_RUNTIME_BINARY";
            runtimeOpts.allowPathFallback = true;
            const std::string resolvedRuntime = muzaiten::helper_paths::resolveHelperExecutable(
                "muzaiten-runtime", runtimeOpts);
            const QString runtimeBin = QString::fromLocal8Bit(
                resolvedRuntime.c_str(), static_cast<qsizetype>(resolvedRuntime.size()));
            if (runtimeBin.isEmpty()) {
                return reportStartError(QStringLiteral("Runtime executable is not installed (muzaiten-runtime)"));
            }

            qint64 spawnedPid = 0;
            if (!startDetachedNullIo(resolvedRuntime, spawnedPid) || spawnedPid <= 0) {
                return reportStartError(QStringLiteral("Could not launch muzaiten-runtime"));
            }

            if (!wait) {
                const Json out{
                    {"ok", true},
                    {"started", true},
                    {"already_running", false},
                    {"waited", false},
                    {"pid", static_cast<int64_t>(spawnedPid)},
                    {"runtime_socket", jsonqt::jstr(serverPath)},
                };
                if (json) {
                    std::printf("%s\n", muzaiten::native::dumpJsonSafe(out).c_str());
                } else {
                    std::printf("runtime started (pid %lld)\n", static_cast<long long>(spawnedPid));
                    std::printf("runtime_socket: %s\n", qPrintable(serverPath));
                }
                return 0;
            }

            muzaiten::native::Deadline waitDeadline(timeoutMs);
            Json readyInfo = Json::object();
            bool becameReady = false;
            while (!waitDeadline.hasExpired()) {
                if (probeRuntimeInfo(readyInfo, 200, 1000)
                    && jsonqt::boolField(readyInfo, "startup_complete")) {
                    becameReady = true;
                    break;
                }
                if (::kill(static_cast<pid_t>(spawnedPid), 0) != 0 && errno == ESRCH) {
                    return reportStartError(QStringLiteral("muzaiten-runtime exited before becoming ready"));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            if (!becameReady) {
                return reportStartError(QStringLiteral("Timed out waiting for muzaiten-runtime to become ready"));
            }
            const QString runningGen = jsonqt::qstr(readyInfo, "generation");
            if (!expectedGen.isEmpty() && !runningGen.isEmpty() && runningGen != expectedGen) {
                return reportStartError(QStringLiteral("The running instance has a different store generation"));
            }
            readyInfo["started"] = true;
            readyInfo["already_running"] = false;
            readyInfo["waited"] = true;
            if (json) {
                std::printf("%s\n", muzaiten::native::dumpJsonSafe(readyInfo).c_str());
            } else {
                std::printf("runtime started (pid %lld, mode %s)\n",
                            static_cast<long long>(jsonqt::int64Field(readyInfo, "pid", spawnedPid)),
                            jsonqt::boolField(readyInfo, "headless") ? "headless" : "desktop");
                std::printf("runtime_socket: %s\n",
                            qPrintable(jsonqt::qstr(readyInfo, "runtime_socket", serverPath)));
            }
            return 0;
        } else if (verb == QLatin1String("status")) {
            if (!arguments.isEmpty()) {
                return fail(QStringLiteral("runtime status takes no arguments"));
            }
            command = QStringLiteral("runtime-info");
        } else if (verb == QLatin1String("stop")) {
            bool wait = true;
            bool sawWaitFlag = false;
            while (!arguments.isEmpty()) {
                const QString opt = arguments.takeFirst();
                if (opt == QLatin1String("--wait") && !sawWaitFlag) {
                    wait = true;
                    sawWaitFlag = true;
                } else if (opt == QLatin1String("--no-wait") && !sawWaitFlag) {
                    wait = false;
                    sawWaitFlag = true;
                } else if (opt == QLatin1String("--timeout") && !arguments.isEmpty()) {
                    bool ok = false;
                    runtimeStopTimeoutMs = arguments.takeFirst().toInt(&ok);
                    if (!ok || runtimeStopTimeoutMs < 0 || runtimeStopTimeoutMs > 3600000) {
                        return fail(QStringLiteral("runtime stop --timeout must be 0 to 3600000 ms"));
                    }
                } else {
                    return fail(QStringLiteral("runtime stop accepts [--wait | --no-wait] [--timeout MS]"));
                }
            }
            runtimeStopWait = wait;
            args["wait"] = wait;
            command = QStringLiteral("runtime-shutdown");
        } else {
            return fail(QStringLiteral("runtime needs a subcommand: start, status, or stop"));
        }
    }

    const auto isQueueSliceArg = [](const QString &word) {
        return word == QLatin1String("--offset")
            || word == QLatin1String("--limit")
            || word == QLatin1String("--around-current")
            || word.startsWith(QLatin1String("--offset="))
            || word.startsWith(QLatin1String("--limit="));
    };
    if (command == QLatin1String("queue") && !arguments.isEmpty()
        && std::ranges::any_of(arguments, isQueueSliceArg)) {
        bool sawOffset = false;
        bool sawLimit = false;
        bool sawAround = false;
        while (!arguments.isEmpty()) {
            const QString opt = arguments.takeFirst();
            if (opt == QLatin1String("--around-current") && !sawAround) {
                sawAround = true;
                args["around_current"] = true;
            } else if ((opt == QLatin1String("--offset") || opt.startsWith(QLatin1String("--offset="))) && !sawOffset) {
                sawOffset = true;
                QString value;
                if (opt.startsWith(QLatin1String("--offset="))) {
                    value = opt.mid(9);
                } else {
                    if (arguments.isEmpty()) {
                        return fail(QStringLiteral("queue --offset needs a non-negative integer"));
                    }
                    value = arguments.takeFirst();
                }
                bool ok = false;
                const qint64 offset = value.toLongLong(&ok);
                if (!ok || offset < 0 || offset > std::numeric_limits<int>::max()) {
                    return fail(QStringLiteral("queue --offset needs a non-negative integer"));
                }
                args["offset"] = static_cast<int64_t>(offset);
            } else if ((opt == QLatin1String("--limit") || opt.startsWith(QLatin1String("--limit="))) && !sawLimit) {
                sawLimit = true;
                QString value;
                if (opt.startsWith(QLatin1String("--limit="))) {
                    value = opt.mid(8);
                } else {
                    if (arguments.isEmpty()) {
                        return fail(QStringLiteral("queue --limit needs a non-negative integer"));
                    }
                    value = arguments.takeFirst();
                }
                bool ok = false;
                const qint64 limit = value.toLongLong(&ok);
                if (!ok || limit < 0 || limit > std::numeric_limits<int>::max()) {
                    return fail(QStringLiteral("queue --limit needs a non-negative integer"));
                }
                args["limit"] = static_cast<int64_t>(limit);
            } else {
                return fail(QStringLiteral("queue slice accepts --offset N, --limit N, and --around-current"));
            }
        }
    } else if (command == QLatin1String("jump")
               || (command == QLatin1String("queue") && !arguments.isEmpty())) {
        if (!takeRevision(arguments, args) || arguments.size() != 1)
            return fail(QStringLiteral("queue jump needs one row index or occurrence ID and an optional revision"));
        command = QStringLiteral("queue-jump");
        const auto target = arguments.first();
        if (target.startsWith(QStringLiteral("occurrence_"))) {
            args["occurrence"] = jsonqt::jstr(target);
        } else {
            bool ok = false;
            const int index = target.toInt(&ok);
            if (!ok || index < 0) return fail(QStringLiteral("queue jump needs a row index or occurrence ID"));
            args["index"] = index;
        }
    } else if (command == QLatin1String("enqueue")) {
        if (!takeTarget(arguments, args, {QStringLiteral("recording"), QStringLiteral("file"),
                                          QStringLiteral("playlist"), QStringLiteral("occurrence")})
            || !takeRevision(arguments, args)) return fail(QStringLiteral("Invalid enqueue target or revision"));
        const bool portable = args.contains("recording") || args.contains("file")
            || args.contains("playlist") || args.contains("occurrence");
        Json paths = Json::array();
        bool play = false;
        bool next = false;
        bool stdin0 = false;
        for (const QString &word : arguments) {
            if (word == QLatin1String("--play")) {
                play = true;
            } else if (word == QLatin1String("--next")) {
                next = true;
            } else if (word == QLatin1String("--stdin0")) {
                stdin0 = true; // read NUL-separated paths from stdin (used by the picker)
            } else if (word.startsWith(QLatin1String("--"))) {
                return fail(QStringLiteral("unknown enqueue option \"%1\"").arg(word));
            } else {
                // Resolve against the client's cwd; the server has its own.
                paths.push_back(jsonqt::jstr(absoluteCleanPath(word)));
            }
        }
        if (portable && (stdin0 || !paths.empty()))
            return fail(QStringLiteral("Use a portable enqueue target or paths"));
        if (stdin0) {
            QByteArray raw;
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
                if (n > 0) {
                    raw.append(buf, static_cast<qsizetype>(n));
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            const QList<QByteArray> chunks = raw.split('\0');
            for (const QByteArray &chunk : chunks) {
                if (!chunk.isEmpty()) {
                    paths.push_back(std::string(chunk.constData(), static_cast<size_t>(chunk.size())));
                }
            }
        }
        if (!portable && paths.empty()) return fail(QStringLiteral("enqueue needs paths or a portable target"));
        if (!portable) args["paths"] = std::move(paths);
        if (play) {
            args["play"] = true;
        }
        if (next) {
            args["next"] = true;
        }
    } else if (command == QLatin1String("scrobble-backfill")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("scrobble-backfill needs a service: listenbrainz, lastfm, status, or cancel"));
        }
        const QString service = arguments.first().toLower();
        if (service == QLatin1String("reset")) {
            if (arguments.size() < 2) {
                return fail(QStringLiteral("scrobble-backfill reset needs a service: listenbrainz or lastfm"));
            }
            const QString target = arguments.at(1).toLower();
            if (target != QLatin1String("listenbrainz") && target != QLatin1String("lastfm")) {
                return fail(QStringLiteral("scrobble-backfill reset service must be listenbrainz or lastfm"));
            }
            args["service"] = jsonqt::jstr(service);
            args["target"] = jsonqt::jstr(target);
        } else if (service != QLatin1String("listenbrainz") && service != QLatin1String("lastfm")
                   && service != QLatin1String("status") && service != QLatin1String("cancel")) {
            return fail(QStringLiteral("scrobble-backfill service must be listenbrainz, lastfm, status, cancel, or reset"));
        } else {
            args["service"] = jsonqt::jstr(service);
        }
    } else if (command == QLatin1String("start-taste-radio")) {
        if (arguments.size() != 1 || !TasteProfiles::validName(arguments.first().toStdString())) {
            return fail(QStringLiteral("start-taste-radio needs one local taste seed name."));
        }
        args["name"] = jsonqt::jstr(arguments.first());
    } else if (command == QLatin1String("start-radio") || command == QLatin1String("play-file")) {
        QStringList targets{QStringLiteral("recording"), QStringLiteral("file")};
        if (command == QLatin1String("play-file")) targets << QStringLiteral("occurrence") << QStringLiteral("playlist");
        if (!takeTarget(arguments, args, targets))
            return fail(QStringLiteral("Invalid portable playback target"));
        const bool portable = !args.empty();
        if (!takeRevision(arguments, args) || (portable ? !arguments.isEmpty() : arguments.size() != 1))
            return fail(QStringLiteral("Use one library path or portable playback target"));
        if (!portable) args["path"] = jsonqt::jstr(absoluteCleanPath(arguments.first()));
    } else if (command == QLatin1String("start-artist-radio")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("start-artist-radio needs an artist name"));
        }
        args["artist"] = jsonqt::jstr(arguments.join(QLatin1Char(' ')));
    } else if (command == QLatin1String("start-mix")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("start-mix needs a mode: rediscovery or deepcuts"));
        }
        args["mode"] = jsonqt::jstr(arguments.first().toLower());
    } else if (command == QLatin1String("radio-reasons")) {
        if (!arguments.isEmpty()) {
            return fail(QStringLiteral("radio-reasons does not take arguments"));
        }
    } else if (command == QLatin1String("seek")) {
        double seconds = 0.0;
        bool relative = false;
        if (arguments.isEmpty() || !parseTime(arguments.first(), seconds, relative)) {
            return fail(QStringLiteral("seek needs a position: seconds, mm:ss, or +/-seconds"));
        }
        args[relative ? "offset_ms" : "ms"] = seconds * 1000.0;
    } else if (command == QLatin1String("volume")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("volume needs a value: 0-100 or +/-N"));
        }
        const QString value = arguments.first();
        bool ok = false;
        const double percent = value.toDouble(&ok);
        if (!ok || !std::isfinite(percent)) {
            return fail(QStringLiteral("volume value \"%1\" is not a number").arg(value));
        }
        const bool relative = value.startsWith(QLatin1Char('+')) || value.startsWith(QLatin1Char('-'));
        args[relative ? "delta_percent" : "percent"] = percent;
    } else if (command == QLatin1String("repeat")) {
        if (arguments.size() != 1) {
            return fail(QStringLiteral("repeat needs one mode: off, one, or all"));
        }
        const QString mode = arguments.takeFirst().trimmed().toLower();
        if (mode != QLatin1String("off") && mode != QLatin1String("one") && mode != QLatin1String("all")) {
            return fail(QStringLiteral("repeat mode must be off, one, or all"));
        }
        args["mode"] = jsonqt::jstr(mode);
    } else if (command == QLatin1String("shuffle")) {
        if (arguments.size() != 1) {
            return fail(QStringLiteral("shuffle needs one mode: off, queue, library, or radio"));
        }
        const QString mode = arguments.takeFirst().trimmed().toLower();
        if (mode != QLatin1String("off") && mode != QLatin1String("queue")
            && mode != QLatin1String("library") && mode != QLatin1String("radio")) {
            return fail(QStringLiteral("shuffle mode must be off, queue, library, or radio"));
        }
        args["mode"] = jsonqt::jstr(mode);
    } else if (command == QLatin1String("prefer") || command == QLatin1String("rate")) {
        if (!takeRevision(arguments, args)
            || !takeTarget(arguments, args, {QStringLiteral("recording"), QStringLiteral("file"), QStringLiteral("occurrence")}))
            return fail(QStringLiteral("Invalid annotation target or revision"));
        const bool prefer = command == QLatin1String("prefer");
        if (prefer) {
            if (arguments.size() != 1 || (arguments.first() != QLatin1String("like")
                && arguments.first() != QLatin1String("dislike") && arguments.first() != QLatin1String("clear")))
                return fail(QStringLiteral("prefer needs like, dislike, or clear"));
            args["preference"] = jsonqt::jstr(arguments.takeFirst());
        } else {
            if (arguments.isEmpty()) {
                return fail(QStringLiteral("rate needs a value: 0-5 stars, \"raw <0-100>\", or \"clear\""));
            }
            QString value = arguments.takeFirst();
            if (value == QLatin1String("clear")) {
                args["clear"] = true;
            } else {
                bool raw = false;
                if (value == QLatin1String("raw")) {
                    raw = true;
                    if (arguments.isEmpty()) {
                        return fail(QStringLiteral("rate raw needs a 0-100 value"));
                    }
                    value = arguments.takeFirst();
                }
                bool ok = false;
                const double number = value.toDouble(&ok);
                const double max = raw ? 100.0 : 5.0;
                if (!ok || !std::isfinite(number) || number < 0.0 || number > max) {
                    return fail(QStringLiteral("rate value \"%1\" must be 0-%2").arg(value).arg(max));
                }
                args["rating"] = static_cast<int>(std::lround(raw ? number : number * 20.0));
            }
        }
        if (!arguments.isEmpty()) return fail(QStringLiteral("Unexpected annotation argument"));
    } else if (command == QLatin1String("telemetry-query")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("telemetry-query needs a subcommand: status, enable, disable, or artwork"));
        }
        const QString sub = arguments.takeFirst().trimmed().toLower();
        if (sub == QLatin1String("status")) {
            if (!arguments.isEmpty()) {
                return fail(QStringLiteral("telemetry-query status accepts only --json"));
            }
            command = QStringLiteral("debug-telemetry-status");
        } else if (sub == QLatin1String("enable") || sub == QLatin1String("disable")) {
            const bool enable = (sub == QLatin1String("enable"));
            args["enabled"] = enable;
            while (!arguments.isEmpty()) {
                const QString opt = arguments.takeFirst();
                if (enable && (opt == QLatin1String("--path") || opt.startsWith(QLatin1String("--path=")))) {
                    QString value;
                    if (opt.startsWith(QLatin1String("--path="))) {
                        value = opt.mid(7);
                    } else {
                        if (arguments.isEmpty()) {
                            return fail(QStringLiteral("telemetry-query enable --path needs a file path"));
                        }
                        value = arguments.takeFirst();
                    }
                    if (value.trimmed().isEmpty()) {
                        return fail(QStringLiteral("telemetry-query enable --path needs a non-empty file path"));
                    }
                    args["path"] = jsonqt::jstr(absoluteCleanPath(value));
                } else {
                    return fail(QStringLiteral("unknown telemetry-query option \"%1\"").arg(opt));
                }
            }
            command = QStringLiteral("debug-telemetry-set");
        } else if (sub == QLatin1String("artwork")) {
            while (!arguments.isEmpty()) {
                const QString opt = arguments.takeFirst();
                if (opt == QLatin1String("--missing")) {
                    args["only_missing"] = true;
                } else if (opt == QLatin1String("--limit") || opt.startsWith(QLatin1String("--limit="))) {
                    QString value;
                    if (opt.startsWith(QLatin1String("--limit="))) {
                        value = opt.mid(8);
                    } else {
                        if (arguments.isEmpty()) {
                            return fail(QStringLiteral("telemetry-query artwork --limit needs a positive integer"));
                        }
                        value = arguments.takeFirst();
                    }
                    bool ok = false;
                    const qint64 limitVal = value.toLongLong(&ok);
                    if (!ok || limitVal < 1 || limitVal > 500) {
                        return fail(QStringLiteral("telemetry-query artwork --limit must be 1 to 500"));
                    }
                    args["limit"] = static_cast<int64_t>(limitVal);
                } else if (opt == QLatin1String("--offset") || opt.startsWith(QLatin1String("--offset="))) {
                    QString value;
                    if (opt.startsWith(QLatin1String("--offset="))) {
                        value = opt.mid(9);
                    } else {
                        if (arguments.isEmpty()) {
                            return fail(QStringLiteral("telemetry-query artwork --offset needs a non-negative integer"));
                        }
                        value = arguments.takeFirst();
                    }
                    bool ok = false;
                    const qint64 offsetVal = value.toLongLong(&ok);
                    if (!ok || offsetVal < 0 || offsetVal > std::numeric_limits<int>::max()) {
                        return fail(QStringLiteral("telemetry-query artwork --offset needs a non-negative integer"));
                    }
                    args["offset"] = static_cast<int64_t>(offsetVal);
                } else if (opt == QLatin1String("--view") || opt.startsWith(QLatin1String("--view="))) {
                    QString value;
                    if (opt.startsWith(QLatin1String("--view="))) {
                        value = opt.mid(7);
                    } else {
                        if (arguments.isEmpty()) {
                            return fail(QStringLiteral("telemetry-query artwork --view needs a view name"));
                        }
                        value = arguments.takeFirst();
                    }
                    args["view"] = jsonqt::jstr(value.trimmed().toLower());
                } else {
                    return fail(QStringLiteral("unknown telemetry-query artwork option \"%1\"").arg(opt));
                }
            }
            command = QStringLiteral("debug-telemetry-explain-artwork");
        } else {
            return fail(QStringLiteral("telemetry-query subcommand must be status, enable, disable, or artwork"));
        }
    }

    const auto generation = StoreGeneration::process();
    if (const auto core = generation.selectedCore())
        args["store_generation"] = core->generationId().text();
    const std::string stateDirStd = AppPaths::stateDir(generation.profile(), true);
    const QString stateDir = QString::fromStdString(stateDirStd);
    const std::string encodedServerPath = IpcSocket::serverPath(stateDirStd);
    const QString serverPath = QString::fromStdString(encodedServerPath);
    const std::string_view serverPathView(encodedServerPath);
    const muzaiten::native::Deadline connectDeadline(connectTimeoutMs);
    muzaiten::native::UnixClientSocket socket;
    if (!socket.connect(serverPathView, connectTimeoutMs)) {
        muzaiten::native::UnixClientSocket owner;
        const bool starting = connectToDesktopOwner(owner, stateDir, connectDeadline, true).isEmpty();
        socket.close();
        if (!socket.connect(serverPathView, static_cast<int>(connectDeadline.remainingTimeMs()))) {
            if (!starting) return fail(QStringLiteral("cannot connect to %1 (is muzaiten running?)").arg(serverPath));
            const QString message = QStringLiteral("The desktop is starting. Wait for startup --wait runtime_ready.");
            if (!json) return fail(message);
            std::puts(muzaiten::native::dumpJsonSafe(Json{{"ok", false}, {"error", jsonqt::jstr(message)}}).c_str());
            return 1;
        }
    }

    const bool deferredRadioStart = command == QLatin1String("start-artist-radio")
        || command == QLatin1String("start-mix")
        || command == QLatin1String("start-taste-radio");
    if (deferredRadioStart && !args.contains("timeout_ms")) {
        args["timeout_ms"] = radioStartServerTimeoutMs;
    }

    int runtimePeerPidFd = -1;
    const auto closeRuntimePidFd = muzaiten::native::makeScopeGuard([&] {
        if (runtimePeerPidFd >= 0) ::close(runtimePeerPidFd);
    });
    if (command == QLatin1String("runtime-shutdown") && runtimeStopWait) {
        runtimePeerPidFd = openPeerPidFd(socket.fd());
    }

    const Json request{{"command", jsonqt::jstr(command)}, {"args", args}};
    const std::string encodedRequest = muzaiten::native::dumpJsonSafe(request) + '\n';

    const bool releaseRequest = command == QLatin1String("extensions-install") || command == QLatin1String("extensions-install-update")
        || command == QLatin1String("extensions-check-updates");
    const int waitTimeoutMs = releaseRequest ? 120000
        : (command == QLatin1String("runtime-shutdown") && runtimeStopWait) ? runtimeStopTimeoutMs
        : deferredRadioStart ? radioStartClientTimeoutMs : replyTimeoutMs;
    muzaiten::native::Deadline deadline(waitTimeoutMs);
    if (!socket.writeAll(encodedRequest, waitTimeoutMs)) {
        return fail(QStringLiteral("no reply from muzaiten"));
    }
    const auto replyLine = socket.readLine(64 * 1024 * 1024, static_cast<int>(deadline.remainingTimeMs()));
    if (!replyLine.has_value()) {
        return fail(QStringLiteral("no reply from muzaiten"));
    }

    const auto parsedResponse = muzaiten::native::parseJson(*replyLine);
    Json response = (parsedResponse && parsedResponse->is_object()) ? *parsedResponse : Json::object();
    if (command == QLatin1String("runtime-shutdown") && runtimeStopWait && jsonqt::boolField(response, "ok")) {
        socket.close();
        if (runtimePeerPidFd >= 0) {
            if (!waitPidFdExit(runtimePeerPidFd, deadline)) {
                return fail(QStringLiteral("timed out waiting for runtime process exit"));
            }
            response["exited"] = true;
        }
    }
    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(response).c_str());
        return jsonqt::boolField(response, "ok") ? 0 : 1;
    }
    if (!jsonqt::boolField(response, "ok")) {
        return fail(jsonqt::qstr(response, "error", QStringLiteral("unknown error")));
    }
    if (command == QLatin1String("extensions-log")) {
        for (const auto &line : jsonqt::fieldArray(response, "lines"))
            std::puts(qPrintable(jsonqt::qstrVal(line)));
        return 0;
    }
    if (command.startsWith(QStringLiteral("extensions-"))) {
        if (response.contains("extensions")) {
            const Json values = jsonqt::fieldArray(response, "extensions");
            for (const auto &extension : values) {
                const qint64 oldest = jsonqt::int64Field(extension, "oldest_unacked_ms");
                const qint64 age = oldest > 0 ? std::max<qint64>(0, nowEpochMs() - oldest) / 1000 : 0;
                const QStringList granted = jsonqt::qstrList(extension, "granted");
                std::printf("%s\t%s\tbacklog=%lld\toldest=%llds\tdiagnostics=%d\t%s\tgranted=%s\n",
                    qPrintable(jsonqt::qstr(extension, "id")),
                    qPrintable(jsonqt::qstr(extension, "state")),
                    static_cast<long long>(jsonqt::int64Field(extension, "outbox_backlog")),
                    static_cast<long long>(age), jsonqt::intField(extension, "diagnostic_count"),
                    qPrintable(jsonqt::qstr(extension, "last_error")),
                    qPrintable(granted.join(QLatin1Char(','))));
                const Json compatibility = jsonqt::fieldObject(extension, "compatibility");
                const QStringList missing = jsonqt::qstrList(compatibility, "missing");
                if (!missing.isEmpty()) std::printf("  missing: %s\n", qPrintable(missing.join(QStringLiteral(", "))));
                std::printf("  %s, %s\n", jsonqt::qstr(extension, "source") == QLatin1String("managed") ? "Managed" : "Locally managed",
                            qPrintable(jsonqt::qstr(extension, "trust")));
                if (!jsonqt::qstr(extension, "remote_version").isEmpty())
                    std::printf("  Update available: %s %s\n", qPrintable(jsonqt::qstr(extension, "remote_version")),
                                qPrintable(jsonqt::qstr(extension, "release_hold")));
                if (command != QLatin1String("extensions-status")) continue;
                std::printf("  Auto-update: %s\n", jsonqt::boolField(extension, "auto_update") ? "on" : "off");
                if (!jsonqt::qstr(extension, "auto_update_reason").isEmpty())
                    std::printf("  %s\n", qPrintable(jsonqt::qstr(extension, "auto_update_reason")));
                if (!jsonqt::qstr(extension, "failed_version").isEmpty())
                    std::printf("  Rolled back version: %s (%s)\n", qPrintable(jsonqt::qstr(extension, "failed_version")),
                                qPrintable(jsonqt::qstr(extension, "rollback_reason")));
                const auto pending = jsonqt::int64Field(extension, "credential_cleanup_pending");
                const auto unindexed = jsonqt::int64Field(extension, "credential_cleanup_unindexed");
                if (pending || unindexed)
                    std::printf("  credential cleanup pending: %lld slots, %lld unindexed connections\n",
                                static_cast<long long>(pending), static_cast<long long>(unindexed));
                const auto cleanupError = jsonqt::qstr(extension, "credential_cleanup_error");
                if (!cleanupError.isEmpty()) std::printf("  %s\n", qPrintable(cleanupError));
                if (jsonqt::boolField(extension, "update_available")) {
                    const Json *changed = jsonqt::findField(extension, "capabilities_changed");
                    const auto oldVersion = jsonqt::qstr(extension, "approved_version");
                    std::printf("  update: %s -> %s (capabilities %s)\n",
                        oldVersion.isEmpty() ? "unknown" : qPrintable(oldVersion),
                        qPrintable(jsonqt::qstr(extension, "version")),
                        (!changed || changed->is_null()) ? "unknown" : jsonqt::boolVal(*changed) ? "changed" : "unchanged");
                }
                for (const auto &status : jsonqt::fieldArray(extension, "readiness")) {
                    std::printf("  %s\t%s\t%s\t%s\n", qPrintable(jsonqt::qstr(status, "capability")),
                        qPrintable(jsonqt::qstr(status, "state")),
                        qPrintable(jsonqt::qstr(status, "connection")),
                        qPrintable(jsonqt::qstr(status, "reason")));
                }
                for (const auto &connection : jsonqt::fieldArray(extension, "connections")) {
                    const Json work = jsonqt::fieldObject(connection, "work");
                    const auto count = [&work](std::string_view key) {
                        const Json *field = jsonqt::findField(work, key);
                        return (field && field->is_number()) ? QString::number(jsonqt::int64Val(*field)) : QStringLiteral("unknown");
                    };
                    const Json *wake = jsonqt::findField(work, "next_wake_ms");
                    const auto state = jsonqt::boolField(connection, "retired") ? "retired"
                        : jsonqt::boolField(connection, "connected") ? "connected" : "disconnected";
                    std::printf("  connection=%s\tgeneration=%lld\t%s\tactive=%s\tpending=%s\tunknown=%s\tnext_wake_ms=%s\n",
                        qPrintable(jsonqt::qstr(connection, "connection")),
                        static_cast<long long>(jsonqt::int64Field(connection, "generation")), state,
                        qPrintable(count("active")), qPrintable(count("pending")),
                        qPrintable(count("unknown")), (wake && wake->is_number()) ? qPrintable(QString::number(jsonqt::int64Val(*wake))) : "none");
                }
            }
            const Json secrets = jsonqt::fieldObject(response, "secret_storage");
            if (command == QLatin1String("extensions-status") && !secrets.empty())
                std::printf("Credential storage: %s (%s)\n", qPrintable(jsonqt::qstr(secrets, "backend")),
                            qPrintable(jsonqt::qstr(secrets, "state")));
            if (values.empty()) std::printf("No extensions found\n");
            if (!jsonqt::boolField(response, "storage_ready"))
                std::printf("Report storage is not ready: %s\n", qPrintable(jsonqt::qstr(response, "storage_error")));
        } else if (response.contains("trust")) {
            std::printf("Installed %s %s (%s)\n", qPrintable(jsonqt::qstr(response, "id")),
                        qPrintable(jsonqt::qstr(response, "version")), qPrintable(jsonqt::qstr(response, "trust")));
            if (jsonqt::boolField(response, "review_required")) {
                const QStringList added = jsonqt::qstrList(response, "added_capabilities");
                std::printf("  Review required before activation: %s\n", qPrintable(added.join(QStringLiteral(", "))));
            }
        } else if (command == QLatin1String("extensions-invoke")) {
            std::printf("Action accepted: request %lld\n", static_cast<long long>(jsonqt::int64Field(response, "request")));
        } else std::printf("Extension change accepted\n");
        return 0;
    }
    if (command == QLatin1String("debug-telemetry-status") || command == QLatin1String("debug-telemetry-set")) {
        std::printf("enabled: %s\n", jsonqt::boolField(response, "enabled") ? "yes" : "no");
        std::printf("session_id: %s\n", qPrintable(jsonqt::qstr(response, "session_id")));
        std::printf("trace_path: %s\n", qPrintable(jsonqt::qstr(response, "trace_path")));
        std::printf("events_written: %lld\n",
                    static_cast<long long>(jsonqt::int64Field(response, "events_written")));
        std::printf("events_dropped: %lld\n",
                    static_cast<long long>(jsonqt::int64Field(response, "events_dropped")));
        std::printf("umber_clients_reporting: %d\n",
                    jsonqt::intField(response, "umber_clients_reporting"));
        return 0;
    }
    if (command == QLatin1String("debug-telemetry-explain-artwork")) {
        std::printf("session_id: %s  view: %s  tier: %d  inspected: %d  ready: %d  pending: %d  thumbhash_only: %d  fallback: %d\n",
                    qPrintable(jsonqt::qstr(response, "session_id")),
                    qPrintable(jsonqt::qstr(response, "view")),
                    jsonqt::intField(response, "requested_tier"),
                    jsonqt::intField(response, "total_inspected"),
                    jsonqt::intField(response, "ready_count"),
                    jsonqt::intField(response, "pending_count"),
                    jsonqt::intField(response, "thumbhash_only_count"),
                    jsonqt::intField(response, "fallback_count"));
        const Json rows = jsonqt::fieldArray(response, "rows");
        for (const auto &row : rows) {
            const int highestDiskTier = jsonqt::intField(row, "highest_disk_tier");
            const bool extSubjHit = jsonqt::boolField(row, "ext_subject_hit");
            const int extSubjTier = jsonqt::intField(row, "ext_subject_tier");
            const bool provisional = jsonqt::boolField(row, "ext_artwork_provisional");
            const QString subjUri = jsonqt::qstr(row, "ext_subject_uri");
            QStringList extras;
            if (highestDiskTier > 0) extras.append(QStringLiteral("disk=%1").arg(highestDiskTier));
            if (extSubjHit) extras.append(QStringLiteral("subj=%1").arg(extSubjTier));
            if (provisional) extras.append(QStringLiteral("provisional"));
            if (!subjUri.isEmpty()) extras.append(subjUri);
            std::printf("%4d\t%s\t%s\t%s\t%s%s%s\n",
                        jsonqt::intField(row, "index", -1),
                        qPrintable(jsonqt::qstr(row, "verdict")),
                        qPrintable(jsonqt::qstr(row, "reason_code")),
                        qPrintable(jsonqt::qstr(row, "title")),
                        qPrintable(jsonqt::qstr(row, "art_key")),
                        extras.isEmpty() ? "" : "\t",
                        qPrintable(extras.join(QLatin1Char(' '))));
        }
        return 0;
    }
    if (command == QLatin1String("runtime-info")) {
        std::printf("pid: %lld\n", static_cast<long long>(jsonqt::int64Field(response, "pid")));
        std::printf("mode: %s\n", jsonqt::boolField(response, "headless") ? "headless" : "desktop");
        std::printf("version: %s\n", qPrintable(jsonqt::qstr(response, "version")));
        std::printf("profile: %s\n", qPrintable(jsonqt::qstr(response, "profile")));
        const QString gen = jsonqt::qstr(response, "generation");
        if (!gen.isEmpty()) {
            std::printf("generation: %s\n", qPrintable(gen));
        }
        std::printf("incarnation: %lld\n", static_cast<long long>(jsonqt::int64Field(response, "incarnation")));
        std::printf("startup_complete: %s\n", jsonqt::boolField(response, "startup_complete") ? "yes" : "no");
        std::printf("runtime_socket: %s\n", qPrintable(jsonqt::qstr(response, "runtime_socket")));
        std::printf("connected_clients: %d\n", jsonqt::intField(response, "connected_clients"));
        std::printf("queue_total_count: %d\n", jsonqt::intField(response, "queue_total_count"));
        return 0;
    }
    if (command == QLatin1String("runtime-shutdown")) {
        const long long pid = static_cast<long long>(jsonqt::int64Field(response, "pid"));
        if (jsonqt::boolField(response, "drained")) {
            std::printf("runtime stopped (pid %lld, exit %d)\n", pid, jsonqt::intField(response, "exit_code"));
        } else {
            std::printf("runtime shutdown requested (pid %lld)\n", pid);
        }
        return 0;
    }
    if (command == QLatin1String("queue")) {
        const Json tracks = jsonqt::fieldArray(response, "tracks");
        const int current = jsonqt::intField(response, "index", -1);
        const int offset = jsonqt::intField(response, "offset", 0);
        const int totalCount = jsonqt::intField(response, "total_count", static_cast<int>(tracks.size()));
        const bool sliced = jsonqt::boolField(response, "sliced", false);
        for (size_t i = 0; i < tracks.size(); ++i) {
            const Json &track = tracks.at(i);
            const int row = jsonqt::intField(track, "index", offset + static_cast<int>(i));
            std::printf("%c %3d  %s\n", row == current ? '>' : ' ', row,
                        qPrintable(trackLine(track)));
        }
        if (tracks.empty()) {
            if (sliced && totalCount > 0) {
                std::printf("no queue rows in slice (%d total)\n", totalCount);
            } else {
                std::printf("queue is empty\n");
            }
        } else if (sliced) {
            const int endRow = offset + static_cast<int>(tracks.size()) - 1;
            std::printf("showing rows %d..%d of %d%s\n", offset, endRow, totalCount,
                        jsonqt::boolField(response, "has_more") ? " (more available)" : "");
        }
        return 0;
    }
    if (command == QLatin1String("scrobble-backfill")) {
        // "status" replies carry BackfillStatus fields directly (no "backfill"
        // key); "cancel" and the service starters reply with {"backfill": ...}.
        if (!response.contains("backfill")) {
            const QString service = jsonqt::qstr(response, "service");
            const bool running = jsonqt::boolField(response, "running");
            std::printf("service: %s\n", qPrintable(service.isEmpty() ? QStringLiteral("(none)") : service));
            std::printf("running: %s\n", running ? "yes" : "no");
            std::printf("processed: %s\n", qPrintable(QString::number(jsonqt::doubleField(response, "processed"), 'f', 0)));
            std::printf("stored: %s\n", qPrintable(QString::number(jsonqt::doubleField(response, "inserted"), 'f', 0)));
            const qint64 reachedTs = static_cast<qint64>(jsonqt::doubleField(response, "reachedTs"));
            if (reachedTs > 0) {
                std::printf("reached: %s\n", qPrintable(formatLocalIsoDateTime(reachedTs)));
            }
            const qint64 total = static_cast<qint64>(jsonqt::doubleField(response, "totalListens"));
            if (total > 0) {
                std::printf("total: %s\n", qPrintable(QString::number(total)));
            }
            const QString message = jsonqt::qstr(response, "message");
            if (!message.isEmpty()) {
                std::printf("message: %s\n", qPrintable(message));
            }
            return 0;
        }
        const QString service = jsonqt::qstr(response, "service");
        const QString state = jsonqt::qstr(response, "backfill", QStringLiteral("started"));
        if (service.isEmpty()) {
            std::printf("%s\n", qPrintable(state));
        } else {
            std::printf("%s: %s\n", qPrintable(service), qPrintable(state));
        }
        return 0;
    }
    if (command == QLatin1String("start-radio") || command == QLatin1String("start-artist-radio")
        || command == QLatin1String("stop-radio") || command == QLatin1String("start-taste-radio")) {
        std::printf("radio: %s\n", qPrintable(jsonqt::qstr(response, "radio")));
        return 0;
    }
    if (command == QLatin1String("start-mix")) {
        std::printf("mix: %s\n", qPrintable(jsonqt::qstr(response, "mix")));
        return 0;
    }
    if (command == QLatin1String("radio-reasons")) {
        printRadioReasons(response);
        return 0;
    }
    // Plain "status" replies carry the canonical track JSON at the top level,
    // while command replies wrap it under response["status"].
    Json statusObject = response;
    const Json nestedStatus = jsonqt::fieldObject(response, "status");
    if (jsonqt::fieldValue(nestedStatus, "playback").is_object()
        || jsonqt::fieldValue(nestedStatus, "track").is_object()) {
        statusObject = nestedStatus;
    }
    printStatus(statusObject);
    return 0;
} catch (const StartupStorage::Failure &failure) {
    return fail(failure.report.summary());
} catch (const StoreGeneration::Refusal &refusal) {
    const QString reason = QString::fromUtf8(refusal.what());
    return fail(refusal.path.empty() ? reason : QStringLiteral("%1 (%2)").arg(reason, QString::fromStdString(refusal.path)));
}
