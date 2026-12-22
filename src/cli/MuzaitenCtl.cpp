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
#include "db/SqlUtil.h"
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
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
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

void printStatus(const QJsonObject &status)
{
    // Canonical track JSON: the player state lives under "playback", the tags
    // under "track", and ratings under "library".
    const QJsonObject playback = status.value(QStringLiteral("playback")).toObject();
    const QJsonObject track = status.value(QStringLiteral("track")).toObject();
    const QJsonObject library = status.value(QStringLiteral("library")).toObject();
    const QString title = track.value(QStringLiteral("title")).toString();
    const QString artist = track.value(QStringLiteral("artist")).toString();
    const QString album = track.value(QStringLiteral("album")).toString();

    const QString errorCode = playback.value(QStringLiteral("error_code")).toString();
    const QString errorText = playback.value(QStringLiteral("error")).toString();
    const auto printErrorLine = [&]() {
        if (errorCode.isEmpty() && errorText.isEmpty()) return;
        if (!errorText.isEmpty() && !errorCode.isEmpty() && errorText != errorCode) {
            std::printf("error: %s (%s)\n", qPrintable(errorText), qPrintable(errorCode));
        } else {
            std::printf("error: %s\n", qPrintable(!errorText.isEmpty() ? errorText : errorCode));
        }
    };

    if (title.isEmpty() && artist.isEmpty()) {
        std::printf("%s\n", qPrintable(playback.value(QStringLiteral("state")).toString(QStringLiteral("stopped"))));
        printErrorLine();
        return;
    }
    std::printf("%s: %s - %s%s\n",
                qPrintable(playback.value(QStringLiteral("state")).toString()),
                qPrintable(artist.isEmpty() ? QStringLiteral("?") : artist),
                qPrintable(title),
                qPrintable(album.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(album)));
    std::printf("%s/%s  vol %d%%  rating %s\n",
                qPrintable(formatSeconds(playback.value(QStringLiteral("elapsed")).toDouble())),
                qPrintable(formatSeconds(playback.value(QStringLiteral("duration")).toDouble())),
                static_cast<int>(playback.value(QStringLiteral("volume")).toDouble()),
                qPrintable(starsText(library.value(QStringLiteral("effective_rating")).toInt(-1))));

    // Tech/quality line, when the scanned audio props are available (muzaiten
    // populates them; plain MPRIS sources leave them out).
    const QJsonObject audio = status.value(QStringLiteral("audio")).toObject();
    const QString codec = audio.value(QStringLiteral("codec")).toString();
    const int bitDepth = audio.value(QStringLiteral("bit_depth")).toInt();
    const int bitrate = audio.value(QStringLiteral("bitrate_kbps")).toInt();
    QStringList quality;
    if (!audio.value(QStringLiteral("verified")).toBool(true))
        quality << QStringLiteral("Quality unverified");
    if (!codec.isEmpty()) {
        quality << codec;
    }
    QString rateDepth = formatSampleRate(audio.value(QStringLiteral("sample_rate_hz")).toInt());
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
    const QJsonObject output = status.value(QStringLiteral("output")).toObject();
    const QString route = output.value(QStringLiteral("route")).toString();
    QString preferred = output.value(QStringLiteral("preferred_label")).toString();
    if (preferred.isEmpty()) {
        preferred = output.value(QStringLiteral("preferred")).toString();
    }
    if (route == QStringLiteral("waiting")) {
        std::printf("output: waiting for %s\n", qPrintable(preferred));
    } else if (route == QStringLiteral("fallback")) {
        std::printf("output: %s missing, playing through the system output\n", qPrintable(preferred));
    } else if (route == QStringLiteral("unsupported")) {
        std::printf("output: %s cannot use the chosen output\n",
                    qPrintable(output.value(QStringLiteral("transport")).toString()));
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

QString trackLine(const QJsonObject &track)
{
    const QString artist = track.value(QStringLiteral("artist")).toString();
    const QString album = track.value(QStringLiteral("album")).toString();
    QString line = QStringLiteral("%1 - %2").arg(artist.isEmpty() ? QStringLiteral("?") : artist,
                                                 track.value(QStringLiteral("title")).toString());
    if (!album.isEmpty()) {
        line += QStringLiteral(" [%1]").arg(album);
    }
    const double duration = track.value(QStringLiteral("duration")).toDouble();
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
QString tsvField(const QString &value)
{
    QString v = value;
    v.replace(QLatin1Char('\t'), QLatin1Char(' '));
    v.replace(QLatin1Char('\n'), QLatin1Char(' '));
    return v;
}

QString searchHumanLine(const Search::SearchRecord &r)
{
    const QString artist = r.artistName.isEmpty() ? QStringLiteral("?") : r.artistName;
    QString line = QStringLiteral("%1 - %2").arg(artist, r.title);
    if (!r.albumTitle.isEmpty()) {
        line += QStringLiteral(" [%1]").arg(r.albumTitle);
    }
    if (!r.date.isEmpty()) {
        line += QStringLiteral(" (%1)").arg(r.date);
    }
    if (r.durationMs > 0) {
        line += QStringLiteral("  %1").arg(formatSeconds(static_cast<double>(r.durationMs) / 1000.0));
    }
    return line;
}

QString featuresDbPath()
{
    return StoreGeneration::process().features();
}

QJsonObject featureStatusJson(const QString &path, bool found, bool open, const FeatureStore::Status &status,
                              int schemaVersion, const QString &message = {})
{
    QJsonObject object{
        {QStringLiteral("path"), path},
        {QStringLiteral("found"), found},
        {QStringLiteral("open"), open},
        {QStringLiteral("files"), static_cast<double>(status.files)},
        {QStringLiteral("ok"), static_cast<double>(status.ok)},
        {QStringLiteral("failed"), static_cast<double>(status.failed)},
        {QStringLiteral("groups"), static_cast<double>(status.groups)},
        {QStringLiteral("featured"), static_cast<double>(status.featured)},
        {QStringLiteral("featured_fresh"), static_cast<double>(status.featuredFresh)},
        {QStringLiteral("featured_stale"), static_cast<double>(status.featuredStale)},
        {QStringLiteral("dsp_version"), status.dspVersion},
        {QStringLiteral("expected_dsp_version"), status.expectedDspVersion},
        {QStringLiteral("embedded_groups"), static_cast<double>(status.embeddedGroups)},
        {QStringLiteral("embedding_model"), status.embeddingModel},
        {QStringLiteral("embedding_version"), status.embeddingVersion},
        {QStringLiteral("neighbor_rows"), static_cast<double>(status.neighborRows)},
    };
    if (schemaVersion > 0) {
        object.insert(QStringLiteral("schema_version"), schemaVersion);
    }
    if (!message.isEmpty()) {
        object.insert(QStringLiteral("message"), message);
    }
    return object;
}

QStringList mediaTagsForPath(const Database &db, const QString &path)
{
    QStringList media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (auto it = metadata.tags.cbegin(); it != metadata.tags.cend(); ++it) {
        if (it.key().compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) {
            media.append(it.value());
        }
    }
    return media;
}

QualityRank::Copy qualityCopyForTrack(const Track &track, const QStringList &mediaTags)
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
    QStringList mediaTags;
    int qualityScore = 0;
    bool pinned = false;
};

QVector<DuplicateMember> duplicateMembers(Database &db, const FeatureStore &features,
                                          qint64 groupId, const QString &pinnedPath,
                                          const SelectedRadioLibrary::Files *selected = nullptr,
                                          const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    QVector<DuplicateMember> members;
    const QStringList paths = features.pathsInGroup(groupId);
    members.reserve(paths.size());
    for (const QString &path : paths) {
        Track track;
        QStringList mediaTags;
        if (snapshot && snapshot->snapshot && !snapshot->hasBridged) {
            const QByteArray utf8 = path.toUtf8();
            const auto idx = snapshot->snapshot->findFirstTrackByPath(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
            if (!idx) continue;
            track = snapshot->snapshot->materializeRadioTrack(*idx, snapshot->delta.get());
            mediaTags = snapshot->snapshot->trackMediaTags(*idx);
        } else if (selected) {
            const auto file = selected->constFind(path);
            if (file == selected->cend()) continue;
            track = file->track;
            mediaTags = file->media;
        } else {
            track = db.trackForPath(path);
            if (track.path.isEmpty()) continue;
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

QJsonObject duplicateMemberJson(const DuplicateMember &member)
{
    return QJsonObject{
        {QStringLiteral("path"), member.track.path},
        {QStringLiteral("codec"), member.track.codec},
        {QStringLiteral("bit_depth"), member.track.bitDepth},
        {QStringLiteral("sample_rate_hz"), member.track.sampleRateHz},
        {QStringLiteral("bitrate_kbps"), member.track.bitrateKbps},
        {QStringLiteral("quality_score"), member.qualityScore},
        {QStringLiteral("pinned"), member.pinned},
        {QStringLiteral("media"), QJsonArray::fromStringList(member.mediaTags)},
    };
}

struct SemanticSearchResult {
    qint64 groupId = -1;
    double score = 0.0;
    DuplicateMember member;
};

DuplicateMember bestCopyForGroup(Database &db, const FeatureStore &features,
                                 qint64 groupId, const QString &pinnedPath,
                                 const SelectedRadioLibrary::Files *files,
                                 const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    const QVector<DuplicateMember> members = duplicateMembers(db, features, groupId, pinnedPath, files, snapshot);
    if (members.isEmpty()) {
        return {};
    }

    QVector<QualityRank::Copy> copies;
    copies.reserve(members.size());
    for (const DuplicateMember &member : members) {
        copies.push_back(qualityCopyForTrack(member.track, member.mediaTags));
    }
    const QString bestPath = QualityRank::bestPath(copies, pinnedPath);
    for (const DuplicateMember &member : members) {
        if (member.track.path == bestPath) {
            return member;
        }
    }
    return members.first();
}

QVector<SemanticSearchResult> rankSemanticMatches(const QVector<float> &queryVector,
                                                  FeatureStore &features,
                                                  Database &db,
                                                  int limit,
                                                  QString *error,
                                                  const CoreStore *core,
                                                  const SelectedRadioLibrary::Files &files,
                                                  const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    const int maxCandidates = static_cast<int>(std::max<qsizetype>(static_cast<qsizetype>(limit) * 20, 500));
    qsizetype embeddingCount = 0;
    const auto ranked = features.rankSemantic(queryVector, maxCandidates, &embeddingCount);
    if (embeddingCount == 0) {
        if (error != nullptr) {
            *error = QStringLiteral("features.sqlite has no active embeddings; run muzaiten features refresh --semantic");
        }
        return {};
    }
    if (ranked.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("features.sqlite has no embeddings matching query dimension %1")
                         .arg(queryVector.size());
        }
        return {};
    }

    const bool useSnapshot = core != nullptr && snapshot != nullptr && snapshot->snapshot != nullptr && !snapshot->hasBridged;
    const QHash<qint64, QString> pins = core ? QHash<qint64, QString>{} : db.contentGroupPins();
    QVector<SemanticSearchResult> results;
    results.reserve(std::min(static_cast<qsizetype>(limit), ranked.size()));
    for (const auto &match : ranked) {
        QString pin = pins.value(match.groupId);
        if (core) {
            for (const auto &path : features.pathsInGroup(match.groupId)) {
                bool pinned = false;
                if (useSnapshot) {
                    const QByteArray utf8 = path.toUtf8();
                    if (const auto idx = snapshot->snapshot->findFirstTrackByPath(
                            std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())))) {
                        bool never = false, noLearn = false;
                        snapshot->snapshot->resolveRadioFlags(*idx, snapshot->delta.get(), never, noLearn, pinned);
                    }
                } else {
                    const auto it = files.constFind(path);
                    pinned = (it != files.cend() && it->contentPin);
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
        if (member.track.path.isEmpty()) {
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

QJsonObject semanticResultJson(const SemanticSearchResult &result)
{
    QJsonObject object = duplicateMemberJson(result.member);
    object.insert(QStringLiteral("content_group_id"), static_cast<double>(result.groupId));
    object.insert(QStringLiteral("score"), result.score);
    object.insert(QStringLiteral("title"), result.member.track.title);
    object.insert(QStringLiteral("artist"), result.member.track.artistName);
    object.insert(QStringLiteral("album_artist"), result.member.track.albumArtistName);
    object.insert(QStringLiteral("album"), result.member.track.albumTitle);
    object.insert(QStringLiteral("date"), result.member.track.date);
    object.insert(QStringLiteral("duration"), std::round(static_cast<double>(result.member.track.durationMs) / 10.0) / 100.0);
    object.insert(QStringLiteral("rating"), result.member.track.rating0To100);
    return object;
}

QString qualitySummary(const DuplicateMember &member)
{
    QStringList parts;
    if (!member.track.codec.isEmpty()) {
        parts << member.track.codec;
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
    if (!member.mediaTags.isEmpty()) {
        parts << QStringLiteral("MEDIA=%1").arg(member.mediaTags.join(QLatin1Char('|')));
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

QJsonArray genreRowsToJson(const QVector<GenreCuration::ReportRow> &rows)
{
    QJsonArray array;
    for (const GenreCuration::ReportRow &row : rows) {
        QJsonArray samples;
        for (const QString &artist : row.sampleArtists) {
            samples.append(artist);
        }
        QJsonArray flags;
        for (const QString &flag : row.flags) {
            flags.append(flag);
        }
        array.append(QJsonObject{
            {QStringLiteral("genre"), row.genre},
            {QStringLiteral("df"), row.df},
            {QStringLiteral("idf"), row.idf},
            {QStringLiteral("canonical"), row.canonical},
            {QStringLiteral("status"), row.status},
            {QStringLiteral("sample_artists"), samples},
            {QStringLiteral("flags"), flags},
        });
    }
    return array;
}

void printGenreReportTable(const QVector<GenreCuration::ReportRow> &rows, int taggedTrackTotal)
{
    int genreWidth = 5;
    int canonicalWidth = 9;
    int sampleWidth = 14;
    for (const GenreCuration::ReportRow &row : rows) {
        genreWidth = std::max(genreWidth, static_cast<int>(row.genre.size()));
        canonicalWidth = std::max(canonicalWidth, static_cast<int>(row.canonical.size()));
        sampleWidth = std::max(sampleWidth, static_cast<int>(row.sampleArtists.join(QStringLiteral(", ")).size()));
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
                   .arg(row.genre, -genreWidth)
                   .arg(row.df, 6)
                   .arg(QString::number(row.idf, 'f', 3), 6)
                   .arg(row.canonical, -canonicalWidth)
                   .arg(row.status, -8)
                   .arg(row.sampleArtists.join(QStringLiteral(", ")), -sampleWidth)
                   .arg(row.flags.join(QLatin1Char(',')));
    }
    out << "genre-report: end, " << rows.size() << " genres, " << taggedTrackTotal << " tagged tracks\n";
}

void printGenreReportTsv(const QVector<GenreCuration::ReportRow> &rows, int taggedTrackTotal)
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
            << tsvField(row.sampleArtists.join(QStringLiteral(", "))) << '\t'
            << tsvField(row.flags.join(QLatin1Char(','))) << '\n';
    }
    out << "# end\tvocabulary_size\t" << rows.size() << "\ttagged_track_total\t" << taggedTrackTotal << '\n';
}

void printRadioReasons(const QJsonObject &response)
{
    muzaiten::core::ConsoleWriter out(stdout);

    if (!response.value(QStringLiteral("active")).toBool()) {
        out << "radio: inactive\n";
        return;
    }

    const QString kind = response.value(QStringLiteral("kind")).toString(QStringLiteral("radio"));
    const QJsonArray picks = response.value(QStringLiteral("picks")).toArray();
    out << "radio: " << (kind.isEmpty() ? QStringLiteral("active") : kind)
        << " (" << picks.size() << " explained picks)\n";
    for (qsizetype i = 0; i < picks.size(); ++i) {
        const QJsonObject pick = picks.at(i).toObject();
        const QString path = pick.value(QStringLiteral("path")).toString();
        const QString artist = pick.value(QStringLiteral("artist")).toString();
        const QString title = pick.value(QStringLiteral("title")).toString();
        QString label = path;
        if (!artist.isEmpty() || !title.isEmpty()) {
            label = QStringLiteral("%1 - %2").arg(artist.isEmpty() ? QStringLiteral("?") : artist,
                                                  title.isEmpty() ? QStringLiteral("?") : title);
        }
        out << QStringLiteral("%1. %2\n").arg(static_cast<int>(i + 1), 3).arg(label);
        if (label != path && !path.isEmpty()) {
            out << "    " << path << '\n';
        }
        const QString sentence = pick.value(QStringLiteral("sentence")).toString();
        if (!sentence.isEmpty()) {
            out << "    " << sentence << '\n';
        }
        const QString breakdown = pick.value(QStringLiteral("breakdown")).toString();
        if (!breakdown.isEmpty()) {
            out << "    " << breakdown << '\n';
        }
    }
}

constexpr const char kRadioScoringWeightsKey[] = "radio.scoringWeights";

QJsonObject jsonObjectFromBytes(const QByteArray &json)
{
    return QJsonDocument::fromJson(json).object();
}

QString prettyJson(const QByteArray &json)
{
    const QJsonDocument document = QJsonDocument::fromJson(json);
    return QString::fromUtf8(document.toJson(QJsonDocument::Indented)).trimmed();
}

bool parseWeightsForCli(const QByteArray &json, TrackScorer::Weights *weights, QString *error)
{
    QString parseError;
    const TrackScorer::Weights parsed = TrackScorer::weightsFromJson(json, &parseError);
    if (!parseError.isEmpty()) {
        if (error != nullptr) {
            *error = parseError;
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

    QByteArray legacyWeights;
    const QString libraryPath = generation.library().path();
    if (pathExists(libraryPath)) {
        Database db(QStringLiteral("muzaiten-radio-profiles-%1")
                        .arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
        if (!(generation.selectedCore() ? db.openReadOnly(libraryPath) : db.open(libraryPath))) {
            return false;
        }
        legacyWeights = db.setting(QString::fromLatin1(kRadioScoringWeightsKey)).toUtf8();
    }
    return profiles->load(legacyWeights);
}

bool loadRadioProfilesForExchange(const StoreGeneration &generation, RadioProfileStore *profiles)
{
    if (pathExists(RadioProfileStore::storagePath())) {
        return profiles->load();
    }
    QByteArray legacyWeights;
    const QString libraryPath = generation.library().path();
    if (pathExists(libraryPath)) {
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(libraryPath), opts);
        if (!opened) {
            return false;
        }
        if (auto stmt = opened->prepare("SELECT value FROM app_settings WHERE key = ?;")) {
            stmt->bind(1, std::string_view(kRadioScoringWeightsKey));
            if (auto row = stmt->step(); row && *row) {
                legacyWeights = SqlUtil::columnString(*stmt, 0).toUtf8();
            }
        }
    }
    return profiles->load(legacyWeights, false);
}

QByteArray activeWeightsJson(const RadioProfileStore &profiles)
{
    return TrackScorer::weightsToJson(profiles.activeProfile().weights);
}

QJsonObject weightsDiffJson(const QByteArray &activeJson, const QByteArray &suggestedJson)
{
    const QJsonObject active = jsonObjectFromBytes(activeJson);
    const QJsonObject suggested = jsonObjectFromBytes(suggestedJson);
    QStringList keys = active.keys();
    for (const QString &key : suggested.keys()) {
        if (!keys.contains(key)) {
            keys.push_back(key);
        }
    }
    keys.sort(Qt::CaseInsensitive);

    QJsonObject diff;
    for (const QString &key : keys) {
        const QJsonValue activeValue = active.value(key);
        const QJsonValue suggestedValue = suggested.value(key);
        const bool bothNumeric = activeValue.isDouble() && suggestedValue.isDouble();
        const bool changed = bothNumeric
            ? std::abs(activeValue.toDouble() - suggestedValue.toDouble()) > 0.000001
            : activeValue != suggestedValue;
        if (changed) {
            diff.insert(key, QJsonObject{
                {QStringLiteral("active"), activeValue},
                {QStringLiteral("suggested"), suggestedValue},
            });
        }
    }
    return diff;
}

QJsonObject componentResultJson(const WeightLearner::ComponentResult &row,
                                const TrackScorer::Weights &activeWeights)
{
    double activeWeight = 0.0;
    WeightLearner::componentWeight(activeWeights, row.componentName, &activeWeight);
    return QJsonObject{
        {QStringLiteral("component"), row.componentName},
        {QStringLiteral("weight_key"), row.weightKey},
        {QStringLiteral("coefficient"), row.coefficient},
        {QStringLiteral("multiplier"), row.multiplier},
        {QStringLiteral("default_weight"), row.defaultWeight},
        {QStringLiteral("active_weight"), activeWeight},
        {QStringLiteral("suggested_weight"), row.suggestedWeight},
        {QStringLiteral("non_zero_samples"), row.nonZeroSamples},
    };
}

QJsonArray componentResultsJson(const QVector<WeightLearner::ComponentResult> &components,
                                const TrackScorer::Weights &activeWeights)
{
    QJsonArray array;
    for (const WeightLearner::ComponentResult &row : components) {
        array.append(componentResultJson(row, activeWeights));
    }
    return array;
}

void printRadioLearnPlain(const WeightLearner::Result &learned,
                          const TrackScorer::Weights &activeWeights,
                          const QByteArray &activeJson,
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
                   .arg(row.componentName, -14)
                   .arg(QString::number(row.multiplier, 'f', 3), 10)
                   .arg(QString::number(row.defaultWeight, 'f', 3), 8)
                   .arg(QString::number(activeWeight, 'f', 3), 8)
                   .arg(QString::number(row.suggestedWeight, 'f', 3), 9)
                   .arg(row.nonZeroSamples, 7);
    }

    out << "suggested weights:\n" << prettyJson(learned.suggestedWeightsJson) << '\n';
    const QJsonObject diff = weightsDiffJson(activeJson, learned.suggestedWeightsJson);
    out << "diff vs active:\n";
    if (diff.isEmpty()) {
        out << "  (none)\n";
    } else {
        for (auto it = diff.constBegin(); it != diff.constEnd(); ++it) {
            const QJsonObject row = it.value().toObject();
            out << "  " << it.key() << ": "
                << QString::number(row.value(QStringLiteral("active")).toDouble(), 'f', 6)
                << " -> "
                << QString::number(row.value(QStringLiteral("suggested")).toDouble(), 'f', 6)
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
    if (!selected && !pathExists(history.path())) {
        return fail(QStringLiteral("history database not found at %1").arg(history.path()));
    }

    RadioProfileStore profiles;
    if (!loadRadioProfiles(generation, &profiles)) {
        return fail(QStringLiteral("could not load radio profiles"));
    }
    const QByteArray activeJson = activeWeightsJson(profiles);
    QString activeError;
    const TrackScorer::Weights activeWeights = TrackScorer::weightsFromJson(activeJson, &activeError);
    if (!activeError.isEmpty()) {
        return fail(activeError);
    }

    WeightLearnerData::LoadResult load;
    if (selected) {
        const auto snapshot = HistoryStore::open(*selected);
        if (!snapshot) return fail(QString::fromStdString(snapshot.error().detail));
        load = WeightLearnerData::loadSamples(*snapshot);
    } else {
        load = WeightLearnerData::loadSamplesFromFile(history);
    }
    if (!load.error.isEmpty()) {
        return fail(load.error);
    }

    WeightLearner::Options options;
    options.minSamples = minSamples;
    options.minPositiveLabels = minSamples == 200 ? 20 : std::max(1, minSamples / 10);
    const WeightLearner::Result learned = WeightLearner::learn(load.samples, options);
    if (!learned.ok) {
        return fail(learned.error);
    }

    QString profileName;
    if (!dryRun) {
        profileName = QStringLiteral("learned-%1").arg(currentLocalDateCompact());
        RadioProfile learnedProfile = profiles.activeProfile();
        learnedProfile.weights = learned.suggestedWeights;
        learnedProfile.origin = RadioProfile::Origin::Learned;
        if (!profiles.saveProfile(profileName, learnedProfile) || !profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
    }

    if (json) {
        muzaiten::core::ConsoleWriter out(stdout);
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("dry_run"), dryRun},
            {QStringLiteral("profile"), profileName.isEmpty() ? QJsonValue(QJsonValue::Null)
                                                              : QJsonValue(profileName)},
            {QStringLiteral("sample_count"), learned.sampleCount},
            {QStringLiteral("positive_labels"), learned.positiveLabels},
            {QStringLiteral("play_samples"), load.playSamples},
            {QStringLiteral("removal_samples"), load.removalSamples},
            {QStringLiteral("removal_weight"), WeightLearnerData::kRemovalWeight},
            {QStringLiteral("min_samples"), options.minSamples},
            {QStringLiteral("min_positive_labels"), options.minPositiveLabels},
            {QStringLiteral("join_window_seconds"), WeightLearnerData::kJoinWindowSecs},
            {QStringLiteral("skipped_invalid_weights"), load.skippedInvalidWeights},
            {QStringLiteral("skipped_no_signals"), load.skippedNoSignals},
            {QStringLiteral("components"), componentResultsJson(learned.components, activeWeights)},
            {QStringLiteral("active"), jsonObjectFromBytes(activeJson)},
            {QStringLiteral("suggested"), jsonObjectFromBytes(learned.suggestedWeightsJson)},
            {QStringLiteral("diff"), weightsDiffJson(activeJson, learned.suggestedWeightsJson)},
        }).toJson(QJsonDocument::Compact)) << '\n';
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
    QString error;
    if (verb == QLatin1String("list") || verb == QLatin1String("remove")) {
        if (verb == QLatin1String("remove")) {
            if (arguments.size() != 1) return fail(QStringLiteral("radio-taste remove needs one seed name."));
            StoreGeneration::process();
            if (!TasteProfiles::remove(arguments.first(), &error)) {
                return fail(error.isEmpty() ? QStringLiteral("radio-taste remove needs one seed name.") : error);
            }
            return 0;
        }
        if (!arguments.isEmpty()) {
            return fail(QStringLiteral("radio-taste list takes no arguments."));
        }
        StoreGeneration::process();
        QMap<QString, TasteProfile> profiles;
        if (!TasteProfiles::load(&profiles, &error)) {
            return fail(error);
        }
        muzaiten::core::ConsoleWriter out(stdout);
        for (auto it = profiles.begin(); it != profiles.end(); ++it) {
            out << it.key() << '\n';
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
    if (files.size() != 1 || files.first().isEmpty() || (!exporting && !TasteProfiles::validName(name))) {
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
            return fail(error);
        }
    } else {
        StoreGeneration::process();
        if (!TasteProfiles::read(files.first(), &profile, &error)) return fail(error);
    }
    QByteArray preview;
    if (!TasteProfiles::encode(profile, &preview, &error)) {
        return fail(error);
    }
    muzaiten::core::ConsoleWriter out(stdout);
    out << QString::fromUtf8(preview);
    out.flush();
    muzaiten::core::ConsoleWriter diagnostics(stderr);
    diagnostics << TasteProfiles::contentsDescription() << '\n';
    diagnostics.flush();
    if (exporting) {
        if (!dryRun && !TasteProfiles::write(files.first(), preview, replace, &error)) {
            return fail(error);
        }
    } else if (!TasteProfiles::importProfile(name, profile, replace, dryRun, &error)) {
        return fail(error);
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
    QString error;
    if (!exporting && !RadioProfileExchange::read(files.first(), &profile, &error)) {
        return fail(error);
    }
    const auto generation = StoreGeneration::process();
    const QString stateDir = AppPaths::stateDir(generation.profile(), true);
    muzaiten::native::LockFile instanceLock(std::filesystem::path(IpcSocket::lockPath(stateDir).toStdString()));
    if (!exporting && !dryRun) {
        if (!muzaiten::native::ensureDir(std::filesystem::path(stateDir.toStdString()))) {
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
            profileName = profiles.activeProfileName();
        }
        const auto it = std::find_if(profiles.profiles().cbegin(), profiles.profiles().cend(),
                                    [&profileName](const RadioProfile &entry) { return entry.name == profileName; });
        if (it == profiles.profiles().cend()) {
            return fail(QStringLiteral("radio-weights profile not found: %1").arg(profileName));
        }
        profile = *it;
        if (!RadioProfileExchange::write(files.first(), profile, allowLearned, replace, &error)) {
            return fail(error);
        }
    } else {
        exists = std::any_of(profiles.profiles().cbegin(), profiles.profiles().cend(),
                             [&profile](const RadioProfile &entry) { return entry.name == profile.name; });
        if (!profiles.importProfile(profile, replace, dryRun, &error)) {
            return fail(error);
        }
    }
    QByteArray preview;
    RadioProfileExchange::encode(profile, true, &preview, &error);
    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("action"), verb},
            {QStringLiteral("dry_run"), dryRun},
            {QStringLiteral("requires_replace"), !exporting && exists},
            {QStringLiteral("contents"), RadioProfileExchange::contentsDescription()},
            {QStringLiteral("profile"), QJsonDocument::fromJson(preview).object()},
        }).toJson(QJsonDocument::Compact)) << '\n';
    } else {
        out << "radio-weights: " << (exporting ? "exported " : dryRun ? "preview " : "imported ")
            << profile.name << '\n' << RadioProfileExchange::contentsDescription() << '\n';
        out << QString::fromUtf8(preview);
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
        const QByteArray active = activeWeightsJson(profiles);
        if (json) {
            out << QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("profile"), profiles.activeProfileName()},
                {QStringLiteral("active"), jsonObjectFromBytes(active)},
                {QStringLiteral("effective"), jsonObjectFromBytes(active)},
            }).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            out << "active profile: " << profiles.activeProfileName() << '\n';
            out << "weights:\n" << prettyJson(active) << '\n';
        }
        return 0;
    }

    if (verb == QLatin1String("list")) {
        if (json) {
            QJsonArray array;
            for (const RadioProfile &profile : profiles.profiles()) {
                array.append(QJsonObject{
                    {QStringLiteral("name"), profile.name},
                    {QStringLiteral("weights"), jsonObjectFromBytes(TrackScorer::weightsToJson(profile.weights))},
                    {QStringLiteral("updated_at"), profile.modifiedAtUtc},
                    {QStringLiteral("active"), profile.name == profiles.activeProfileName()},
                });
            }
            out << QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            for (const RadioProfile &profile : profiles.profiles()) {
                out << (profile.name == profiles.activeProfileName() ? "* " : "  ")
                    << profile.name << '\t' << profile.modifiedAtUtc << '\n';
            }
        }
        return 0;
    }

    if (verb == QLatin1String("set")) {
        const QByteArray raw = arguments.first().toUtf8();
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
        const QByteArray compact = TrackScorer::weightsToJson(weights);
        if (json) {
            out << QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("action"), QStringLiteral("set")},
                {QStringLiteral("active"), jsonObjectFromBytes(compact)},
                {QStringLiteral("effective"), jsonObjectFromBytes(TrackScorer::weightsToJson(weights))},
                {QStringLiteral("takes_effect"), QStringLiteral("next application launch")},
            }).toJson(QJsonDocument::Compact)) << '\n';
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
        const QByteArray snapshot = activeWeightsJson(profiles);
        if (!profiles.saveProfile(profileName, profiles.activeProfile()) || !profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
        if (json) {
            out << QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("action"), QStringLiteral("save")},
                {QStringLiteral("name"), profileName},
                {QStringLiteral("weights"), jsonObjectFromBytes(snapshot)},
            }).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            out << "radio-weights: saved profile " << profileName << '\n';
        }
        return 0;
    }

    if (verb == QLatin1String("apply")) {
        if (!profiles.setActiveProfileName(profileName)) {
            return fail(QStringLiteral("radio-weights profile not found: %1").arg(profileName));
        }
        if (!profiles.save()) {
            return fail(QStringLiteral("could not save radio profile"));
        }
        if (json) {
            out << QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("action"), QStringLiteral("apply")},
                {QStringLiteral("name"), profileName},
                {QStringLiteral("active"), jsonObjectFromBytes(activeWeightsJson(profiles))},
                {QStringLiteral("takes_effect"), QStringLiteral("next application launch")},
            }).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            out << "radio-weights: selected profile " << profileName
                << "; takes effect on next application launch\n";
        }
        return 0;
    }

    if (profileName == QLatin1String("Default")) {
        return fail(QStringLiteral("radio-weights cannot remove the Default profile"));
    }
    if (!profiles.deleteProfile(profileName)) {
        return fail(QStringLiteral("radio-weights profile not found: %1").arg(profileName));
    }
    if (!profiles.save()) {
        return fail(QStringLiteral("could not save radio profile"));
    }
    if (json) {
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("action"), QStringLiteral("remove")},
            {QStringLiteral("name"), profileName},
        }).toJson(QJsonDocument::Compact)) << '\n';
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
    const QString artist = oneLine(r.artistName.isEmpty() ? QStringLiteral("Unknown Artist") : r.artistName);
    const QString album  = oneLine(r.albumTitle.isEmpty() ? QStringLiteral("Unknown Album") : r.albumTitle);
    const QString title  = oneLine(r.title.isEmpty() ? r.filename : r.title);
    const QString path   = oneLine(r.path);

    // ♪ and ▸ render one column wide, 💿 and 📁 two — so the narrow ones get an
    // extra space to align the text column across all rows (cf. ndl's
    // align_prefixes). The dim reading line is indented to match.
    QString block = path + QLatin1Char('\n');                                 // line 1: hidden, for actions
    block += QStringLiteral("\033[36m♪  %1\033[0m\n").arg(artist);            // cyan
    block += QStringLiteral("\033[33m💿 %1\033[0m").arg(album);               // yellow
    if (!r.date.isEmpty()) {
        block += QStringLiteral(" \033[90m(%1)\033[0m").arg(oneLine(r.date));
    }
    block += QLatin1Char('\n');
    block += QStringLiteral("\033[32m▸  %1\033[0m").arg(title);               // green
    if (r.durationMs > 0) {
        block += QStringLiteral(" \033[90m[%1]\033[0m").arg(formatSeconds(static_cast<double>(r.durationMs) / 1000.0));
    }
    block += QLatin1Char('\n');
    block += QStringLiteral("\033[90m📁 %1\033[0m").arg(path);                // dim path (searchable)

    if (hasNonAscii(title + artist + album)) {
        const QString norm = oneLine(r.normTitle + QLatin1Char(' ') + r.normArtist + QLatin1Char(' ')
                                     + r.normAlbum).replace(Search::Fold::kSegmentSeparator, QLatin1Char(' '));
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
    if (!pathExists(library.path())) {
        return fail(QStringLiteral("library database not found at %1").arg(library.path()));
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
        const QJsonObject info{{QStringLiteral("schema"), QStringLiteral("muzaiten-search-cache/1")},
            {QStringLiteral("reason"), load.cacheReason}, {QStringLiteral("used_cache"), load.usedCache},
            {QStringLiteral("rebuilt"), load.rebuilt}, {QStringLiteral("source_revision"), load.sourceRevision},
            {QStringLiteral("track_count"), load.trackCount}};
        muzaiten::core::ConsoleWriter(stdout) << QJsonDocument(info).toJson(QJsonDocument::Compact) << '\n';
        return 0;
    }

    // Select which records to emit: the matched set, or the whole library (dump).
    QVector<Search::ScoredResult> results; // owns the matched records; outlives the pointers below
    QVector<const Search::SearchRecord *> records;
    if (queryWords.isEmpty()) {
        for (const Search::SearchRecord &r : index.records()) {
            records.push_back(&r);
        }
    } else {
        const Search::SearchQuery query = Search::SearchQuery::parse(queryWords.join(QLatin1Char(' ')));
        int total = 0;
        results = index.match(query, fuzzy, {}, &total);
        records.reserve(results.size());
        for (const Search::ScoredResult &sr : results) {
            records.push_back(&sr.rec);
        }
    }
    if (limit > 0 && records.size() > limit) {
        records.resize(limit);
    }

    muzaiten::core::ConsoleWriter out(stdout);

    if (json) {
        QJsonArray array;
        for (const Search::SearchRecord *r : records) {
            QJsonObject row{
                {QStringLiteral("path"), TrackJson::publicPath(r->path)},
                {QStringLiteral("title"), r->title},
                {QStringLiteral("artist"), r->artistName},
                {QStringLiteral("album"), r->albumTitle},
                {QStringLiteral("date"), r->date},
                {QStringLiteral("duration"), std::round(static_cast<double>(r->durationMs) / 10.0) / 100.0},
                {QStringLiteral("rating"), r->rating0To100},
            };
            const auto portable = TrackJson::portable(Search::trackFromRecord(*r));
            if (!portable.isEmpty()) row.insert(QStringLiteral("portable"), portable);
            array.append(row);
        }
        out << QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact)) << '\n';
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
    const QString featurePath = stores.features(false);
    if (!pathExists(featurePath)) {
        return fail(QStringLiteral("features.sqlite not found at %1").arg(featurePath));
    }
    FeatureStore rawFeatures(featurePath);
    if (!rawFeatures.isOpen()) {
        return fail(QStringLiteral("features.sqlite unsupported or unreadable at %1").arg(featurePath));
    }
    const auto library = stores.library(false);
    if (!pathExists(library.path())) {
        return fail(QStringLiteral("library database not found at %1").arg(library.path()));
    }
    Database db(QStringLiteral("muzaiten-semantic-search-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) return fail(db.lastError());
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

    QString vectorError;
    QJsonObject queryMetadata;
    QVector<float> queryVector;
    bool fromCache = false;
    if (!queryVectorJson.isEmpty()) {
        queryVector = QueryEmbedding::parseVectorJson(queryVectorJson, &vectorError);
    } else if (useCache && cacheIdentity.valid()) {
        QueryVectorCache cache(QueryVectorCache::defaultPath());
        queryVector = cache.lookup(cacheIdentity, queryText);
        fromCache = !queryVector.isEmpty();
    }
    if (queryVector.isEmpty() && queryVectorJson.isEmpty()) {
        QueryEmbedding::Result embedded = QueryEmbedding::viaFeatures(queryText, stores.settings(false),
            featurePath, semanticQueryTimeoutMs);
        queryVector = embedded.vector;
        queryMetadata = embedded.metadata;
        vectorError = embedded.error;
    }
    if (queryVector.isEmpty()) {
        return fail(vectorError.isEmpty() ? QStringLiteral("semantic-search could not build a query embedding")
                                          : vectorError);
    }
    if (queryVectorJson.isEmpty() && !fromCache && features.schemaVersion() >= 5) {
        const auto generation = features.activeSemanticGeneration();
        const bool matches = generation.valid()
            && queryMetadata.value(QStringLiteral("capability")).toString() == generation.capability
            && queryMetadata.value(QStringLiteral("model")).toString() == generation.model
            && queryMetadata.value(QStringLiteral("checkpoint_sha256")).toString()
                == generation.checkpointSha256
            && queryMetadata.value(QStringLiteral("feature_revision")).toString()
                == generation.featureRevision
            && queryMetadata.value(QStringLiteral("dim")).toInt() == generation.vectorDimension;
        if (!matches) {
            return fail(QStringLiteral(
                "semantic query generation does not match the active features.sqlite generation; refresh semantic features"));
        }
        if (useCache && cacheIdentity.valid()) {
            QueryVectorCache cache(QueryVectorCache::defaultPath());
            cache.store(cacheIdentity, queryText, queryVector);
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
        QJsonArray array;
        for (const SemanticSearchResult &result : results) {
            array.append(semanticResultJson(result));
        }
        out << QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact)) << '\n';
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
    if (!pathExists(library.path())) {
        return fail(QStringLiteral("library database not found at %1").arg(library.path()));
    }

    Database db(QStringLiteral("muzaiten-genre-report-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) {
        return fail(db.lastError());
    }

    int taggedTrackTotal = 0;
    QVector<GenreCuration::ReportRow> rows;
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
        out << QString::fromUtf8(QJsonDocument(genreRowsToJson(rows)).toJson(QJsonDocument::Compact)) << '\n';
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
            out << QString::fromUtf8(QJsonDocument(
                featureStatusJson(path, false, false, {}, -1, message)).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            out << message << " at " << path << '\n';
        }
        return 0;
    }

    FeatureStore store(path);
    if (!store.isOpen()) {
        const QString message = QStringLiteral("features.sqlite unsupported or unreadable");
        if (json) {
            out << QString::fromUtf8(QJsonDocument(
                featureStatusJson(path, true, false, {}, -1, message)).toJson(QJsonDocument::Compact)) << '\n';
        }
        return fail(QStringLiteral("%1 at %2").arg(message, path));
    }

    const FeatureStore::Status status = store.status();
    if (json) {
        out << QString::fromUtf8(QJsonDocument(
            featureStatusJson(path, true, true, status, store.schemaVersion())).toJson(QJsonDocument::Compact)) << '\n';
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
    out << "dsp version: " << (status.dspVersion.isEmpty() ? QStringLiteral("unknown") : status.dspVersion);
    if (!status.expectedDspVersion.isEmpty() && status.dspVersion != status.expectedDspVersion) {
        out << " (this build expects " << status.expectedDspVersion << ')';
    }
    out << '\n';
    out << "embedded groups: " << status.embeddedGroups;
    if (!status.embeddingModel.isEmpty() || !status.embeddingVersion.isEmpty()) {
        out << " (" << (status.embeddingModel.isEmpty() ? QStringLiteral("unknown-model") : status.embeddingModel)
            << ' ' << (status.embeddingVersion.isEmpty() ? QStringLiteral("unknown-version") : status.embeddingVersion)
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
    FeatureStore features(featurePath);
    if (!features.isOpen()) {
        return fail(QStringLiteral("features.sqlite unsupported or unreadable at %1").arg(featurePath));
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    const auto library = generation.library();
    if (!pathExists(library.path())) {
        return fail(QStringLiteral("library database not found at %1").arg(library.path()));
    }
    Database db(QStringLiteral("muzaiten-duplicate-groups-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) {
        return fail(db.lastError());
    }

    muzaiten::core::ConsoleWriter out(stdout);
    std::optional<CoreStore> core;
    SelectedRadioLibrary::Files files;
    QHash<qint64, QString> pins;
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
    QJsonArray groupsJson;
    int printed = 0;
    for (qint64 groupId : analysis.contentGroupIds(minSize)) {
        QString pinnedPath = pins.value(groupId);
        if (core) {
            for (const auto &path : analysis.pathsInGroup(groupId)) {
                const auto file = files.constFind(path);
                if (file != files.cend() && (pinnedPath.isEmpty() || path < pinnedPath)
                    && file->contentPin)
                    pinnedPath = path;
            }
        }
        const auto members = duplicateMembers(db, analysis, groupId, pinnedPath, core ? &files : nullptr);
        if (members.size() < minSize) {
            continue;
        }
        QVector<QualityRank::Copy> copies;
        copies.reserve(members.size());
        for (const DuplicateMember &member : members) {
            copies.push_back(qualityCopyForTrack(member.track, member.mediaTags));
        }
        const QString bestPath = QualityRank::bestPath(copies, pinnedPath);
        if (json) {
            QJsonArray memberArray;
            for (const DuplicateMember &member : members) {
                memberArray.append(duplicateMemberJson(member));
            }
            groupsJson.append(QJsonObject{
                {QStringLiteral("content_group_id"), static_cast<double>(groupId)},
                {QStringLiteral("pin"), pinnedPath},
                {QStringLiteral("best_path"), bestPath},
                {QStringLiteral("members"), memberArray},
            });
        } else {
            out << "group " << groupId << " (" << members.size() << " copies";
            if (!bestPath.isEmpty()) {
                out << ", best " << bestPath;
            }
            if (!pinnedPath.isEmpty()) {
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
        out << QString::fromUtf8(QJsonDocument(groupsJson).toJson(QJsonDocument::Compact)) << '\n';
    } else if (printed == 0) {
        out << "duplicate-groups: no groups with at least " << minSize << " library members\n";
    }
    return 0;
}

QString editCoreContentPin(const StoreGeneration &generation, const FeatureStore &features,
    qint64 groupId, const QString &path)
{
    Database config(QStringLiteral("muzaiten-core-pin-") + QString::fromStdString(muzaiten::native::randomUuidV4()));
    if (!config.openReadOnly(generation.library(false).path())) return config.lastError();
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
        bool matched = path.isEmpty();
        const auto analysis = SelectedRadioLibrary::analysis(features, *files);
        for (const auto &member : analysis->pathsInGroup(groupId)) {
            const auto file = files->constFind(member);
            if (file == files->cend() || !file->track.localFile) continue;
            const bool chosen = member == path;
            matched |= chosen;
            edit.values.emplace_back(file->track.localFile->id.toStdString(), chosen);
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

QJsonObject checkpointLineage(const CheckpointLineage &lineage)
{
    return {{QStringLiteral("installation"), QString::fromStdString(lineage.installation)},
        {QStringLiteral("core_origin"), QString::fromStdString(lineage.coreOrigin)},
        {QStringLiteral("history_origin"), QString::fromStdString(lineage.historyOrigin)}};
}

QJsonObject checkpointSegment(const muzaiten::musicdata::BundleRecoveryPoint &segment)
{
    const QByteArray digest(reinterpret_cast<const char *>(segment.digest.data()), segment.digest.size());
    return {{QStringLiteral("generation"), QString::fromStdString(segment.generation)},
        {QStringLiteral("sha256"), QString::fromLatin1(digest.toHex())}};
}

QJsonArray checkpointSegments(const std::vector<muzaiten::musicdata::BundleRecoveryPoint> &segments)
{
    QJsonArray output;
    for (const auto &segment : segments) output.append(checkpointSegment(segment));
    return output;
}

QJsonValue checkpointSuffix(const std::optional<std::vector<muzaiten::musicdata::BundleRecoveryPoint>> &suffix)
{
    return suffix ? QJsonValue(checkpointSegments(*suffix)) : QJsonValue::Null;
}

QJsonObject checkpointSummary(const CheckpointManifest &manifest)
{
    auto output = checkpointLineage(manifest.lineage);
    const QJsonObject details{
        {QStringLiteral("local_listener"), manifest.localListener.empty()
            ? QJsonValue::Null : QJsonValue(QString::fromStdString(manifest.localListener))},
        {QStringLiteral("core_frontier"), QString::number(manifest.cut.coreFrontier)},
        {QStringLiteral("history_frontier"), QString::number(manifest.cut.historyFrontier)},
        {QStringLiteral("pair_frontier"), QString::number(manifest.cut.applied)},
        {QStringLiteral("captured_at_ms"), static_cast<qint64>(manifest.capturedAtMs)},
        {QStringLiteral("completed_at_ms"), static_cast<qint64>(manifest.completedAtMs)},
        {QStringLiteral("segments"), checkpointSegments(manifest.segments)}
    };
    for (auto entry = details.constBegin(); entry != details.constEnd(); ++entry)
        output.insert(entry.key(), entry.value());
    return output;
}

QJsonObject recoveryPointSummary(const CheckpointRecoveryPoint &point)
{
    auto output = checkpointSummary(point.manifest);
    constexpr const char *kinds[]{"current", "retained", "prefix"};
    output.insert(QStringLiteral("kind"), QString::fromLatin1(kinds[static_cast<int>(point.kind)]));
    output.insert(QStringLiteral("tip"), checkpointSegment(point.manifest.segments.back()));
    output.insert(QStringLiteral("unrecovered_suffix"), point.suffixThrough
        ? QJsonValue(checkpointSegments(point.unrecoveredSuffix)) : QJsonValue::Null);
    output.insert(QStringLiteral("suffix_through"), point.suffixThrough
        ? QJsonValue(checkpointSegment(*point.suffixThrough)) : QJsonValue::Null);
    if (point.kind == CheckpointPointKind::Prefix)
        output.insert(QStringLiteral("completed_at_ms"), QJsonValue::Null);
    return output;
}

QJsonObject recoveryScanSummary(const CheckpointRecoveryScan &scan)
{
    QJsonArray lineages;
    for (const auto &lineage : scan.lineages) {
        constexpr const char *states[]{"verified", "missing", "damaged"};
        auto output = checkpointLineage(lineage.lineage);
        output.insert(QStringLiteral("current"), QString::fromLatin1(states[static_cast<int>(lineage.current)]));
        if (!lineage.currentIssue.empty())
            output.insert(QStringLiteral("issue"), QString::fromStdString(lineage.currentIssue));
        output.insert(QStringLiteral("unverified_current_suffix"), checkpointSuffix(lineage.unverifiedCurrentSuffix));
        QJsonArray points;
        for (const auto &point : lineage.points) points.append(recoveryPointSummary(point));
        output.insert(QStringLiteral("points"), points);
        lineages.append(output);
    }
    return {{QStringLiteral("lineages"), lineages}, {QStringLiteral("metrics"), QJsonObject{
        {QStringLiteral("serialized_bytes"), static_cast<qint64>(scan.serializedBytes)},
        {QStringLiteral("decoded_bytes"), static_cast<qint64>(scan.decodedBytes)},
        {QStringLiteral("segments_verified"), static_cast<qint64>(scan.segmentsVerified)}
    }}};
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
    QJsonObject output;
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
    std::printf("%s\n", QJsonDocument(output).toJson(QJsonDocument::Compact).constData());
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
    const QJsonObject output{
        {QStringLiteral("operation"), QString::fromStdString(result->operation)},
        {QStringLiteral("local_listener"), QString::fromStdString(result->listener)},
        {QStringLiteral("source"), checkpointLineage(result->source)},
        {QStringLiteral("tip"), checkpointSegment(result->point)},
        {QStringLiteral("installed"), checkpointLineage(result->installed)},
        {QStringLiteral("replayed"), result->replayed}
    };
    std::printf("%s\n", QJsonDocument(output).toJson(QJsonDocument::Compact).constData());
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

QJsonValue preferenceValueJson(const std::optional<Preference> &value)
{
    if (!value) return QJsonValue::Null;
    return *value == Preference::Like ? QJsonValue(QStringLiteral("like")) : QJsonValue(QStringLiteral("dislike"));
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

QJsonArray restoreListenersJson(const std::vector<RestoreListenerSummary> &items)
{
    QJsonArray out;
    for (const auto &item : items) {
        out.append(QJsonObject{
            {QStringLiteral("listener"), QString::fromStdString(item.listener)},
            {QStringLiteral("role"), QString::fromStdString(item.role)},
            {QStringLiteral("ratings"), static_cast<qint64>(item.ratings)},
            {QStringLiteral("preferences"), static_cast<qint64>(item.preferences)},
            {QStringLiteral("listens"), static_cast<qint64>(item.listens)},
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
    if (!resolved.root.isEmpty() || resolved.data != ordinary.data || resolved.state != ordinary.state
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
    QJsonArray ratings;
    for (const auto &row : result->ratings) {
        ratings.append(QJsonObject{
            {QStringLiteral("subject"), QString::fromStdString(row.subject)},
            {QStringLiteral("local_state"), personalStateName(row.localState)},
            {QStringLiteral("local_score"), row.localScore ? QJsonValue(static_cast<int>(*row.localScore)) : QJsonValue::Null},
            {QStringLiteral("source_state"), personalStateName(row.sourceState)},
            {QStringLiteral("source_score"), row.sourceScore ? QJsonValue(static_cast<int>(*row.sourceScore)) : QJsonValue::Null},
            {QStringLiteral("linked_active_state"), personalStateName(row.linkedActiveState)},
            {QStringLiteral("linked_active_score"), row.linkedActiveScore ? QJsonValue(static_cast<int>(*row.linkedActiveScore)) : QJsonValue::Null},
            {QStringLiteral("linked_reason"), ratingReasonName(row.linkedReason)},
            {QStringLiteral("linked_conflict"), row.linkedConflict},
            {QStringLiteral("linked_competing_heads"), static_cast<qint64>(row.linkedCompetingHeads)},
            {QStringLiteral("equal_score"), row.equalScore},
            {QStringLiteral("outcome"), QString::fromStdString(row.outcome)},
        });
    }
    QJsonArray preferences;
    for (const auto &row : result->preferences) {
        preferences.append(QJsonObject{
            {QStringLiteral("subject"), QString::fromStdString(row.subject)},
            {QStringLiteral("local_state"), personalStateName(row.localState)},
            {QStringLiteral("local_value"), preferenceValueJson(row.localValue)},
            {QStringLiteral("source_state"), personalStateName(row.sourceState)},
            {QStringLiteral("source_value"), preferenceValueJson(row.sourceValue)},
            {QStringLiteral("linked_state"), personalStateName(row.linkedState)},
            {QStringLiteral("linked_value"), preferenceValueJson(row.linkedValue)},
            {QStringLiteral("linked_conflict"), row.linkedConflict},
            {QStringLiteral("linked_competing_heads"), static_cast<qint64>(row.linkedCompetingHeads)},
            {QStringLiteral("outcome"), QString::fromStdString(row.outcome)},
        });
    }
    QJsonArray foreign;
    for (const auto &row : result->foreignAnnotations) {
        foreign.append(QJsonObject{
            {QStringLiteral("listener"), QString::fromStdString(row.listener)},
            {QStringLiteral("subject"), QString::fromStdString(row.subject)},
            {QStringLiteral("kind"), QString::fromStdString(row.kind)},
            {QStringLiteral("state"), personalStateName(row.state)},
            {QStringLiteral("score"), row.score ? QJsonValue(static_cast<int>(*row.score)) : QJsonValue::Null},
            {QStringLiteral("preference"), preferenceValueJson(row.preference)},
            {QStringLiteral("origin"), QString::fromStdString(row.origin)},
        });
    }

    static constexpr const char *genreChoices[] = {"uncaptured", "keep_prior", "use_checkpoint", "replace_prior"};
    QJsonObject output{
        {QStringLiteral("genre_curation"), QString::fromLatin1(genreChoices[static_cast<int>(result->genreCuration)])},
        {QStringLiteral("prior_generation"), QString::fromStdString(result->priorGeneration)},
        {QStringLiteral("local_listener"), QString::fromStdString(result->localListener)},
        {QStringLiteral("source_listener"), result->sourceListener
            ? QJsonValue(QString::fromStdString(*result->sourceListener)) : QJsonValue::Null},
        {QStringLiteral("source_listener_known"), result->sourceListenerKnown},
        {QStringLiteral("selected_source_listener"), result->selectedSourceListener
            ? QJsonValue(QString::fromStdString(*result->selectedSourceListener)) : QJsonValue::Null},
        {QStringLiteral("already_linked"), result->alreadyLinked},
        {QStringLiteral("requires_reconciliation_choice"), result->requiresReconciliationChoice},
        {QStringLiteral("link_eligible"), result->linkEligible},
        {QStringLiteral("source"), checkpointLineage(result->source)},
        {QStringLiteral("tip"), checkpointSegment(result->point)},
        {QStringLiteral("kind"), QString::fromLatin1(kinds[static_cast<int>(result->pointKind)])},
        {QStringLiteral("unrecovered_suffix"), checkpointSegments(result->unrecoveredSuffix)},
        {QStringLiteral("local_listeners"), restoreListenersJson(result->localListeners)},
        {QStringLiteral("source_listeners"), restoreListenersJson(result->sourceListeners)},
        {QStringLiteral("ratings"), ratings},
        {QStringLiteral("preferences"), preferences},
        {QStringLiteral("foreign_annotations"), foreign},
        {QStringLiteral("listens"), QJsonObject{
            {QStringLiteral("prior"), static_cast<qint64>(result->priorListens)},
            {QStringLiteral("source"), static_cast<qint64>(result->sourceListens)},
            {QStringLiteral("merged"), static_cast<qint64>(result->mergedListens)},
        }},
    };
    if (!result->legacyAdoption.empty())
        output.insert(QStringLiteral("legacy_adoption"), QString::fromStdString(result->legacyAdoption));
    std::printf("%s\n", QJsonDocument(output).toJson(QJsonDocument::Compact).constData());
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

    const QJsonObject output{
        {QStringLiteral("operation"), QString::fromStdString(result->operation)},
        {QStringLiteral("prior_generation"), QString::fromStdString(result->priorGeneration)},
        {QStringLiteral("local_listener"), QString::fromStdString(result->localListener)},
        {QStringLiteral("reconciled_listener"), result->reconciledListener
            ? QJsonValue(QString::fromStdString(*result->reconciledListener)) : QJsonValue::Null},
        {QStringLiteral("reconciliation"), reconciliationJsonName(result->reconciliation)},
        {QStringLiteral("source"), checkpointLineage(result->source)},
        {QStringLiteral("tip"), checkpointSegment(result->point)},
        {QStringLiteral("installed"), checkpointLineage(result->installed)},
        {QStringLiteral("replayed"), result->replayed},
    };
    std::printf("%s\n", QJsonDocument(output).toJson(QJsonDocument::Compact).constData());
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
    QJsonObject output;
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
        output.insert(QStringLiteral("published"), written->published);
        output.insert(QStringLiteral("metrics"), QJsonObject{
            {QStringLiteral("drain_ms"), static_cast<qint64>(metrics.drain.count())}, {QStringLiteral("pin_ms"), static_cast<qint64>(metrics.pin.count())},
            {QStringLiteral("snapshot_ms"), static_cast<qint64>(metrics.snapshot.count())},
            {QStringLiteral("materialize_ms"), static_cast<qint64>(metrics.materialize.count())}, {QStringLiteral("verify_ms"), static_cast<qint64>(metrics.verify.count())},
            {QStringLiteral("wal_growth_bytes"), static_cast<qint64>(metrics.walGrowthBytes)},
            {QStringLiteral("scratch_bytes"), static_cast<qint64>(metrics.scratchBytes)},
            {QStringLiteral("decoded_bytes"), static_cast<qint64>(metrics.decodedBytes)},
            {QStringLiteral("serialized_bytes"), static_cast<qint64>(metrics.serializedBytes)}
        });
    } else {
        return fail(QStringLiteral("Use checkpoint advance, compact, verify, discover, inspect, restore, preview, activate or survivor with the required arguments"));
    }
    std::printf("%s\n", QJsonDocument(output).toJson(QJsonDocument::Compact).constData());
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
    const QString featurePath = generation.features();
    if (!pathExists(featurePath)) {
        return fail(QStringLiteral("features.sqlite not found at %1").arg(featurePath));
    }
    FeatureStore features(featurePath);
    if (!features.isOpen()) {
        return fail(QStringLiteral("features.sqlite unsupported or unreadable at %1").arg(featurePath));
    }
    if (generation.selectedCore()) {
        const auto error = editCoreContentPin(generation, features, groupId, path);
        if (!error.isEmpty()) return fail(error);
    } else {
        if (!features.pathsInGroup(groupId).contains(path))
            return fail(QStringLiteral("path is not a member of content group %1").arg(groupId));
        const auto library = generation.library();
        if (!pathExists(library.path())) {
            return fail(QStringLiteral("library database not found at %1").arg(library.path()));
        }
        Database db(QStringLiteral("muzaiten-pin-copy-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
        if (!db.open(library.path())) {
            return fail(db.lastError());
        }
        if (!db.setContentGroupPin(groupId, path)) {
            return fail(db.lastError());
        }
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("content_group_id"), static_cast<double>(groupId)},
            {QStringLiteral("pinned_path"), path},
        }).toJson(QJsonDocument::Compact)) << '\n';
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
        if (!pathExists(library.path())) {
            return fail(QStringLiteral("library database not found at %1").arg(library.path()));
        }
        Database db(QStringLiteral("muzaiten-unpin-copy-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
        if (!db.open(library.path())) {
            return fail(db.lastError());
        }
        if (!db.removeContentGroupPin(groupId)) {
            return fail(db.lastError());
        }
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("content_group_id"), static_cast<double>(groupId)},
        }).toJson(QJsonDocument::Compact)) << '\n';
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
    if (!pathExists(library.path())) {
        return Result(std::unexpected(QStringLiteral("library database not found at %1").arg(library.path())));
    }
    if (!pathExists(IpcSocket::lockPath(generation.profile().state))) {
        LegacySource::inspectForStartup(LegacySource::Store::Library, library.path(), generation.profile().cache);
    }
    Database db(QStringLiteral("muzaiten-genre-settings-") + QString::fromStdString(muzaiten::native::randomUuidV4()));
    if (!db.open(library.path())) return Result(std::unexpected(db.lastError()));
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
            QString error;
            auto saved = GenreCuration::editLegacySettings(db, edit, error);
            if (saved.isEmpty()) return std::unexpected(error);
            return saved;
        });
    }

    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), false)).toStdString();
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, connectTimeoutMs)) {
        const QJsonObject args{{QStringLiteral("store_generation"), QString::fromStdString(selected->corePath().generationId().text())},
            {QStringLiteral("action"), action}, {QStringLiteral("term"), term}, {QStringLiteral("canonical"), canonical}};
        const QJsonObject request{{QStringLiteral("command"), QStringLiteral("genre-settings-edit")}, {QStringLiteral("args"), args}};
        const QByteArray encodedReq = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        if (!socket.writeAll(std::string_view(encodedReq.constData(), static_cast<size_t>(encodedReq.size())), replyTimeoutMs))
            return std::unexpected(QStringLiteral("No genre settings reply from muzaiten"));
        const auto replyLine = socket.readLine(4 * 1024 * 1024, replyTimeoutMs);
        if (!replyLine.has_value())
            return std::unexpected(QStringLiteral("No genre settings reply from muzaiten"));
        const auto reply = QJsonDocument::fromJson(QByteArray(replyLine->data(), static_cast<qsizetype>(replyLine->size()))).object();
        if (!reply.value(QStringLiteral("ok")).toBool())
            return std::unexpected(reply.value(QStringLiteral("error")).toString(QStringLiteral("Invalid genre settings reply")));
        return reply.value(QStringLiteral("term")).toString();
    }
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return std::unexpected(QString::fromStdString(socket.lastErrorString()));

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    CoreResult<QString> result;
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        const auto finish = [&](CoreResult<QString> saved) {
            result = std::move(saved);
            owner.close([&] { loop.quit(); });
        };
        if (!opened) return finish(std::unexpected(opened.error()));
        const auto sent = owner.submit({}, std::move(edit), finish);
        if (!sent) finish(std::unexpected(sent.error()));
    });
    loop.run();
    if (!result) return std::unexpected(QString::fromStdString(result.error().detail));
    return std::move(*result);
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
        QStringList ignored = settings->ignored.values();
        ignored.sort(Qt::CaseInsensitive);
        if (json) {
            QJsonArray array;
            for (const QString &genre : ignored) {
                array.append(genre);
            }
            out << QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            for (const QString &genre : ignored) {
                out << genre << '\n';
            }
        }
        return 0;
    }

    const auto genre = GenreTags::folded(arguments.first());
    if (genre.isEmpty()) return fail(QStringLiteral("radio-genre %1 needs a non-empty genre").arg(verb));
    const bool ignored = verb == QLatin1String("ignore");
    const auto saved = editGenreSettings(generation, EditIgnoredRadioGenre{genre, ignored, true}, verb, genre);
    if (!saved) return fail(saved.error());
    const auto &canonical = *saved;
    if (json) {
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("action"), ignored ? QStringLiteral("ignore") : QStringLiteral("unignore")},
            {QStringLiteral("genre"), canonical},
        }).toJson(QJsonDocument::Compact)) << '\n';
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
        QStringList keys = aliases.keys();
        keys.sort(Qt::CaseInsensitive);
        if (json) {
            QJsonArray array;
            for (const QString &alias : keys) {
                array.append(QJsonObject{
                    {QStringLiteral("alias"), alias},
                    {QStringLiteral("canonical"), aliases.value(alias)},
                });
            }
            out << QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            for (const QString &alias : keys) {
                out << alias << '\t' << aliases.value(alias) << '\n';
            }
        }
        return 0;
    }

    const QString alias = GenreTags::folded(arguments.first());
    if (alias.isEmpty()) {
        return fail(QStringLiteral("genre-alias %1 needs a non-empty alias").arg(verb));
    }
    if (verb == QLatin1String("remove")) {
        const auto saved = editGenreSettings(generation, EditGenreAlias{alias, std::nullopt}, verb, alias);
        if (!saved) return fail(saved.error());
        if (json) {
            out << QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("action"), QStringLiteral("remove")},
                {QStringLiteral("alias"), alias},
            }).toJson(QJsonDocument::Compact)) << '\n';
        } else {
            out << "genre-alias: removed " << alias << '\n';
        }
        return 0;
    }

    const GenreCuration::AliasValidation validation = GenreCuration::validateAlias(arguments.first(), arguments.at(1));
    if (!validation.ok()) {
        return fail(validation.error);
    }
    const auto saved = editGenreSettings(generation, EditGenreAlias{validation.aliasFolded, validation.canonicalFolded},
        verb, validation.aliasFolded, validation.canonicalFolded);
    if (!saved) return fail(saved.error());
    if (json) {
        out << QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("action"), QStringLiteral("set")},
            {QStringLiteral("alias"), validation.aliasFolded},
            {QStringLiteral("canonical"), validation.canonicalFolded},
        }).toJson(QJsonDocument::Compact)) << '\n';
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

bool takeRevision(QStringList &arguments, QJsonObject &args)
{
    const auto index = arguments.indexOf(QStringLiteral("--revision"));
    if (index < 0) return true;
    arguments.removeAt(index);
    if (index >= arguments.size()) return false;
    bool ok = false;
    const auto revision = arguments.takeAt(index).toLongLong(&ok);
    if (!ok || revision < 0 || revision > 9007199254740991LL || arguments.contains(QStringLiteral("--revision")))
        return false;
    args.insert(QStringLiteral("revision"), revision);
    return true;
}

bool takeTarget(QStringList &arguments, QJsonObject &args, const QStringList &allowed)
{
    for (qsizetype pos = 0; pos < arguments.size(); ++pos) {
        const auto option = arguments[pos];
        if (!option.startsWith(QStringLiteral("--")) || !allowed.contains(option.mid(2))) continue;
        const auto key = option.mid(2);
        for (const auto &other : allowed) if (args.contains(other)) return false;
        if (pos + 1 == arguments.size() || arguments[pos + 1].isEmpty()
            || arguments[pos + 1].startsWith(QStringLiteral("--"))) return false;
        arguments.removeAt(pos);
        args.insert(key, arguments.takeAt(pos));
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
    QJsonArray measurements;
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
        const auto result = QJsonDocument::fromJson(QByteArray(child.stdoutData.data(), static_cast<qsizetype>(child.stdoutData.size()))).object();
        if (child.termSignal != 0 || child.exitCode != 0 || !result.value(QStringLiteral("ok")).toBool()) {
            const QJsonObject refusal{{QStringLiteral("ok"), false},
                {QStringLiteral("error"), QStringLiteral("Startup probe failed or profile is already owned")},
                {QStringLiteral("sample"), sample + 1}};
            if (json) std::puts(QJsonDocument(refusal).toJson(QJsonDocument::Compact).constData());
            else std::fputs("muzaiten: startup probe failed or profile is already owned\n", stderr);
            return 1;
        }
        measurements.append(result);
        for (const auto &value : result.value(QStringLiteral("phases")).toArray()) {
            const auto row = value.toObject();
            if (row.value(QStringLiteral("phase")) == QStringLiteral("runtime_ready") && row.value(QStringLiteral("ok")).toBool()) {
                times.append(row.value(QStringLiteral("ms")).toDouble());
                break;
            }
        }
    }
    if (times.size() != samples) return 1;
    std::sort(times.begin(), times.end());
    const double median = samples % 2 ? times[samples / 2] : (times[samples / 2 - 1] + times[samples / 2]) / 2;
    QMap<QString, QVector<double>> phases;
    for (const auto &sample : measurements) {
        for (const auto &value : sample.toObject().value(QStringLiteral("phases")).toArray()) {
            const auto row = value.toObject();
            if (row.value(QStringLiteral("ok")).toBool())
                phases[row.value(QStringLiteral("phase")).toString()].append(row.value(QStringLiteral("ms")).toDouble());
        }
    }
    QJsonObject medians;
    for (auto it = phases.begin(); it != phases.end(); ++it) {
        auto values = it.value();
        if (values.size() != samples) continue;
        std::sort(values.begin(), values.end());
        medians.insert(it.key(), samples % 2 ? values[samples / 2]
            : (values[samples / 2 - 1] + values[samples / 2]) / 2);
    }
    const QJsonObject result{{QStringLiteral("ok"), true}, {QStringLiteral("samples"), measurements},
                             {QStringLiteral("median_ms"), median}, {QStringLiteral("median_phases_ms"), medians}};
    if (json) std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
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
    QJsonObject args;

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
            if (!arguments.isEmpty()) args.insert(QStringLiteral("id"), arguments.takeFirst());
        } else if (verb == QLatin1String("check-updates")) {
            if (arguments.size() > 1) return fail(QStringLiteral("check-updates accepts an optional extension ID"));
            if (!arguments.isEmpty()) args.insert("id", arguments.takeFirst());
        } else if (verb == QLatin1String("auto-update")) {
            if (arguments.size() != 2 || (arguments[1] != QLatin1String("on") && arguments[1] != QLatin1String("off")))
                return fail(QStringLiteral("Use extensions auto-update <id> on|off"));
            args.insert("id", arguments.first());
            args.insert("enabled", arguments[1] == QLatin1String("on"));
        } else if (verb == QLatin1String("online-checks")) {
            if (arguments != QStringList{"on"} && arguments != QStringList{"off"})
                return fail(QStringLiteral("Choose online-checks on or off"));
            args.insert("enabled", arguments.first() == QLatin1String("on"));
        } else if (verb == QLatin1String("install") || verb == QLatin1String("install-update")) {
            const bool local = verb == QLatin1String("install");
            if (arguments.isEmpty()) return fail(QStringLiteral("Supply the release archive or extension ID"));
            if (local) args.insert("archive", absoluteCleanPath(arguments.takeFirst()));
            else args.insert("id", arguments.takeFirst());
            while (!arguments.isEmpty()) {
                const auto option = arguments.takeFirst();
                if (local && option == QLatin1String("--confirm-unsigned")) args.insert("confirm_unsigned", true);
                else if (local && option == QLatin1String("--adopt-local")) args.insert("adopt_local", true);
                else if (option == QLatin1String("--allow-offline-activation")) args.insert("allow_offline_activation", true);
                else if (local && option == QLatin1String("--signature") && !arguments.isEmpty())
                    args.insert("signature", absoluteCleanPath(arguments.takeFirst()));
                else if (option == QLatin1String("--confirm-key") && !arguments.isEmpty())
                    args.insert("confirm_key", arguments.takeFirst().toUpper());
                else return fail(QStringLiteral("Invalid extension install option"));
            }
        } else if (verb == QLatin1String("enable") || verb == QLatin1String("update") || verb == QLatin1String("disable")) {
            const bool enable = verb != QLatin1String("disable");
            const bool acknowledge = !enable && arguments.removeAll(QStringLiteral("--acknowledge-backlog")) > 0;
            if (arguments.isEmpty()) return fail(QStringLiteral("Extension id is required"));
            args.insert(QStringLiteral("id"), arguments.takeFirst());
            args.insert(QStringLiteral("acknowledge_backlog"), acknowledge);
            QJsonArray grants;
            if (enable) {
                while (arguments.size() >= 2 && arguments.first() == QLatin1String("--grant")) {
                    arguments.removeFirst();
                    grants.append(arguments.takeFirst());
                }
                if (!grants.isEmpty()) args.insert(QStringLiteral("grants"), grants);
            }
            if (!arguments.isEmpty()) return fail(QStringLiteral("Invalid extension approval or disable option"));
        } else if (verb == QLatin1String("connect")) {
            if (arguments.size() != 1) return fail(QStringLiteral("extensions connect needs an id"));
            args.insert(QStringLiteral("id"), arguments.first());
        } else if (verb == QLatin1String("remove-connection")) {
            if (arguments.size() != 3)
                return fail(QStringLiteral("extensions remove-connection needs an id, connection and generation"));
            bool valid = false;
            const qint64 generation = arguments.at(2).toLongLong(&valid);
            if (!valid || generation <= 0 || generation > 9007199254740991LL)
                return fail(QStringLiteral("Invalid connection generation"));
            args.insert(QStringLiteral("id"), arguments.at(0));
            args.insert(QStringLiteral("connection"), arguments.at(1));
            args.insert(QStringLiteral("generation"), generation);
        } else if (verb == QLatin1String("invoke")) {
            if (arguments.size() < 2 || arguments.size() > 3)
                return fail(QStringLiteral("extensions invoke needs an id, action and optional JSON object"));
            args.insert(QStringLiteral("id"), arguments.takeFirst());
            args.insert(QStringLiteral("action"), arguments.takeFirst());
            QJsonObject input;
            if (!arguments.isEmpty()) {
                QJsonParseError error;
                const auto document = QJsonDocument::fromJson(arguments.first().toUtf8(), &error);
                if (error.error != QJsonParseError::NoError || !document.isObject())
                    return fail(QStringLiteral("Extension input must be a JSON object"));
                input = document.object();
            }
            args.insert(QStringLiteral("input"), input);
        } else return fail(QStringLiteral("Unknown extensions verb"));
        command = QStringLiteral("extensions-") + verb;
    }
    if (command == QLatin1String("extensions-log")) {
        if (arguments.size() != 1) return fail(QStringLiteral("extensions-log needs an extension ID"));
        args.insert(QStringLiteral("id"), arguments.takeFirst());
    }

    if (command == QLatin1String("play-extension")) {
        if (arguments.size() != 2) return fail(QStringLiteral("play-extension needs an extension ID and item ID"));
        args.insert(QStringLiteral("extension"), arguments[0]);
        args.insert(QStringLiteral("item"), arguments[1]);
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
                    const QJsonObject out{{QStringLiteral("ok"), false}, {QStringLiteral("error"), message}};
                    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
                    return 1;
                }
                return fail(message);
            };
            const auto generation = StoreGeneration::process();
            const QString expectedGen = generation.selectedCore()
                ? QString::fromStdString(generation.selectedCore()->generationId().text())
                : QString();
            const QString stateDir = AppPaths::stateDir(generation.profile(), true);
            const QString serverPath = IpcSocket::serverPath(stateDir);

            const auto probeRuntimeInfo = [&](QJsonObject &outInfo, int connectMs, int readMs) -> bool {
                const std::string encodedServer = serverPath.toStdString();
                muzaiten::native::UnixClientSocket probe;
                if (!probe.connect(encodedServer, connectMs)) {
                    return false;
                }
                const QJsonObject req{{QStringLiteral("command"), QStringLiteral("runtime-info")}};
                const QByteArray encodedReq = QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n';
                if (!probe.writeAll(std::string_view(encodedReq.constData(), static_cast<size_t>(encodedReq.size())), readMs)) {
                    return false;
                }
                const auto line = probe.readLine(4 * 1024 * 1024, readMs);
                if (!line.has_value()) {
                    return false;
                }
                outInfo = QJsonDocument::fromJson(QByteArray(line->data(), static_cast<qsizetype>(line->size()))).object();
                return outInfo.value(QStringLiteral("ok")).toBool();
            };

            QJsonObject existing;
            if (probeRuntimeInfo(existing, 250, 1000)) {
                const QString runningGen = existing.value(QStringLiteral("generation")).toString();
                if (!expectedGen.isEmpty() && !runningGen.isEmpty() && runningGen != expectedGen) {
                    return reportStartError(QStringLiteral("The running instance has a different store generation"));
                }
                existing.insert(QStringLiteral("started"), false);
                existing.insert(QStringLiteral("already_running"), true);
                existing.insert(QStringLiteral("waited"), false);
                if (json) {
                    std::printf("%s\n", QJsonDocument(existing).toJson(QJsonDocument::Compact).constData());
                } else {
                    std::printf("runtime already running (pid %lld, mode %s)\n",
                                static_cast<long long>(existing.value(QStringLiteral("pid")).toInteger()),
                                existing.value(QStringLiteral("headless")).toBool() ? "headless" : "desktop");
                    std::printf("runtime_socket: %s\n",
                                qPrintable(existing.value(QStringLiteral("runtime_socket")).toString(serverPath)));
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
                const QJsonObject out{
                    {QStringLiteral("ok"), true},
                    {QStringLiteral("started"), true},
                    {QStringLiteral("already_running"), false},
                    {QStringLiteral("waited"), false},
                    {QStringLiteral("pid"), spawnedPid},
                    {QStringLiteral("runtime_socket"), serverPath},
                };
                if (json) {
                    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
                } else {
                    std::printf("runtime started (pid %lld)\n", static_cast<long long>(spawnedPid));
                    std::printf("runtime_socket: %s\n", qPrintable(serverPath));
                }
                return 0;
            }

            muzaiten::native::Deadline waitDeadline(timeoutMs);
            QJsonObject readyInfo;
            bool becameReady = false;
            while (!waitDeadline.hasExpired()) {
                if (probeRuntimeInfo(readyInfo, 200, 1000)
                    && readyInfo.value(QStringLiteral("startup_complete")).toBool()) {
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
            const QString runningGen = readyInfo.value(QStringLiteral("generation")).toString();
            if (!expectedGen.isEmpty() && !runningGen.isEmpty() && runningGen != expectedGen) {
                return reportStartError(QStringLiteral("The running instance has a different store generation"));
            }
            readyInfo.insert(QStringLiteral("started"), true);
            readyInfo.insert(QStringLiteral("already_running"), false);
            readyInfo.insert(QStringLiteral("waited"), true);
            if (json) {
                std::printf("%s\n", QJsonDocument(readyInfo).toJson(QJsonDocument::Compact).constData());
            } else {
                std::printf("runtime started (pid %lld, mode %s)\n",
                            static_cast<long long>(readyInfo.value(QStringLiteral("pid")).toInteger(spawnedPid)),
                            readyInfo.value(QStringLiteral("headless")).toBool() ? "headless" : "desktop");
                std::printf("runtime_socket: %s\n",
                            qPrintable(readyInfo.value(QStringLiteral("runtime_socket")).toString(serverPath)));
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
            args.insert(QStringLiteral("wait"), wait);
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
                args.insert(QStringLiteral("around_current"), true);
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
                args.insert(QStringLiteral("offset"), offset);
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
                args.insert(QStringLiteral("limit"), limit);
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
            args.insert(QStringLiteral("occurrence"), target);
        } else {
            bool ok = false;
            const int index = target.toInt(&ok);
            if (!ok || index < 0) return fail(QStringLiteral("queue jump needs a row index or occurrence ID"));
            args.insert(QStringLiteral("index"), index);
        }
    } else if (command == QLatin1String("enqueue")) {
        if (!takeTarget(arguments, args, {QStringLiteral("recording"), QStringLiteral("file"),
                                          QStringLiteral("playlist"), QStringLiteral("occurrence")})
            || !takeRevision(arguments, args)) return fail(QStringLiteral("Invalid enqueue target or revision"));
        const bool portable = args.contains(QStringLiteral("recording")) || args.contains(QStringLiteral("file"))
            || args.contains(QStringLiteral("playlist")) || args.contains(QStringLiteral("occurrence"));
        QJsonArray paths;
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
                paths.append(absoluteCleanPath(word));
            }
        }
        if (portable && (stdin0 || !paths.isEmpty()))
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
                    paths.append(QString::fromUtf8(chunk));
                }
            }
        }
        if (!portable && paths.isEmpty()) return fail(QStringLiteral("enqueue needs paths or a portable target"));
        if (!portable) args.insert(QStringLiteral("paths"), paths);
        if (play) {
            args.insert(QStringLiteral("play"), true);
        }
        if (next) {
            args.insert(QStringLiteral("next"), true);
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
            args.insert(QStringLiteral("service"), service);
            args.insert(QStringLiteral("target"), target);
        } else if (service != QLatin1String("listenbrainz") && service != QLatin1String("lastfm")
                   && service != QLatin1String("status") && service != QLatin1String("cancel")) {
            return fail(QStringLiteral("scrobble-backfill service must be listenbrainz, lastfm, status, cancel, or reset"));
        } else {
            args.insert(QStringLiteral("service"), service);
        }
    } else if (command == QLatin1String("start-taste-radio")) {
        if (arguments.size() != 1 || !TasteProfiles::validName(arguments.first())) {
            return fail(QStringLiteral("start-taste-radio needs one local taste seed name."));
        }
        args.insert(QStringLiteral("name"), arguments.first());
    } else if (command == QLatin1String("start-radio") || command == QLatin1String("play-file")) {
        QStringList targets{QStringLiteral("recording"), QStringLiteral("file")};
        if (command == QLatin1String("play-file")) targets << QStringLiteral("occurrence") << QStringLiteral("playlist");
        if (!takeTarget(arguments, args, targets))
            return fail(QStringLiteral("Invalid portable playback target"));
        const bool portable = !args.isEmpty();
        if (!takeRevision(arguments, args) || (portable ? !arguments.isEmpty() : arguments.size() != 1))
            return fail(QStringLiteral("Use one library path or portable playback target"));
        if (!portable) args.insert(QStringLiteral("path"), absoluteCleanPath(arguments.first()));
    } else if (command == QLatin1String("start-artist-radio")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("start-artist-radio needs an artist name"));
        }
        args.insert(QStringLiteral("artist"), arguments.join(QLatin1Char(' ')));
    } else if (command == QLatin1String("start-mix")) {
        if (arguments.isEmpty()) {
            return fail(QStringLiteral("start-mix needs a mode: rediscovery or deepcuts"));
        }
        args.insert(QStringLiteral("mode"), arguments.first().toLower());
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
        args.insert(relative ? QStringLiteral("offset_ms") : QStringLiteral("ms"), seconds * 1000.0);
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
        args.insert(relative ? QStringLiteral("delta_percent") : QStringLiteral("percent"), percent);
    } else if (command == QLatin1String("repeat")) {
        if (arguments.size() != 1) {
            return fail(QStringLiteral("repeat needs one mode: off, one, or all"));
        }
        const QString mode = arguments.takeFirst().trimmed().toLower();
        if (mode != QLatin1String("off") && mode != QLatin1String("one") && mode != QLatin1String("all")) {
            return fail(QStringLiteral("repeat mode must be off, one, or all"));
        }
        args.insert(QStringLiteral("mode"), mode);
    } else if (command == QLatin1String("shuffle")) {
        if (arguments.size() != 1) {
            return fail(QStringLiteral("shuffle needs one mode: off, queue, library, or radio"));
        }
        const QString mode = arguments.takeFirst().trimmed().toLower();
        if (mode != QLatin1String("off") && mode != QLatin1String("queue")
            && mode != QLatin1String("library") && mode != QLatin1String("radio")) {
            return fail(QStringLiteral("shuffle mode must be off, queue, library, or radio"));
        }
        args.insert(QStringLiteral("mode"), mode);
    } else if (command == QLatin1String("prefer") || command == QLatin1String("rate")) {
        if (!takeRevision(arguments, args)
            || !takeTarget(arguments, args, {QStringLiteral("recording"), QStringLiteral("file"), QStringLiteral("occurrence")}))
            return fail(QStringLiteral("Invalid annotation target or revision"));
        const bool prefer = command == QLatin1String("prefer");
        if (prefer) {
            if (arguments.size() != 1 || (arguments.first() != QLatin1String("like")
                && arguments.first() != QLatin1String("dislike") && arguments.first() != QLatin1String("clear")))
                return fail(QStringLiteral("prefer needs like, dislike, or clear"));
            args.insert(QStringLiteral("preference"), arguments.takeFirst());
        } else {
            if (arguments.isEmpty()) {
                return fail(QStringLiteral("rate needs a value: 0-5 stars, \"raw <0-100>\", or \"clear\""));
            }
            QString value = arguments.takeFirst();
            if (value == QLatin1String("clear")) {
                args.insert(QStringLiteral("clear"), true);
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
                args.insert(QStringLiteral("rating"),
                            static_cast<int>(std::lround(raw ? number : number * 20.0)));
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
            args.insert(QStringLiteral("enabled"), enable);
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
                    args.insert(QStringLiteral("path"), absoluteCleanPath(value));
                } else {
                    return fail(QStringLiteral("unknown telemetry-query option \"%1\"").arg(opt));
                }
            }
            command = QStringLiteral("debug-telemetry-set");
        } else if (sub == QLatin1String("artwork")) {
            while (!arguments.isEmpty()) {
                const QString opt = arguments.takeFirst();
                if (opt == QLatin1String("--missing")) {
                    args.insert(QStringLiteral("only_missing"), true);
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
                    args.insert(QStringLiteral("limit"), limitVal);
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
                    args.insert(QStringLiteral("offset"), offsetVal);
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
                    args.insert(QStringLiteral("view"), value.trimmed().toLower());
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
        args.insert(QStringLiteral("store_generation"), QString::fromStdString(core->generationId().text()));
    const QString stateDir = AppPaths::stateDir(generation.profile(), true);
    const QString serverPath = IpcSocket::serverPath(stateDir);
    const std::string encodedServerPath = serverPath.toStdString();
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
            std::puts(QJsonDocument(QJsonObject{{QStringLiteral("ok"), false},
                                                {QStringLiteral("error"), message}}).toJson(QJsonDocument::Compact));
            return 1;
        }
    }

    const bool deferredRadioStart = command == QLatin1String("start-artist-radio")
        || command == QLatin1String("start-mix")
        || command == QLatin1String("start-taste-radio");
    if (deferredRadioStart && !args.contains(QStringLiteral("timeout_ms"))) {
        args.insert(QStringLiteral("timeout_ms"), radioStartServerTimeoutMs);
    }

    int runtimePeerPidFd = -1;
    const auto closeRuntimePidFd = muzaiten::native::makeScopeGuard([&] {
        if (runtimePeerPidFd >= 0) ::close(runtimePeerPidFd);
    });
    if (command == QLatin1String("runtime-shutdown") && runtimeStopWait) {
        runtimePeerPidFd = openPeerPidFd(socket.fd());
    }

    const QJsonObject request{{QStringLiteral("command"), command}, {QStringLiteral("args"), args}};
    const QByteArray encodedRequest = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';

    const bool releaseRequest = command == QLatin1String("extensions-install") || command == QLatin1String("extensions-install-update")
        || command == QLatin1String("extensions-check-updates");
    const int waitTimeoutMs = releaseRequest ? 120000
        : (command == QLatin1String("runtime-shutdown") && runtimeStopWait) ? runtimeStopTimeoutMs
        : deferredRadioStart ? radioStartClientTimeoutMs : replyTimeoutMs;
    muzaiten::native::Deadline deadline(waitTimeoutMs);
    if (!socket.writeAll(std::string_view(encodedRequest.constData(), static_cast<size_t>(encodedRequest.size())), waitTimeoutMs)) {
        return fail(QStringLiteral("no reply from muzaiten"));
    }
    const auto replyLine = socket.readLine(64 * 1024 * 1024, static_cast<int>(deadline.remainingTimeMs()));
    if (!replyLine.has_value()) {
        return fail(QStringLiteral("no reply from muzaiten"));
    }

    QJsonObject response = QJsonDocument::fromJson(QByteArray(replyLine->data(), static_cast<qsizetype>(replyLine->size()))).object();
    if (command == QLatin1String("runtime-shutdown") && runtimeStopWait && response.value(QStringLiteral("ok")).toBool()) {
        socket.close();
        if (runtimePeerPidFd >= 0) {
            if (!waitPidFdExit(runtimePeerPidFd, deadline)) {
                return fail(QStringLiteral("timed out waiting for runtime process exit"));
            }
            response.insert(QStringLiteral("exited"), true);
        }
    }
    if (json) {
        std::printf("%s\n", QJsonDocument(response).toJson(QJsonDocument::Compact).constData());
        return response.value(QStringLiteral("ok")).toBool() ? 0 : 1;
    }
    if (!response.value(QStringLiteral("ok")).toBool()) {
        return fail(response.value(QStringLiteral("error")).toString(QStringLiteral("unknown error")));
    }
    if (command == QLatin1String("extensions-log")) {
        for (const auto &line : response.value(QStringLiteral("lines")).toArray())
            std::puts(qPrintable(line.toString()));
        return 0;
    }
    if (command.startsWith(QStringLiteral("extensions-"))) {
        if (response.contains(QStringLiteral("extensions"))) {
            const auto values = response.value(QStringLiteral("extensions")).toArray();
            for (const auto &value : values) {
                const auto extension = value.toObject();
                const qint64 oldest = extension.value(QStringLiteral("oldest_unacked_ms")).toInteger();
                const qint64 age = oldest > 0 ? std::max<qint64>(0, nowEpochMs() - oldest) / 1000 : 0;
                QStringList granted;
                for (const auto &item : extension.value(QStringLiteral("granted")).toArray()) granted.append(item.toString());
                std::printf("%s\t%s\tbacklog=%lld\toldest=%llds\tdiagnostics=%d\t%s\tgranted=%s\n",
                    qPrintable(extension.value(QStringLiteral("id")).toString()),
                    qPrintable(extension.value(QStringLiteral("state")).toString()),
                    static_cast<long long>(extension.value(QStringLiteral("outbox_backlog")).toInteger()),
                    static_cast<long long>(age), extension.value(QStringLiteral("diagnostic_count")).toInt(),
                    qPrintable(extension.value(QStringLiteral("last_error")).toString()),
                    qPrintable(granted.join(QLatin1Char(','))));
                const auto compatibility = extension.value(QStringLiteral("compatibility")).toObject();
                const auto missing = compatibility.value(QStringLiteral("missing")).toVariant().toStringList();
                if (!missing.isEmpty()) std::printf("  missing: %s\n", qPrintable(missing.join(QStringLiteral(", "))));
                std::printf("  %s, %s\n", extension.value("source").toString() == QLatin1String("managed") ? "Managed" : "Locally managed",
                            qPrintable(extension.value("trust").toString()));
                if (!extension.value("remote_version").toString().isEmpty())
                    std::printf("  Update available: %s %s\n", qPrintable(extension.value("remote_version").toString()),
                                qPrintable(extension.value("release_hold").toString()));
                if (command != QLatin1String("extensions-status")) continue;
                std::printf("  Auto-update: %s\n", extension.value("auto_update").toBool() ? "on" : "off");
                if (!extension.value("auto_update_reason").toString().isEmpty())
                    std::printf("  %s\n", qPrintable(extension.value("auto_update_reason").toString()));
                if (!extension.value("failed_version").toString().isEmpty())
                    std::printf("  Rolled back version: %s (%s)\n", qPrintable(extension.value("failed_version").toString()),
                                qPrintable(extension.value("rollback_reason").toString()));
                const auto pending = extension.value(QStringLiteral("credential_cleanup_pending")).toInteger();
                const auto unindexed = extension.value(QStringLiteral("credential_cleanup_unindexed")).toInteger();
                if (pending || unindexed)
                    std::printf("  credential cleanup pending: %lld slots, %lld unindexed connections\n",
                                static_cast<long long>(pending), static_cast<long long>(unindexed));
                const auto cleanupError = extension.value(QStringLiteral("credential_cleanup_error")).toString();
                if (!cleanupError.isEmpty()) std::printf("  %s\n", qPrintable(cleanupError));
                if (extension.value(QStringLiteral("update_available")).toBool()) {
                    const auto changed = extension.value(QStringLiteral("capabilities_changed"));
                    const auto oldVersion = extension.value(QStringLiteral("approved_version")).toString();
                    std::printf("  update: %s -> %s (capabilities %s)\n",
                        oldVersion.isEmpty() ? "unknown" : qPrintable(oldVersion),
                        qPrintable(extension.value(QStringLiteral("version")).toString()),
                        changed.isNull() ? "unknown" : changed.toBool() ? "changed" : "unchanged");
                }
                for (const auto &item : extension.value(QStringLiteral("readiness")).toArray()) {
                    const auto status = item.toObject();
                    std::printf("  %s\t%s\t%s\t%s\n", qPrintable(status.value(QStringLiteral("capability")).toString()),
                        qPrintable(status.value(QStringLiteral("state")).toString()),
                        qPrintable(status.value(QStringLiteral("connection")).toString()),
                        qPrintable(status.value(QStringLiteral("reason")).toString()));
                }
                for (const auto &item : extension.value(QStringLiteral("connections")).toArray()) {
                    const auto connection = item.toObject();
                    const auto work = connection.value(QStringLiteral("work")).toObject();
                    const auto count = [&work](const QString &key) {
                        const auto field = work.value(key);
                        return field.isDouble() ? QString::number(field.toInteger()) : QStringLiteral("unknown");
                    };
                    const auto wake = work.value(QStringLiteral("next_wake_ms"));
                    const auto state = connection.value(QStringLiteral("retired")).toBool() ? "retired"
                        : connection.value(QStringLiteral("connected")).toBool() ? "connected" : "disconnected";
                    std::printf("  connection=%s\tgeneration=%lld\t%s\tactive=%s\tpending=%s\tunknown=%s\tnext_wake_ms=%s\n",
                        qPrintable(connection.value(QStringLiteral("connection")).toString()),
                        static_cast<long long>(connection.value(QStringLiteral("generation")).toInteger()), state,
                        qPrintable(count(QStringLiteral("active"))), qPrintable(count(QStringLiteral("pending"))),
                        qPrintable(count(QStringLiteral("unknown"))), wake.isDouble() ? qPrintable(QString::number(wake.toInteger())) : "none");
                }
            }
            const auto secrets = response.value(QStringLiteral("secret_storage")).toObject();
            if (command == QLatin1String("extensions-status") && !secrets.isEmpty())
                std::printf("Credential storage: %s (%s)\n", qPrintable(secrets.value(QStringLiteral("backend")).toString()),
                            qPrintable(secrets.value(QStringLiteral("state")).toString()));
            if (values.isEmpty()) std::printf("No extensions found\n");
            if (!response.value(QStringLiteral("storage_ready")).toBool())
                std::printf("Report storage is not ready: %s\n", qPrintable(response.value(QStringLiteral("storage_error")).toString()));
        } else if (response.contains("trust")) {
            std::printf("Installed %s %s (%s)\n", qPrintable(response.value("id").toString()),
                        qPrintable(response.value("version").toString()), qPrintable(response.value("trust").toString()));
            if (response.value(QStringLiteral("review_required")).toBool()) {
                const auto added = response.value(QStringLiteral("added_capabilities")).toVariant().toStringList();
                std::printf("  Review required before activation: %s\n", qPrintable(added.join(QStringLiteral(", "))));
            }
        } else if (command == QLatin1String("extensions-invoke")) {
            std::printf("Action accepted: request %lld\n", static_cast<long long>(response.value(QStringLiteral("request")).toInteger()));
        } else std::printf("Extension change accepted\n");
        return 0;
    }
    if (command == QLatin1String("debug-telemetry-status") || command == QLatin1String("debug-telemetry-set")) {
        std::printf("enabled: %s\n", response.value(QStringLiteral("enabled")).toBool() ? "yes" : "no");
        std::printf("session_id: %s\n", qPrintable(response.value(QStringLiteral("session_id")).toString()));
        std::printf("trace_path: %s\n", qPrintable(response.value(QStringLiteral("trace_path")).toString()));
        std::printf("events_written: %lld\n",
                    static_cast<long long>(response.value(QStringLiteral("events_written")).toInteger()));
        std::printf("events_dropped: %lld\n",
                    static_cast<long long>(response.value(QStringLiteral("events_dropped")).toInteger()));
        std::printf("umber_clients_reporting: %d\n",
                    response.value(QStringLiteral("umber_clients_reporting")).toInt());
        return 0;
    }
    if (command == QLatin1String("debug-telemetry-explain-artwork")) {
        std::printf("session_id: %s  view: %s  tier: %d  inspected: %d  ready: %d  pending: %d  thumbhash_only: %d  fallback: %d\n",
                    qPrintable(response.value(QStringLiteral("session_id")).toString()),
                    qPrintable(response.value(QStringLiteral("view")).toString()),
                    response.value(QStringLiteral("requested_tier")).toInt(),
                    response.value(QStringLiteral("total_inspected")).toInt(),
                    response.value(QStringLiteral("ready_count")).toInt(),
                    response.value(QStringLiteral("pending_count")).toInt(),
                    response.value(QStringLiteral("thumbhash_only_count")).toInt(),
                    response.value(QStringLiteral("fallback_count")).toInt());
        const QJsonArray rows = response.value(QStringLiteral("rows")).toArray();
        for (const auto &v : rows) {
            const QJsonObject row = v.toObject();
            const int highestDiskTier = row.value(QStringLiteral("highest_disk_tier")).toInt();
            const bool extSubjHit = row.value(QStringLiteral("ext_subject_hit")).toBool();
            const int extSubjTier = row.value(QStringLiteral("ext_subject_tier")).toInt();
            const bool provisional = row.value(QStringLiteral("ext_artwork_provisional")).toBool();
            const QString subjUri = row.value(QStringLiteral("ext_subject_uri")).toString();
            QStringList extras;
            if (highestDiskTier > 0) extras.append(QStringLiteral("disk=%1").arg(highestDiskTier));
            if (extSubjHit) extras.append(QStringLiteral("subj=%1").arg(extSubjTier));
            if (provisional) extras.append(QStringLiteral("provisional"));
            if (!subjUri.isEmpty()) extras.append(subjUri);
            std::printf("%4d\t%s\t%s\t%s\t%s%s%s\n",
                        row.value(QStringLiteral("index")).toInt(-1),
                        qPrintable(row.value(QStringLiteral("verdict")).toString()),
                        qPrintable(row.value(QStringLiteral("reason_code")).toString()),
                        qPrintable(row.value(QStringLiteral("title")).toString()),
                        qPrintable(row.value(QStringLiteral("art_key")).toString()),
                        extras.isEmpty() ? "" : "\t",
                        qPrintable(extras.join(QLatin1Char(' '))));
        }
        return 0;
    }
    if (command == QLatin1String("runtime-info")) {
        std::printf("pid: %lld\n", static_cast<long long>(response.value(QStringLiteral("pid")).toInteger()));
        std::printf("mode: %s\n", response.value(QStringLiteral("headless")).toBool() ? "headless" : "desktop");
        std::printf("version: %s\n", qPrintable(response.value(QStringLiteral("version")).toString()));
        std::printf("profile: %s\n", qPrintable(response.value(QStringLiteral("profile")).toString()));
        const QString gen = response.value(QStringLiteral("generation")).toString();
        if (!gen.isEmpty()) {
            std::printf("generation: %s\n", qPrintable(gen));
        }
        std::printf("incarnation: %lld\n", static_cast<long long>(response.value(QStringLiteral("incarnation")).toInteger()));
        std::printf("startup_complete: %s\n", response.value(QStringLiteral("startup_complete")).toBool() ? "yes" : "no");
        std::printf("runtime_socket: %s\n", qPrintable(response.value(QStringLiteral("runtime_socket")).toString()));
        std::printf("connected_clients: %d\n", response.value(QStringLiteral("connected_clients")).toInt());
        std::printf("queue_total_count: %d\n", response.value(QStringLiteral("queue_total_count")).toInt());
        return 0;
    }
    if (command == QLatin1String("runtime-shutdown")) {
        const long long pid = static_cast<long long>(response.value(QStringLiteral("pid")).toInteger());
        if (response.value(QStringLiteral("drained")).toBool()) {
            std::printf("runtime stopped (pid %lld, exit %d)\n", pid, response.value(QStringLiteral("exit_code")).toInt());
        } else {
            std::printf("runtime shutdown requested (pid %lld)\n", pid);
        }
        return 0;
    }
    if (command == QLatin1String("queue")) {
        const QJsonArray tracks = response.value(QStringLiteral("tracks")).toArray();
        const int current = response.value(QStringLiteral("index")).toInt(-1);
        const int offset = response.value(QStringLiteral("offset")).toInt(0);
        const int totalCount = response.value(QStringLiteral("total_count")).toInt(static_cast<int>(tracks.size()));
        const bool sliced = response.value(QStringLiteral("sliced")).toBool(false);
        for (qsizetype i = 0; i < tracks.size(); ++i) {
            const QJsonObject track = tracks.at(i).toObject();
            const int row = track.value(QStringLiteral("index")).toInt(offset + static_cast<int>(i));
            std::printf("%c %3d  %s\n", row == current ? '>' : ' ', row,
                        qPrintable(trackLine(track)));
        }
        if (tracks.isEmpty()) {
            if (sliced && totalCount > 0) {
                std::printf("no queue rows in slice (%d total)\n", totalCount);
            } else {
                std::printf("queue is empty\n");
            }
        } else if (sliced) {
            const int endRow = offset + static_cast<int>(tracks.size()) - 1;
            std::printf("showing rows %d..%d of %d%s\n", offset, endRow, totalCount,
                        response.value(QStringLiteral("has_more")).toBool() ? " (more available)" : "");
        }
        return 0;
    }
    if (command == QLatin1String("scrobble-backfill")) {
        // "status" replies carry BackfillStatus fields directly (no "backfill"
        // key); "cancel" and the service starters reply with {"backfill": ...}.
        if (!response.contains(QStringLiteral("backfill"))) {
            const QString service = response.value(QStringLiteral("service")).toString();
            const bool running = response.value(QStringLiteral("running")).toBool();
            std::printf("service: %s\n", qPrintable(service.isEmpty() ? QStringLiteral("(none)") : service));
            std::printf("running: %s\n", running ? "yes" : "no");
            std::printf("processed: %s\n", qPrintable(QString::number(response.value(QStringLiteral("processed")).toDouble(), 'f', 0)));
            std::printf("stored: %s\n", qPrintable(QString::number(response.value(QStringLiteral("inserted")).toDouble(), 'f', 0)));
            const qint64 reachedTs = static_cast<qint64>(response.value(QStringLiteral("reachedTs")).toDouble());
            if (reachedTs > 0) {
                std::printf("reached: %s\n", qPrintable(formatLocalIsoDateTime(reachedTs)));
            }
            const qint64 total = static_cast<qint64>(response.value(QStringLiteral("totalListens")).toDouble());
            if (total > 0) {
                std::printf("total: %s\n", qPrintable(QString::number(total)));
            }
            const QString message = response.value(QStringLiteral("message")).toString();
            if (!message.isEmpty()) {
                std::printf("message: %s\n", qPrintable(message));
            }
            return 0;
        }
        const QString service = response.value(QStringLiteral("service")).toString();
        const QString state = response.value(QStringLiteral("backfill")).toString(QStringLiteral("started"));
        if (service.isEmpty()) {
            std::printf("%s\n", qPrintable(state));
        } else {
            std::printf("%s: %s\n", qPrintable(service), qPrintable(state));
        }
        return 0;
    }
    if (command == QLatin1String("start-radio") || command == QLatin1String("start-artist-radio")
        || command == QLatin1String("stop-radio") || command == QLatin1String("start-taste-radio")) {
        std::printf("radio: %s\n", qPrintable(response.value(QStringLiteral("radio")).toString()));
        return 0;
    }
    if (command == QLatin1String("start-mix")) {
        std::printf("mix: %s\n", qPrintable(response.value(QStringLiteral("mix")).toString()));
        return 0;
    }
    if (command == QLatin1String("radio-reasons")) {
        printRadioReasons(response);
        return 0;
    }
    // Plain "status" replies carry the canonical track JSON at the top level,
    // while command replies wrap it under response["status"].
    QJsonObject statusObject = response;
    const QJsonObject nestedStatus = response.value(QStringLiteral("status")).toObject();
    if (nestedStatus.value(QStringLiteral("playback")).isObject()
        || nestedStatus.value(QStringLiteral("track")).isObject()) {
        statusObject = nestedStatus;
    }
    printStatus(statusObject);
    return 0;
} catch (const StartupStorage::Failure &failure) {
    return fail(failure.report.summary());
} catch (const StoreGeneration::Refusal &refusal) {
    const QString reason = QString::fromUtf8(refusal.what());
    return fail(refusal.path.isEmpty() ? reason : QStringLiteral("%1 (%2)").arg(reason, refusal.path));
}
