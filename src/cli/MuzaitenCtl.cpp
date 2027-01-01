#include "app/ProfileArguments.h"
#include <cassert>
#include <charconv>
#include <format>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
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
#include "app/LegacyUpgrade.h"
#include "app/RuntimeMain.h"
#include "app/StoreGeneration.h"
#include "core/AllocatorTuning.h"
#include "core/HelperPaths.h"
#include "core/TrackJson.h"
#include "domain/DomainCoordinator.h"
#include "domain/CheckpointRestore.h"
#include "projections/CatalogueSnapshot.h"
#include "reco/SelectedRadioLibrary.h"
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
#include "native/Json.h"
#include "native/Utf8.h"
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include "native/Sockets.h"


#include <algorithm>
#include <array>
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
#include <sys/file.h>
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
namespace nj = muzaiten::native;

bool pathExists(const std::string &p)
{
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(p), ec);
}

std::string absoluteCleanPath(const std::string &p)
{
    if (p.empty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(p), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

std::string envVar(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
}

bool envVarIsSet(const char *name)
{
    return std::getenv(name) != nullptr;
}

std::string takeFirst(std::vector<std::string> &vec)
{
    std::string out = std::move(vec.front());
    vec.erase(vec.begin());
    return out;
}

void removeFirst(std::vector<std::string> &vec)
{
    vec.erase(vec.begin());
}

std::string takeAt(std::vector<std::string> &vec, std::size_t index)
{
    std::string out = std::move(vec[index]);
    vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(index));
    return out;
}

void removeAt(std::vector<std::string> &vec, std::size_t index)
{
    vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(index));
}

std::size_t removeAll(std::vector<std::string> &vec, std::string_view value)
{
    return std::erase(vec, value);
}

std::ptrdiff_t indexOf(const std::vector<std::string> &vec, std::string_view value)
{
    for (std::size_t i = 0; i < vec.size(); ++i) {
        if (vec[i] == value) return static_cast<std::ptrdiff_t>(i);
    }
    return -1;
}

std::string vecValue(const std::vector<std::string> &vec, std::size_t index)
{
    return index < vec.size() ? vec[index] : std::string();
}

std::vector<std::string> sliceVec(const std::vector<std::string> &vec, std::size_t from)
{
    if (from >= vec.size()) return {};
    return std::vector<std::string>(vec.begin() + static_cast<std::ptrdiff_t>(from), vec.end());
}

bool vecContains(const std::vector<std::string> &vec, std::string_view value)
{
    for (const auto &item : vec) {
        if (item == value) return true;
    }
    return false;
}

void sortCaseInsensitive(std::vector<std::string> &vec)
{
    std::ranges::sort(vec, [](const std::string &a, const std::string &b) {
        const std::string la = muzaiten::native::toLowerAscii(a);
        const std::string lb = muzaiten::native::toLowerAscii(b);
        return la != lb ? la < lb : a < b;
    });
}

bool parseInt64Strict(std::string_view text, std::int64_t &out)
{
    std::string_view s = muzaiten::native::trim(text);
    if (s.empty()) return false;
    if (s.front() == '+' && s.size() > 1 && s[1] >= '0' && s[1] <= '9') {
        s.remove_prefix(1);
    }
    std::int64_t val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return false;
    out = val;
    return true;
}

bool parseIntStrict(std::string_view text, int &out)
{
    std::int64_t val = 0;
    if (!parseInt64Strict(text, val)
        || val < std::numeric_limits<int>::min()
        || val > std::numeric_limits<int>::max()) {
        return false;
    }
    out = static_cast<int>(val);
    return true;
}

bool parseDoubleStrict(std::string_view text, double &out)
{
    std::string_view s = muzaiten::native::trim(text);
    if (s.empty()) return false;
    if (s.front() == '+' && s.size() > 1 && ((s[1] >= '0' && s[1] <= '9') || s[1] == '.')) {
        s.remove_prefix(1);
    }
    double val = 0.0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return false;
    out = val;
    return true;
}

std::string homeDirPath()
{
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return std::string(home);
    }
    if (const passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] == '/') {
        return std::string(pw->pw_dir);
    }
    return {};
}

std::string findExecutableInPath(const std::string &name)
{
    const std::string target = name;
    if (target.empty()) return {};
    const auto isExecFile = [](const std::filesystem::path &candidate) {
        struct stat st{};
        return ::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0;
    };
    if (target.find('/') != std::string::npos) {
        std::filesystem::path p(target);
        return isExecFile(p) ? p.string() : std::string{};
    }
    const char *pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || pathEnv[0] == '\0') return {};
    std::string_view remaining(pathEnv);
    while (!remaining.empty()) {
        const size_t sep = remaining.find(':');
        const std::string_view dir = (sep == std::string_view::npos) ? remaining : remaining.substr(0, sep);
        const std::filesystem::path candidate = (dir.empty() ? std::filesystem::path(".") : std::filesystem::path(dir)) / target;
        if (isExecFile(candidate)) {
            return candidate.string();
        }
        if (sep == std::string_view::npos) break;
        remaining.remove_prefix(sep + 1);
    }
    return {};
}

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string currentLocalDateCompact()
{
    const std::time_t now = std::time(nullptr);
    struct tm local{};
    ::localtime_r(&now, &local);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
    return std::string(buf);
}

std::string formatLocalIsoDateTime(std::int64_t epochSecs)
{
    const std::time_t t = static_cast<std::time_t>(epochSecs);
    struct tm local{};
    ::localtime_r(&t, &local);
    char buf[80]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min, local.tm_sec);
    return std::string(buf);
}

bool startDetachedNullIo(const std::string &executable, std::int64_t &outPid)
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
    outPid = static_cast<std::int64_t>(grand);
    return true;
}

constexpr int connectTimeoutMs = 2000;
constexpr int replyTimeoutMs = 5000;
constexpr int radioStartServerTimeoutMs = 30000;
constexpr int radioStartClientTimeoutMs = 35000;
constexpr int semanticQueryTimeoutMs = 10 * 60 * 1000;
constexpr int releaseTimeoutMs = 2 * 60 * 1000;
// The player ends a release download itself after ten minutes, then installs it.
constexpr int releaseDownloadTimeoutMs = 10 * 60 * 1000 + releaseTimeoutMs;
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
        "  legacy-bridge upgrade [--check]  move a closed old library to the new storage\n"
        "      --check               report what would happen and the space needed, change nothing\n"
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
        "  quit [--wait] [--force]  close the desktop or force this profile to stop\n"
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

// Only the two verified values pass through; anything else reads as unverified.
std::string extensionTrust(const Json &value)
{
    const std::string trust = nj::getString(value, "trust");
    return trust == "first-party" || trust == "third-party" ? trust : std::string("Unverified");
}

// Keeps text declared by an extension from starting a report line of its own.
std::string singleLine(std::string text)
{
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto byte = [&](std::size_t at) { return at < text.size() ? static_cast<unsigned char>(text[at]) : 0; };
        const bool c0 = byte(i) < 0x20 || byte(i) == 0x7f;
        const bool c1 = byte(i) == 0xc2 && byte(i + 1) >= 0x80 && byte(i + 1) <= 0x9f;
        const bool separator = byte(i) == 0xe2 && byte(i + 1) == 0x80 && (byte(i + 2) == 0xa8 || byte(i + 2) == 0xa9);
        if (c0 || c1 || separator) text.replace(i, separator ? 3 : c1 ? 2 : 1, 1, ' ');
    }
    return text;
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

std::string formatSeconds(double seconds)
{
    const int total = static_cast<int>(std::lround(std::max(0.0, seconds)));
    return std::format("{}:{:02}", total / 60, total % 60);
}

std::string formatSampleRate(int hz)
{
    if (hz <= 0) {
        return {};
    }
    std::string khz = std::format("{:.1f}", hz / 1000.0);
    if (khz.ends_with(".0")) {
        khz.resize(khz.size() - 2);
    }
    return khz + "kHz";
}

std::string starsText(int rating0To100)
{
    // Mirror the in-app convention: 20 points per star, halves shown as ½.
    const int halves = (rating0To100 + 5) / 10;
    std::string out;
    for (int i = 0; i < halves / 2; ++i) {
        out += "★";
    }
    if (halves % 2 != 0) {
        out += "½";
    }
    return out.empty() ? "unrated" : out;
}

void printStatus(const Json &status)
{
    // Canonical track JSON: the player state lives under "playback", the tags
    // under "track", and ratings under "library".
    const Json playback = nj::getObjectOrEmpty(status, "playback");
    const Json track = nj::getObjectOrEmpty(status, "track");
    const Json library = nj::getObjectOrEmpty(status, "library");
    const std::string title = nj::getString(track, "title");
    const std::string artist = nj::getString(track, "artist");
    const std::string album = nj::getString(track, "album");

    const std::string errorCode = nj::getString(playback, "error_code");
    const std::string errorText = nj::getString(playback, "error");
    const auto printErrorLine = [&]() {
        if (errorCode.empty() && errorText.empty()) return;
        if (!errorText.empty() && !errorCode.empty() && errorText != errorCode) {
            std::printf("error: %s (%s)\n", (errorText).c_str(), (errorCode).c_str());
        } else {
            std::printf("error: %s\n", (!errorText.empty() ? errorText : errorCode).c_str());
        }
    };

    if (title.empty() && artist.empty()) {
        std::printf("%s\n", (nj::getString(playback, "state", "stopped")).c_str());
        printErrorLine();
        return;
    }
    std::printf("%s: %s - %s%s\n",
                (nj::getString(playback, "state")).c_str(),
                (artist.empty() ? "?" : artist).c_str(),
                (title).c_str(),
                (album.empty() ? std::string() : std::format(" [{}]", album)).c_str());
    std::printf("%s/%s  vol %d%%  rating %s\n",
                (formatSeconds(nj::getDouble(playback, "elapsed"))).c_str(),
                (formatSeconds(nj::getDouble(playback, "duration"))).c_str(),
                static_cast<int>(nj::getDouble(playback, "volume")),
                (starsText(nj::getInt(library, "effective_rating", -1))).c_str());

    // Tech/quality line, when the scanned audio props are available (muzaiten
    // populates them; plain MPRIS sources leave them out).
    const Json audio = nj::getObjectOrEmpty(status, "audio");
    const std::string codec = nj::getString(audio, "codec");
    const int bitDepth = nj::getInt(audio, "bit_depth");
    const int bitrate = nj::getInt(audio, "bitrate_kbps");
    std::vector<std::string> quality;
    if (!nj::getBool(audio, "verified", true))
        quality.push_back("Quality unverified");
    if (!codec.empty()) {
        quality.push_back(codec);
    }
    std::string rateDepth = formatSampleRate(nj::getInt(audio, "sample_rate_hz"));
    if (bitDepth > 0) {
        rateDepth += (rateDepth.empty() ? std::string() : "/") + std::format("{}bit", bitDepth);
    }
    if (!rateDepth.empty()) {
        quality.push_back(rateDepth);
    }
    if (bitrate > 0) {
        quality.push_back(std::format("~{}kbps", bitrate));
    }
    if (!quality.empty()) {
        std::printf("%s\n", joinStd(quality, "  ").c_str());
    }

    // Only an output that needs attention earns a line.
    const Json output = nj::getObjectOrEmpty(status, "output");
    const std::string route = nj::getString(output, "route");
    std::string preferred = nj::getString(output, "preferred_label");
    if (preferred.empty()) {
        preferred = nj::getString(output, "preferred");
    }
    if (route == "waiting") {
        std::printf("output: waiting for %s\n", (preferred).c_str());
    } else if (route == "fallback") {
        std::printf("output: %s missing, playing through the system output\n", (preferred).c_str());
    } else if (route == "unsupported") {
        std::printf("output: %s cannot use the chosen output\n",
                    (nj::getString(output, "transport")).c_str());
    }
    printErrorLine();
}

// Returns -1 on parse failure. Accepts "90", "1:30"; a leading +/- marks the
// value relative (sign kept, `relative` set).
bool parseTime(std::string text, double &seconds, bool &relative)
{
    relative = text.starts_with('+') || text.starts_with('-');
    const double sign = text.starts_with('-') ? -1.0 : 1.0;
    if (relative) {
        text.erase(0, 1);
    }
    if (text.contains(':')) {
        const auto parts = muzaiten::native::split(text, ':');
        if (parts.size() != 2 || parts[0].starts_with('+') || parts[0].starts_with('-')
            || parts[1].starts_with('+') || parts[1].starts_with('-')) {
            return false;
        }
        double mins = 0.0;
        double secs = 0.0;
        const bool okMin = parseDoubleStrict(parts[0], mins);
        const bool okSec = parseDoubleStrict(parts[1], secs);
        if (!okMin || !okSec || !std::isfinite(mins) || !std::isfinite(secs) || mins < 0.0 || secs < 0.0 || secs >= 60.0) {
            return false;
        }
        seconds = sign * (mins * 60.0 + secs);
        return std::isfinite(seconds);
    }
    double raw = 0.0;
    if (!parseDoubleStrict(text, raw) || !std::isfinite(raw)) {
        return false;
    }
    seconds = sign * raw;
    return std::isfinite(seconds);
}

std::string trackLine(const Json &track)
{
    const std::string artist = nj::getString(track, "artist");
    const std::string album = nj::getString(track, "album");
    std::string line = std::format("{} - {}", artist.empty() ? "?" : artist, nj::getString(track, "title"));
    if (!album.empty()) {
        line += std::format(" [{}]", album);
    }
    const double duration = nj::getDouble(track, "duration");
    if (duration > 0) {
        line += std::format("  {}", formatSeconds(duration));
    }
    return line;
}

// Set once --json is known, before any command can fail.
bool jsonErrors = false;

int failPlain(const std::string &message)
{
    std::fprintf(stderr, "muzaiten: %s\n", (message).c_str());
    return 1;
}

int fail(const std::string &message)
{
    if (!jsonErrors) return failPlain(message);
    std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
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

std::string searchHumanLine(const Search::SearchRecord &r)
{
    const std::string artist = r.artistName.empty() ? "?" : r.artistName;
    std::string line = std::format("{} - {}", artist, r.title);
    if (!r.albumTitle.empty()) {
        line += std::format(" [{}]", r.albumTitle);
    }
    if (!r.date.empty()) {
        line += std::format(" ({})", r.date);
    }
    if (r.durationMs > 0) {
        line += std::format("  {}", formatSeconds(static_cast<double>(r.durationMs) / 1000.0));
    }
    return line;
}

std::string featuresDbPath()
{
    return StoreGeneration::process().features();
}

Json featureStatusJson(const std::string &path, bool found, bool open, const FeatureStore::Status &status,
                       int schemaVersion, const std::string &message = {})
{
    Json object{
        {"path", path},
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
    if (!message.empty()) {
        object["message"] = message;
    }
    return object;
}

std::vector<std::string> mediaTagsForPath(const Database &db, const std::string &path)
{
    std::vector<std::string> media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (const auto &[k, vals] : metadata.tags) {
        if (muzaiten::native::equalsIgnoreCaseAscii(k, "MEDIA")) {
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

std::vector<DuplicateMember> duplicateMembers(Database &db, const FeatureStore &features,
                                          std::int64_t groupId, const std::string &pinnedPath,
                                          const SelectedRadioLibrary::Files *selected = nullptr,
                                          const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    std::vector<DuplicateMember> members;
    const std::vector<std::string> paths = features.pathsInGroup(groupId);
    members.reserve(static_cast<std::ptrdiff_t>(paths.size()));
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
    const std::vector<DuplicateMember> members = duplicateMembers(db, features, groupId, pinnedPath, files, snapshot);
    if (members.empty()) {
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
    return members.front();
}

std::vector<SemanticSearchResult> rankSemanticMatches(const std::vector<float> &queryVector,
                                                  FeatureStore &features,
                                                  Database &db,
                                                  int limit,
                                                  std::string *error,
                                                  const CoreStore *core,
                                                  const SelectedRadioLibrary::Files &files,
                                                  const SelectedRadioLibrary::SnapshotHandle *snapshot = nullptr)
{
    const int maxCandidates = static_cast<int>(std::max<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(limit) * 20, 500));
    std::size_t embeddingCount = 0;
    const auto ranked = features.rankSemantic(queryVector, maxCandidates, &embeddingCount);
    if (embeddingCount == 0) {
        if (error != nullptr) {
            *error = "features.sqlite has no active embeddings; run muzaiten features refresh --semantic";
        }
        return {};
    }
    if (ranked.empty()) {
        if (error != nullptr) {
            *error = std::format("features.sqlite has no embeddings matching query dimension {}", queryVector.size());
        }
        return {};
    }

    const bool useSnapshot = core != nullptr && snapshot != nullptr && snapshot->snapshot != nullptr && !snapshot->hasBridged;
    const std::unordered_map<std::int64_t, std::string> pins = core ? std::unordered_map<std::int64_t, std::string>{} : db.contentGroupPins();
    std::vector<SemanticSearchResult> results;
    results.reserve(static_cast<std::ptrdiff_t>(std::min<std::size_t>(static_cast<std::size_t>(limit), ranked.size())));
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
        if (static_cast<int>(results.size()) >= limit) {
            break;
        }
    }
    if (results.empty() && error != nullptr) {
        *error = "semantic search found embeddings, but no matching groups are present in library.sqlite";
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

std::string qualitySummary(const DuplicateMember &member)
{
    std::vector<std::string> parts;
    if (!member.track.codec.empty()) {
        parts.push_back(member.track.codec);
    }
    if (member.track.bitDepth > 0 || member.track.sampleRateHz > 0) {
        std::string rateDepth;
        if (member.track.bitDepth > 0) {
            rateDepth += std::format("{}bit", member.track.bitDepth);
        }
        if (member.track.sampleRateHz > 0) {
            if (!rateDepth.empty()) {
                rateDepth += '/';
            }
            rateDepth += std::format("{}Hz", member.track.sampleRateHz);
        }
        parts.push_back(rateDepth);
    }
    if (member.track.bitrateKbps > 0) {
        parts.push_back(std::format("{}kbps", member.track.bitrateKbps));
    }
    if (!member.mediaTags.empty()) {
        parts.push_back(std::format("MEDIA={}", joinStd(member.mediaTags, "|")));
    }
    parts.push_back(std::format("score={}", member.qualityScore));
    return joinStd(parts, " ");
}

std::string oneLine(const std::string &value)
{
    std::string v = value;
    for (char &ch : v) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }
    return v;
}

bool hasNonAscii(const std::string &s)
{
    for (const unsigned char c : s) {
        if (c > 127) {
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
        genreWidth = std::max(genreWidth, static_cast<int>(row.genre.size()));
        canonicalWidth = std::max(canonicalWidth, static_cast<int>(row.canonical.size()));
        sampleWidth = std::max(sampleWidth, static_cast<int>(joinStd(row.sampleArtists, ", ").size()));
    }

    muzaiten::core::ConsoleWriter out(stdout);
    out << "genre-report: " << rows.size() << " genres, " << taggedTrackTotal << " tagged tracks\n";
    out << std::format("{:<{}}  {:>6}  {:>6}  {:<{}}  {:<8}  {:<{}}  {}\n",
                       "genre", genreWidth,
                       "df",
                       "idf",
                       "canonical", canonicalWidth,
                       "status",
                       "sample_artists", sampleWidth,
                       "flags");
    for (const GenreCuration::ReportRow &row : rows) {
        out << std::format("{:<{}}  {:6}  {:6.3f}  {:<{}}  {:<8}  {:<{}}  {}\n",
                           row.genre, genreWidth,
                           row.df,
                           row.idf,
                           row.canonical, canonicalWidth,
                           row.status,
                           joinStd(row.sampleArtists, ", "), sampleWidth,
                           joinStd(row.flags, ","));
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
            << std::format("{:.6f}", row.idf) << '\t'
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

    if (!nj::getBool(response, "active")) {
        out << "radio: inactive\n";
        return;
    }

    const std::string kind = nj::getString(response, "kind", "radio");
    const Json picks = nj::getArrayOrEmpty(response, "picks");
    out << "radio: " << (kind.empty() ? "active" : kind)
        << " (" << static_cast<std::ptrdiff_t>(picks.size()) << " explained picks)\n";
    for (size_t i = 0; i < picks.size(); ++i) {
        const Json &pick = picks.at(i);
        const std::string path = nj::getString(pick, "path");
        const std::string artist = nj::getString(pick, "artist");
        const std::string title = nj::getString(pick, "title");
        std::string label = path;
        if (!artist.empty() || !title.empty()) {
            label = std::format("{} - {}", artist.empty() ? "?" : artist, title.empty() ? "?" : title);
        }
        out << std::format("{:3}. {}\n", static_cast<int>(i + 1), label);
        if (label != path && !path.empty()) {
            out << "    " << path << '\n';
        }
        const std::string sentence = nj::getString(pick, "sentence");
        if (!sentence.empty()) {
            out << "    " << sentence << '\n';
        }
        const std::string breakdown = nj::getString(pick, "breakdown");
        if (!breakdown.empty()) {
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

std::string prettyJson(std::string_view json)
{
    const auto document = muzaiten::native::parseJson(json);
    return document ? muzaiten::native::trimUnicode(muzaiten::native::dumpJson(*document, 4)) : std::string();
}

bool parseWeightsForCli(std::string_view json, TrackScorer::Weights *weights, std::string *error)
{
    std::string parseError;
    const TrackScorer::Weights parsed = TrackScorer::weightsFromJson(json, &parseError);
    if (!parseError.empty()) {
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

    std::string legacyWeights;
    const std::string libraryPath = generation.library().path();
    if (pathExists(libraryPath)) {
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
    if (pathExists(RadioProfileStore::storagePath())) {
        return profiles->load();
    }
    std::string legacyWeights;
    const std::string libraryPath = generation.library().path();
    if (pathExists(libraryPath)) {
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
    std::vector<std::string> keys = nj::objectKeys(active);
    for (const std::string &key : nj::objectKeys(suggested)) {
        if (!(std::ranges::find(keys, key) != keys.end())) {
            keys.push_back(key);
        }
    }
    sortCaseInsensitive(keys);

    Json diff = Json::object();
    for (const std::string &key : keys) {
        const std::string keyStr = key;
        const Json *activePtr = nj::findField(active, keyStr);
        const Json *suggestedPtr = nj::findField(suggested, keyStr);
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
                          const std::string &profileName,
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
        out << std::format("{:<14}  {:10.3f}  {:8.3f}  {:8.3f}  {:9.3f}  {:7}\n",
                           row.componentName,
                           row.multiplier,
                           row.defaultWeight,
                           activeWeight,
                           row.suggestedWeight,
                           row.nonZeroSamples);
    }

    out << "suggested weights:\n" << prettyJson(learned.suggestedWeightsJson) << '\n';
    const Json diff = weightsDiffJson(activeJson, learned.suggestedWeightsJson);
    out << "diff vs active:\n";
    if (diff.empty()) {
        out << "  (none)\n";
    } else {
        for (const auto &[key, row] : diff.items()) {
            out << "  " << key << ": "
                << std::format("{:.6f}", nj::getDouble(row, "active"))
                << " -> "
                << std::format("{:.6f}", nj::getDouble(row, "suggested"))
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

// A running app keeps its own copy of the radio profiles and writes all of
// them at its next change, so a profile written beside it would be lost.
bool holdClosedApp(const StoreGeneration &generation, std::optional<muzaiten::native::LockFile> &lock,
                   std::string &error)
{
    const std::string stateDir = AppPaths::stateDir(generation.profile(), true);
    if (!muzaiten::native::ensureDir(std::filesystem::path(stateDir))) {
        error = "Could not prepare the muzaiten state directory";
        return false;
    }
    lock.emplace(std::filesystem::path(IpcSocket::lockPath(stateDir)));
    lock->setKernelOwnership();
    if (!lock->tryLock()) {
        error = "Close the running muzaiten app before changing radio profiles";
        return false;
    }
    return true;
}

int runRadioLearn(std::vector<std::string> arguments, bool json)
{
    bool dryRun = false;
    int minSamples = 200;
    for (int i = 0; i < static_cast<int>(arguments.size()); ++i) {
        const std::string word = arguments.at(i);
        if (word == "--dry-run") {
            dryRun = true;
        } else if (word == "--min-samples") {
            if (i + 1 >= static_cast<int>(arguments.size()) || !parseIntStrict(arguments.at(++i), minSamples) || minSamples <= 0) {
                return fail("radio-learn --min-samples needs a positive number");
            }
        } else if (word.starts_with("--")) {
            return fail(std::format("unknown radio-learn option \"{}\"", word));
        } else {
            return fail("radio-learn does not take positional arguments");
        }
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    const auto history = generation.history(!selected);
    const std::string historyPath = history.path();
    if (!selected && !pathExists(historyPath)) {
        return fail(std::format("history database not found at {}", historyPath));
    }

    std::optional<muzaiten::native::LockFile> closedApp;
    std::string lockError;
    if (!dryRun && !holdClosedApp(generation, closedApp, lockError)) {
        return fail(lockError);
    }
    RadioProfileStore profiles;
    if (!loadRadioProfiles(generation, &profiles)) {
        return fail("could not load radio profiles");
    }
    const std::string activeJson = activeWeightsJson(profiles);
    std::string activeError;
    const TrackScorer::Weights activeWeights = TrackScorer::weightsFromJson(activeJson, &activeError);
    if (!activeError.empty()) {
        return fail(activeError);
    }

    WeightLearnerData::LoadResult load;
    if (selected) {
        const auto snapshot = HistoryStore::open(*selected);
        if (!snapshot) return fail(snapshot.error().detail);
        load = WeightLearnerData::loadSamples(*snapshot);
    } else {
        load = WeightLearnerData::loadSamplesFromFile(history);
    }
    if (!load.error.empty()) {
        return fail(load.error);
    }

    WeightLearner::Options options;
    options.minSamples = minSamples;
    options.minPositiveLabels = minSamples == 200 ? 20 : std::max(1, minSamples / 10);
    // Asking for fewer picks than usual accepts a weaker suggestion.
    options.requireEvidence = minSamples >= WeightLearner::Options{}.minSamples;
    const WeightLearner::Result learned = WeightLearner::learn(load.samples, options);
    if (!learned.ok) {
        return fail(learned.error);
    }

    std::string profileName;
    if (!dryRun) {
        profileName = std::format("learned-{}", currentLocalDateCompact());
        RadioProfile learnedProfile = profiles.activeProfile();
        learnedProfile.weights = learned.suggestedWeights;
        learnedProfile.origin = RadioProfile::Origin::Learned;
        if (!profiles.saveProfile(profileName, learnedProfile) || !profiles.save()) {
            return fail("could not save radio profile");
        }
    }

    if (json) {
        muzaiten::core::ConsoleWriter out(stdout);
        out << nj::dumpJson(Json{
            {"ok", true},
            {"dry_run", dryRun},
            {"profile", profileName.empty() ? Json(nullptr) : Json(profileName)},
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

int runRadioTaste(std::vector<std::string> arguments)
{
    if (arguments.empty()) {
        return fail("radio-taste needs export, import, list or remove.");
    }
    const std::string verb = takeFirst(arguments);
    std::string error;
    if (verb == "list" || verb == "remove") {
        if (verb == "remove") {
            if (arguments.size() != 1) return fail("radio-taste remove needs one seed name.");
            StoreGeneration::process();
            if (!TasteProfiles::remove(arguments.front(), &error)) {
                return fail(error.empty() ? "radio-taste remove needs one seed name." : error);
            }
            return 0;
        }
        if (!arguments.empty()) {
            return fail("radio-taste list takes no arguments.");
        }
        StoreGeneration::process();
        std::map<std::string, TasteProfile> profiles;
        if (!TasteProfiles::load(&profiles, &error)) {
            return fail(error);
        }
        muzaiten::core::ConsoleWriter out(stdout);
        for (const auto &[k, v] : profiles) {
            out << k << '\n';
        }
        return 0;
    }
    const bool exporting = verb == "export";
    if (!exporting && verb != "import") {
        return fail("Unknown radio-taste verb.");
    }
    bool optIn = false;
    bool dryRun = false;
    bool replace = false;
    bool decades = false;
    std::string name;
    std::vector<std::string> files;
    for (int i = 0; i < static_cast<int>(arguments.size()); ++i) {
        const std::string word = arguments.at(i);
        if (word == "--dry-run") {
            dryRun = true;
        } else if (word == "--replace") {
            replace = true;
        } else if (exporting && word == "--opt-in") {
            optIn = true;
        } else if (exporting && word == "--decades") {
            decades = true;
        } else if (!exporting && word == "--name" && i + 1 < static_cast<int>(arguments.size())) {
            name = arguments.at(++i);
            if (name.starts_with("--")) {
                return fail("radio-taste import --name needs a seed name.");
            }
        } else if (word.starts_with("--")) {
            return fail(std::format("Unknown radio-taste option: {}.", word));
        } else {
            files.push_back(word);
        }
    }
    if (files.size() != 1 || files.front().empty() || (!exporting && !TasteProfiles::validName(name))) {
        return fail("radio-taste needs one local file; import also needs --name <seed>.");
    }
    TasteProfile profile;
    if (exporting) {
        if (!optIn) {
            return fail("Taste export requires explicit opt-in on every invocation: --opt-in.");
        }
        const auto generation = StoreGeneration::process();
        if (!TasteProfiles::fromLibrary(generation.library(), generation.features(), optIn,
                                       decades, &profile, &error, generation.selectedCore().get())) {
            return fail(error);
        }
    } else {
        StoreGeneration::process();
        if (!TasteProfiles::read(files.front(), &profile, &error)) return fail(error);
    }
    std::string preview;
    if (!TasteProfiles::encode(profile, &preview, &error)) {
        return fail(error);
    }
    muzaiten::core::ConsoleWriter out(stdout);
    out << preview;
    out.flush();
    // The preview is the result on stdout, so later errors stay on stderr.
    muzaiten::core::ConsoleWriter diagnostics(stderr);
    diagnostics << TasteProfiles::contentsDescription() << '\n';
    diagnostics.flush();
    if (exporting) {
        if (!dryRun && !TasteProfiles::write(files.front(), preview, replace, &error)) {
            return failPlain(error);
        }
    } else if (!TasteProfiles::importProfile(name, profile, replace, dryRun, &error)) {
        return failPlain(error);
    }
    diagnostics << (dryRun ? "Preview only; no file or seed saved.\n"
                          : exporting ? "Taste file saved locally.\n" : "Taste seed imported; selection is unchanged.\n");
    return 0;
}

int runRadioProfileExchange(const std::string &verb, std::vector<std::string> arguments, bool json)
{
    const bool exporting = verb == "export";
    bool dryRun = false;
    bool replace = false;
    bool allowLearned = false;
    std::string profileName;
    std::vector<std::string> files;
    for (int i = 0; i < static_cast<int>(arguments.size()); ++i) {
        const std::string word = arguments.at(i);
        if (word == "--replace") {
            replace = true;
        } else if (!exporting && word == "--dry-run") {
            dryRun = true;
        } else if (exporting && word == "--allow-learned") {
            allowLearned = true;
        } else if (exporting && word == "--profile") {
            if (++i >= static_cast<int>(arguments.size()) || muzaiten::native::trimUnicode(arguments.at(i)).empty()
                || arguments.at(i).starts_with("--")) {
                return fail("radio-weights export --profile needs a profile name");
            }
            profileName = arguments.at(i);
        } else if (word.starts_with("--")) {
            return fail(std::format("unknown radio-weights {} option: {}", verb, word));
        } else {
            files.push_back(word);
        }
    }
    if (files.size() != 1 || files.front().empty()) {
        return fail(std::format("radio-weights {} needs exactly one local file", verb));
    }
    RadioProfile profile;
    std::string error;
    if (!exporting && !RadioProfileExchange::read(files.front(), &profile, &error)) {
        return fail(error);
    }
    const auto generation = StoreGeneration::process();
    std::optional<muzaiten::native::LockFile> closedApp;
    if (!exporting && !dryRun && !holdClosedApp(generation, closedApp, error)) {
        return fail(error);
    }
    RadioProfileStore profiles;
    if (!loadRadioProfilesForExchange(generation, &profiles)) {
        return fail("could not load radio profiles");
    }
    bool exists = false;
    if (exporting) {
        if (profileName.empty()) {
            profileName = profiles.activeProfileName();
        }
        const std::string profileNameStd = profileName;
        const auto it = std::find_if(profiles.profiles().cbegin(), profiles.profiles().cend(),
                                    [&profileNameStd](const RadioProfile &entry) { return entry.name == profileNameStd; });
        if (it == profiles.profiles().cend()) {
            return fail(std::format("radio-weights profile not found: {}", profileName));
        }
        profile = *it;
        if (!RadioProfileExchange::write(files.front(), profile, allowLearned, replace, &error)) {
            return fail(error);
        }
    } else {
        exists = std::any_of(profiles.profiles().cbegin(), profiles.profiles().cend(),
                             [&profile](const RadioProfile &entry) { return entry.name == profile.name; });
        if (!profiles.importProfile(profile, replace, dryRun, &error)) {
            return fail(error);
        }
    }
    std::string preview;
    RadioProfileExchange::encode(profile, true, &preview, &error);
    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << nj::dumpJson(Json{
            {"ok", true},
            {"action", verb},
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

int runRadioWeights(std::vector<std::string> arguments, bool json)
{
    if (arguments.empty()) {
        return fail("radio-weights needs a verb: get, set, save, apply, list, or remove");
    }
    const std::string verb = takeFirst(arguments);
    if (verb == "export" || verb == "import") {
        return runRadioProfileExchange(verb, arguments, json);
    }
    const std::unordered_set<std::string> validVerbs{
        "get",
        "set",
        "save",
        "apply",
        "list",
        "remove",
    };
    if (!validVerbs.contains(verb)) {
        return fail("radio-weights verb must be get, set, save, apply, list, or remove");
    }
    if ((verb == "get" || verb == "list") && !arguments.empty()) {
        return fail(std::format("radio-weights {} does not take arguments", verb));
    }
    if ((verb == "save" || verb == "apply" || verb == "remove")
        && arguments.size() != 1) {
        return fail(std::format("radio-weights {} needs exactly one profile name", verb));
    }
    if (verb == "set" && arguments.size() != 1) {
        return fail("radio-weights set needs exactly one JSON object");
    }
    const auto generation = StoreGeneration::process();
    std::optional<muzaiten::native::LockFile> closedApp;
    std::string lockError;
    if (verb != "get" && verb != "list" && !holdClosedApp(generation, closedApp, lockError)) {
        return fail(lockError);
    }
    RadioProfileStore profiles;
    if (!loadRadioProfiles(generation, &profiles)) {
        return fail("could not load radio profiles");
    }

    muzaiten::core::ConsoleWriter out(stdout);

    if (verb == "get") {
        const std::string active = activeWeightsJson(profiles);
        if (json) {
            out << nj::dumpJson(Json{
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

    if (verb == "list") {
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
            out << nj::dumpJson(array) << '\n';
        } else {
            for (const RadioProfile &profile : profiles.profiles()) {
                out << (profile.name == profiles.activeProfileName() ? "* " : "  ")
                    << profile.name << '\t' << profile.modifiedAtUtc << '\n';
            }
        }
        return 0;
    }

    if (verb == "set") {
        const std::string raw = arguments.front();
        TrackScorer::Weights weights;
        std::string error;
        if (!parseWeightsForCli(raw, &weights, &error)) {
            return fail(error);
        }
        RadioProfile activeProfile = profiles.activeProfile();
        activeProfile.weights = weights;
        if (!profiles.previewActiveProfile(activeProfile)
            || !profiles.commitActivePreview()
            || !profiles.save()) {
            return fail("could not save radio profile");
        }
        const std::string compact = TrackScorer::weightsToJson(weights);
        if (json) {
            out << nj::dumpJson(Json{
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

    const std::string profileName = muzaiten::native::trimUnicode(arguments.front());
    if (profileName.empty()) {
        return fail(std::format("radio-weights {} needs a non-empty profile name", verb));
    }

    if (verb == "save") {
        const std::string snapshot = activeWeightsJson(profiles);
        if (!profiles.saveProfile(profileName, profiles.activeProfile()) || !profiles.save()) {
            return fail("could not save radio profile");
        }
        if (json) {
            out << nj::dumpJson(Json{
                {"ok", true},
                {"action", "save"},
                {"name", profileName},
                {"weights", jsonObjectFromBytes(snapshot)},
            }) << '\n';
        } else {
            out << "radio-weights: saved profile " << profileName << '\n';
        }
        return 0;
    }

    if (verb == "apply") {
        if (!profiles.setActiveProfileName(profileName)) {
            return fail(std::format("radio-weights profile not found: {}", profileName));
        }
        if (!profiles.save()) {
            return fail("could not save radio profile");
        }
        if (json) {
            out << nj::dumpJson(Json{
                {"ok", true},
                {"action", "apply"},
                {"name", profileName},
                {"active", jsonObjectFromBytes(activeWeightsJson(profiles))},
                {"takes_effect", "next application launch"},
            }) << '\n';
        } else {
            out << "radio-weights: selected profile " << profileName
                << "; takes effect on next application launch\n";
        }
        return 0;
    }

    if (profileName == "Default") {
        return fail("radio-weights cannot remove the Default profile");
    }
    if (!profiles.deleteProfile(profileName)) {
        return fail(std::format("radio-weights profile not found: {}", profileName));
    }
    if (!profiles.save()) {
        return fail("could not save radio profile");
    }
    if (json) {
        out << nj::dumpJson(Json{
            {"ok", true},
            {"action", "remove"},
            {"name", profileName},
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
std::string pickerRecord(const Search::SearchRecord &r)
{
    const std::string artist = oneLine(r.artistName.empty() ? "Unknown Artist" : r.artistName);
    const std::string album  = oneLine(r.albumTitle.empty() ? "Unknown Album" : r.albumTitle);
    const std::string title  = oneLine(r.title.empty() ? r.filename : r.title);
    const std::string path   = oneLine(r.path);

    // ♪ and ▸ render one column wide, 💿 and 📁 two — so the narrow ones get an
    // extra space to align the text column across all rows (cf. ndl's
    // align_prefixes). The dim reading line is indented to match.
    std::string block = path + '\n';                                 // line 1: hidden, for actions
    block += std::format("\033[36m♪  {}\033[0m\n", artist);            // cyan
    block += std::format("\033[33m💿 {}\033[0m", album);               // yellow
    if (!r.date.empty()) {
        block += std::format(" \033[90m({})\033[0m", oneLine(r.date));
    }
    block += '\n';
    block += std::format("\033[32m▸  {}\033[0m", title);               // green
    if (r.durationMs > 0) {
        block += std::format(" \033[90m[{}]\033[0m", formatSeconds(static_cast<double>(r.durationMs) / 1000.0));
    }
    block += '\n';
    block += std::format("\033[90m📁 {}\033[0m", path);                // dim path (searchable)

    if (hasNonAscii(title + artist + album)) {
        std::string norm = oneLine(r.normTitle + ' ' + r.normArtist + ' ' + r.normAlbum);
        std::ranges::replace(norm, Search::Fold::kSegmentSeparator, ' ');
        if (!muzaiten::native::trimUnicode(norm).empty()) {
            block += std::format("\n\033[90m   {}\033[0m", norm);      // dim romaji reading, aligned
        }
    }

    std::string bytes = block;
    bytes.push_back('\0');
    return bytes;
}

// Interactive fzf picker over the whole library. fzf does the fuzzy matching
// (against our pre-folded field), so romaji finds kanji; Return queues the
// selection, Alt-Return plays it — both via `muzaiten enqueue` over IPC.
// fzf is launched before the index loads and records are streamed in, so the
// TUI appears instantly and fills progressively.
int runPicker(const std::string &fzfPath, bool fuzzy, bool refresh)
{
    const auto generation = StoreGeneration::process();
    const auto library = generation.library();
    const std::string libraryPath = library.path();
    if (!pathExists(libraryPath)) {
        return fail(std::format("library database not found at {}", libraryPath));
    }
    const auto shellQuote = [](const std::string &value) {
        std::string escaped;
        escaped.reserve(value.size() + 2);
        escaped.push_back('\'');
        for (char c : value) {
            if (c == '\'') escaped.append("'\\''");
            else escaped.push_back(c);
        }
        escaped.push_back('\'');
        return escaped;
    };
    std::error_code selfEc;
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", selfEc);
    const std::string selfPath = (!selfEc && !selfExe.empty())
        ? selfExe.string()
        : "muzaiten";
    const std::string quotedSelf = shellQuote(selfPath);
    // From the selected NUL records ({+f}), emit each path (line 1) NUL-separated
    // and pipe to `enqueue --stdin0`, so even thousands of marks fit (no ARG_MAX).
    const std::string extract = 
        "awk 'BEGIN{RS=\"\\0\"} NF{split($0,a,\"\\n\"); printf \"%s\\0\", a[1]}' {+f}";
    const std::string queueAction = std::format("execute-silent({} | {} enqueue --stdin0)+clear-selection", extract, quotedSelf);
    const std::string playAction = std::format("execute-silent({} | {} enqueue --stdin0 --play)+clear-selection", extract, quotedSelf);

    std::vector<std::string> args{
        "--read0", "--ansi", "--multi",
        "--height=100%", "--cycle", "--gap=1",
        "--highlight-line", "--delimiter=\n",
        "--with-nth=2..",
        "--prompt=♪ ", "--marker-multi-line=╻┃╹",
        "--preview=printf '%s\\n' {} | tail -n +2",
        "--preview-window=down:4:wrap:hidden",
        "--bind=return:" + queueAction,
        "--bind=alt-return:" + playAction,
        "--bind=tab:toggle+down",
        "--bind=ctrl-space:toggle",
        "--bind=ctrl-a:select-all",
        "--bind=ctrl-/:toggle-preview",
        "--bind=esc:cancel",
    };
    if (!fuzzy) {
        args.insert(args.begin(), "--exact");
    }

    const std::string fzfExe = fzfPath;
    std::vector<std::string> argStrings;
    argStrings.reserve(static_cast<size_t>(args.size()) + 1);
    argStrings.push_back(fzfExe);
    for (const std::string &a : args) {
        argStrings.push_back(a);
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
        return fail("could not start fzf");
    }
    if (::pipe2(execErrPipe, O_CLOEXEC) != 0) {
        ::close(stdinPipe[0]);
        ::close(stdinPipe[1]);
        return fail("could not start fzf");
    }

    const pid_t fzfPid = ::fork();
    if (fzfPid < 0) {
        ::close(stdinPipe[0]);
        ::close(stdinPipe[1]);
        ::close(execErrPipe[0]);
        ::close(execErrPipe[1]);
        return fail("could not start fzf");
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
        return fail("could not start fzf");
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
        const std::string payload = pickerRecord(r);
        size_t offset = 0;
        const size_t total = static_cast<size_t>(payload.size());
        while (offset < total) {
            const ssize_t n = ::write(stdinFd, payload.data() + offset, total - offset);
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
int runSearch(std::vector<std::string> arguments, bool json)
{
    bool refresh = false, plain = false, fuzzy = false, clearCache = false, cacheInfo = false;
    int limit = 0;
    std::vector<std::string> queryWords;
    for (int i = 0; i < static_cast<int>(arguments.size()); ++i) {
        const std::string w = arguments.at(i);
        if (w == "--limit") {
            if (i + 1 >= static_cast<int>(arguments.size()) || !parseIntStrict(arguments.at(++i), limit) || limit <= 0) {
                return fail("search --limit needs a positive number");
            }
        } else if (w == "--refresh") {
            refresh = true;
        } else if (w == "--cache-info") {
            cacheInfo = true;
        } else if (w == "--plain") {
            plain = true;
        } else if (w == "--fuzzy") {
            fuzzy = true;
        } else if (w == "--clear-cache") {
            clearCache = true;
        } else if (w.starts_with("--")) {
            return fail(std::format("unknown search option \"{}\"", w));
        } else {
            queryWords.push_back(w);
        }
    }

    if (clearCache) {
        const auto generation = StoreGeneration::process();
        std::string path;
        const bool removed = SearchCli::clearCache(&path, generation.selectedCore());
        std::fprintf(stderr, removed ? "cleared cache: %s\n" : "no cache to clear: %s\n", (path).c_str());
        return 0;
    }

    // No query on a terminal with fzf → interactive picker. It loads (and streams)
    // its own data, so we dispatch before the blocking loadIndex below.
    if (cacheInfo && !queryWords.empty()) return fail("search --cache-info takes no query");
    if (queryWords.empty() && !cacheInfo) {
        const bool isTty = ::isatty(fileno(stdout)) != 0;
        const std::string fzf = findExecutableInPath("fzf");
        if (isTty && !fzf.empty() && !plain && !json) {
            return runPicker(fzf, fuzzy, refresh);
        }
        if (isTty && fzf.empty()) {
            return fail("no query given and fzf not found; install fzf for the "
                                       "interactive picker, pass a query, or pipe for a full dump");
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
            {"reason", load.cacheReason},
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
    std::vector<const Search::SearchRecord *> records;
    if (queryWords.empty()) {
        for (const Search::SearchRecord &r : index.records()) {
            records.push_back(&r);
        }
    } else {
        const Search::SearchQuery query = Search::SearchQuery::parse(joinStd(queryWords, " "));
        int total = 0;
        results = index.match(query, fuzzy, {}, &total);
        records.reserve(static_cast<std::ptrdiff_t>(results.size()));
        for (const Search::ScoredResult &sr : results) {
            records.push_back(&sr.rec);
        }
    }
    if (limit > 0 && static_cast<int>(records.size()) > limit) {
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
        out << nj::dumpJson(array) << '\n';
        return 0;
    }

    for (const Search::SearchRecord *r : records) {
        if (plain) {
            out << searchHumanLine(*r) << '\n' << "  " << r->path << '\n';
        } else {
            const std::string rating = r->rating0To100 >= 0 ? std::to_string(r->rating0To100) : std::string();
            out << tsvField(r->path) << '\t' << tsvField(r->title) << '\t' << tsvField(r->artistName) << '\t'
                << tsvField(r->albumTitle) << '\t' << tsvField(r->date) << '\t'
                << r->durationMs << '\t' << rating << '\n';
        }
    }
    return 0;
}

int runSemanticSearch(std::vector<std::string> arguments, bool json)
{
    bool jsonOut = json;
    bool useCache = true;
    int limit = defaultSemanticSearchLimit;
    std::string queryVectorJson;
    std::vector<std::string> queryWords;

    for (int i = 0; i < static_cast<int>(arguments.size()); ++i) {
        const std::string word = arguments.at(i);
        if (word == "--json") {
            jsonOut = true;
        } else if (word == "--no-cache") {
            useCache = false;
        } else if (word == "--limit") {
            if (i + 1 >= static_cast<int>(arguments.size()) || !parseIntStrict(arguments.at(++i), limit) || limit <= 0) {
                return fail("semantic-search --limit needs a positive number");
            }
        } else if (word == "--query-vector-json") {
            if (i + 1 >= static_cast<int>(arguments.size())) {
                return fail("semantic-search --query-vector-json needs a JSON vector");
            }
            queryVectorJson = arguments.at(++i);
        } else if (word.starts_with("--")) {
            return fail(std::format("unknown semantic-search option \"{}\"", word));
        } else {
            queryWords.push_back(word);
        }
    }

    if (queryWords.empty()) {
        return fail("semantic-search needs a text query");
    }
    const std::string queryText = muzaiten::native::trimUnicode(joinStd(queryWords, " "));
    if (queryText.empty()) {
        return fail("semantic-search needs a non-empty text query");
    }

    const auto stores = StoreGeneration::process();
    const auto selected = stores.selectedCore();
    const std::string featurePath = stores.features(false);
    if (!pathExists(featurePath)) {
        return fail(std::format("features.sqlite not found at {}", featurePath));
    }
    FeatureStore rawFeatures(featurePath);
    if (!rawFeatures.isOpen()) {
        return fail(std::format("features.sqlite unsupported or unreadable at {}", featurePath));
    }
    const auto library = stores.library(false);
    const std::string libraryPath = library.path();
    if (!pathExists(libraryPath)) {
        return fail(std::format("library database not found at {}", libraryPath));
    }
    Database db("muzaiten-semantic-search-" + muzaiten::native::randomUuidV4());
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) return fail(db.lastError());
    std::optional<CoreStore> core;
    SelectedRadioLibrary::SnapshotHandle snapHandle;
    SelectedRadioLibrary::Files files;
    std::unique_ptr<FeatureStore> selectedFeatures;
    if (selected) {
        auto snapshot = CoreStore::open(*selected);
        if (!snapshot) return fail(snapshot.error().detail);
        core.emplace(std::move(*snapshot));
        auto handle = SelectedRadioLibrary::openSnapshot(*core, db, *selected, /*allowCompile=*/true);
        if (!handle) return fail(handle.error().detail);
        snapHandle = std::move(*handle);
        if (snapHandle.snapshot && !snapHandle.hasBridged) {
            selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, *snapHandle.snapshot);
        } else {
            auto available = SelectedRadioLibrary::read(*core, db, &*selected);
            if (!available) return fail(available.error().detail);
            files = std::move(*available);
            selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, files);
        }
        if (!selectedFeatures->activeSemanticGeneration().valid() || !selectedFeatures->hasUsableEmbedding())
            return fail("No qualified audio embeddings are available for the selected library");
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
    const std::string queryTextStd = queryText;
    if (!queryVectorJson.empty()) {
        queryVector = QueryEmbedding::parseVectorJson(
            std::string_view(queryVectorJson.data(), static_cast<std::size_t>(queryVectorJson.size())), &vectorError);
    } else if (useCache && cacheIdentity.valid()) {
        QueryVectorCache cache(QueryVectorCache::defaultPath());
        queryVector = cache.lookup(cacheIdentity, queryTextStd);
        fromCache = !queryVector.empty();
    }
    if (queryVector.empty() && queryVectorJson.empty()) {
        QueryEmbedding::Result embedded = QueryEmbedding::viaFeatures(queryTextStd, stores.settings(false),
            featurePath, semanticQueryTimeoutMs);
        queryVector = std::move(embedded.vector);
        queryMetadata = std::move(embedded.metadata);
        vectorError = std::move(embedded.error);
    }
    if (queryVector.empty()) {
        return fail(vectorError.empty() ? "semantic-search could not build a query embedding"
                                        : vectorError);
    }
    if (queryVectorJson.empty() && !fromCache && features.schemaVersion() >= 5) {
        const auto generation = features.activeSemanticGeneration();
        const bool matches = generation.valid()
            && nj::getString(queryMetadata, "capability") == generation.capability
            && nj::getString(queryMetadata, "model") == generation.model
            && nj::getString(queryMetadata, "checkpoint_sha256") == generation.checkpointSha256
            && nj::getString(queryMetadata, "feature_revision") == generation.featureRevision
            && nj::getInt(queryMetadata, "dim") == generation.vectorDimension;
        if (!matches) {
            return fail(
                "semantic query generation does not match the active features.sqlite generation; refresh semantic features");
        }
        if (useCache && cacheIdentity.valid()) {
            QueryVectorCache cache(QueryVectorCache::defaultPath());
            cache.store(cacheIdentity, queryTextStd, queryVector);
        }
    }

    std::string rankError;
    const std::vector<SemanticSearchResult> results = rankSemanticMatches(queryVector, features, db, limit, &rankError,
        core ? &*core : nullptr, files, core ? &snapHandle : nullptr);
    if (results.empty() && !rankError.empty()) {
        return fail(rankError);
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (jsonOut) {
        Json array = Json::array();
        for (const SemanticSearchResult &result : results) {
            array.push_back(semanticResultJson(result));
        }
        out << nj::dumpJson(array) << '\n';
        return 0;
    }

    for (const SemanticSearchResult &result : results) {
        const Track &track = result.member.track;
        out << std::format("{:.6f}", result.score) << '\t'
            << tsvField(track.path) << '\t'
            << tsvField(track.title) << '\t'
            << tsvField(track.artistName) << '\t'
            << tsvField(track.albumTitle) << '\n';
    }
    return 0;
}

int runGenreReport(std::vector<std::string> arguments, bool json)
{
    bool plain = false;
    for (const std::string &word : arguments) {
        if (word == "--plain") {
            plain = true;
        } else if (word.starts_with("--")) {
            return fail(std::format("unknown genre-report option \"{}\"", word));
        } else {
            return fail("genre-report does not take positional arguments");
        }
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    const auto library = generation.library();
    const std::string libraryPath = library.path();
    if (!pathExists(libraryPath)) {
        return fail(std::format("library database not found at {}", libraryPath));
    }

    Database db("muzaiten-genre-report-" + muzaiten::native::randomUuidV4());
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) {
        return fail(db.lastError());
    }

    int taggedTrackTotal = 0;
    std::vector<GenreCuration::ReportRow> rows;
    if (selected) {
        const auto core = CoreStore::open(*selected);
        if (!core) return fail(core.error().detail);
        const auto settings = core->genreSettings();
        if (!settings) return fail(settings.error().detail);
        auto report = GenreCuration::buildReportRows(*core, db, *settings, &taggedTrackTotal);
        if (!report) return fail(report.error().detail);
        rows = std::move(*report);
    } else {
        rows = GenreCuration::buildReportRows(db, &taggedTrackTotal);
    }
    if (json) {
        muzaiten::core::ConsoleWriter out(stdout);
        out << nj::dumpJson(genreRowsToJson(rows)) << '\n';
    } else if (plain) {
        printGenreReportTsv(rows, taggedTrackTotal);
    } else {
        printGenreReportTable(rows, taggedTrackTotal);
    }
    return 0;
}

int runFeaturesStatus(std::vector<std::string> arguments, bool json)
{
    if (!arguments.empty()) {
        return fail("features-status does not take arguments");
    }

    muzaiten::core::ConsoleWriter out(stdout);
    const std::string path = featuresDbPath();
    if (!pathExists(path)) {
        const std::string message = "features.sqlite not found";
        if (json) {
            out << nj::dumpJson(featureStatusJson(path, false, false, {}, -1, message)) << '\n';
        } else {
            out << message << " at " << path << '\n';
        }
        return 0;
    }

    FeatureStore store(path);
    if (!store.isOpen()) {
        const std::string message = "features.sqlite unsupported or unreadable";
        if (json) {
            out << nj::dumpJson(featureStatusJson(path, true, false, {}, -1, message)) << '\n';
        }
        return failPlain(std::format("{} at {}", message, path));
    }

    const FeatureStore::Status status = store.status();
    if (json) {
        out << nj::dumpJson(featureStatusJson(path, true, true, status, store.schemaVersion())) << '\n';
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

int runDuplicateGroups(std::vector<std::string> arguments, bool json)
{
    int minSize = 2;
    while (!arguments.empty()) {
        const std::string word = takeFirst(arguments);
        if (word == "--min-size") {
            if (arguments.empty()) {
                return fail("duplicate-groups --min-size needs a value");
            }
            if (!parseIntStrict(takeFirst(arguments), minSize) || minSize < 1) {
                return fail("duplicate-groups --min-size needs a positive integer");
            }
        } else {
            return fail(std::format("unknown duplicate-groups option \"{}\"", word));
        }
    }

    const std::string featurePath = featuresDbPath();
    if (!pathExists(featurePath)) {
        return fail(std::format("features.sqlite not found at {}", featurePath));
    }
    FeatureStore features(featurePath);
    if (!features.isOpen()) {
        return fail(std::format("features.sqlite unsupported or unreadable at {}", featurePath));
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    const auto library = generation.library();
    const std::string libraryPath = library.path();
    if (!pathExists(libraryPath)) {
        return fail(std::format("library database not found at {}", libraryPath));
    }
    Database db("muzaiten-duplicate-groups-" + muzaiten::native::randomUuidV4());
    if (!(selected ? db.openReadOnly(library.path()) : db.open(library.path()))) {
        return fail(db.lastError());
    }

    muzaiten::core::ConsoleWriter out(stdout);
    std::optional<CoreStore> core;
    SelectedRadioLibrary::Files files;
    std::unordered_map<std::int64_t, std::string> pins;
    if (selected) {
        auto snapshot = CoreStore::open(*selected);
        if (!snapshot) return fail(snapshot.error().detail);
        core = std::move(*snapshot);
        auto read = SelectedRadioLibrary::read(*core, db, &*selected);
        if (!read) return fail(read.error().detail);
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
        if (static_cast<int>(members.size()) < minSize) {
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
        out << nj::dumpJson(groupsJson) << '\n';
    } else if (printed == 0) {
        out << "duplicate-groups: no groups with at least " << minSize << " library members\n";
    }
    return 0;
}

std::string editCoreContentPin(const StoreGeneration &generation, const FeatureStore &features,
    std::int64_t groupId, const std::string &path)
{
    Database config("muzaiten-core-pin-" + muzaiten::native::randomUuidV4());
    if (!config.openReadOnly(generation.library(false).path())) return config.lastError();
    const std::string pathStd = path;
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    std::string error;
    DomainCoordinator owner(*generation.selectedHistory(), DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        const auto finish = [&](std::string message) {
            error = std::move(message);
            owner.close([&] { loop.quit(); });
        };
        if (!opened) return finish(opened.error().detail);
        const auto core = CoreStore::open(*generation.selectedCore());
        if (!core) return finish(core.error().detail);
        const auto files = SelectedRadioLibrary::read(*core, config);
        if (!files) return finish(files.error().detail);
        const auto installation = core->installation();
        if (!installation) return finish(installation.error().detail);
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
        if (!matched) return finish("The path is not a Core file in the content group");
        if (edit.values.empty()) return finish({});
        const auto commandId = muzaiten::native::randomUuidV4();
        const auto sent = owner.submit({}, CoreCommand{commandId, std::move(edit), installation->frontier},
            [finish](CoreResult<CoreCommandOutcome> saved) {
                finish(saved ? std::string() : saved.error().detail);
            });
        if (!sent) finish(sent.error().detail);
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
    return Json{
        {"generation", segment.generation},
        {"sha256", muzaiten::native::toHex(std::span<const std::uint8_t>(segment.digest.data(), segment.digest.size()))},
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
        fail(std::format("RESOURCE-REFUSED: {}", error.detail));
        return 3;
    }
    return fail(error.detail);
}

int recoveryInspectionError(const CoreError &error)
{
    if (error.code != CoreErrorCode::Cancelled && error.code != CoreErrorCode::Busy)
        return checkpointError(error);
    fail(error.detail);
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

std::optional<muzaiten::musicdata::BundleRecoveryPoint> checkpointChoice(const std::vector<std::string> &args)
{
    const auto &encoded = args[6];
    const auto digest = muzaiten::native::fromHex(encoded);
    muzaiten::musicdata::BundleRecoveryPoint wanted{args[5], {}};
    if (!digest || digest->size() != wanted.digest.size()
        || muzaiten::native::toHex(*digest) != encoded)
        return std::nullopt;
    std::ranges::copy(*digest, wanted.digest.begin());
    return wanted;
}

int runRecoveryInspection(const std::vector<std::string> &args, const std::filesystem::path &directory)
{
    if (!installRecoveryCancellation())
        return fail("Cannot install checkpoint cancellation handler");
    const auto stopped = [] { return recoveryInterrupted != 0; };
    Json output = Json::object();
    if (args[0] == "discover") {
        const auto scan = discoverCheckpoints(directory, {}, stopped);
        if (!scan) return recoveryInspectionError(scan.error());
        output = recoveryScanSummary(*scan);
    } else {
        const CheckpointLineage lineage{args[2], args[3], args[4]};
        const auto wanted = checkpointChoice(args);
        if (!wanted) return fail("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits");
        const auto point = inspectCheckpoint(directory, lineage, *wanted, {}, stopped);
        if (!point) return recoveryInspectionError(point.error());
        output = recoveryPointSummary(*point);
    }
    if (stopped()) return recoveryInspectionError({CoreErrorCode::Cancelled, "Checkpoint inspection cancelled"});
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runCheckpointRestore(std::vector<std::string> args, const std::filesystem::path &source)
{
    if (args.size() < 10) return fail("Use checkpoint restore with an exact choice and --own-library");
    auto options = sliceVec(args, 9);
    if (removeAll(options, "--own-library") != 1)
        return fail("Confirm the source is your own library with --own-library");
    const auto prefix = removeAll(options, "--accept-prefix");
    std::string listener;
    if (options.size() == 2 && options[0] == "--listener") {
        listener = options[1];
        if (!listener.starts_with("listener_")) return fail("Invalid restore listener");
        options.clear();
    }
    if (!options.empty() || prefix > 1) return fail("Invalid checkpoint restore options");
    const auto point = checkpointChoice(args);
    if (!point) return fail("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits");
    if (!installRecoveryCancellation()) return fail("Cannot install checkpoint cancellation handler");
    const RestoreCheckpoint command{source, args[7],
        {args[2], args[3], args[4]}, *point,
        args[8], std::move(listener), prefix == 1};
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

std::string personalStateName(PersonalState state)
{
    switch (state) {
    case PersonalState::Unobserved: return "unobserved";
    case PersonalState::Set: return "set";
    case PersonalState::Cleared: return "cleared";
    case PersonalState::Erased: return "erased";
    case PersonalState::Withheld: return "withheld";
    }
    return "unobserved";
}

std::string ratingReasonName(RatingReason reason)
{
    switch (reason) {
    case RatingReason::None: return "none";
    case RatingReason::Causal: return "causal";
    case RatingReason::OriginPreference: return "origin_preference";
    case RatingReason::Time: return "time";
    case RatingReason::AllCleared: return "all_cleared";
    case RatingReason::NumberOverClear: return "number_over_clear";
    case RatingReason::Highest: return "highest";
    case RatingReason::Id: return "id";
    }
    return "none";
}

Json preferenceValueJson(const std::optional<Preference> &value)
{
    if (!value) return nullptr;
    return *value == Preference::Like ? Json("like") : Json("dislike");
}

std::string reconciliationJsonName(ListenerReconciliation value)
{
    switch (value) {
    case ListenerReconciliation::None: return "none";
    case ListenerReconciliation::Link: return "link";
    case ListenerReconciliation::KeepSeparate: return "keep-separate";
    }
    return "none";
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

bool parseUsedCheckpointDestination(const std::string &argument, std::filesystem::path &destination,
    std::optional<AppPaths::Profile> &targetProfile, std::string &error)
{
    if (argument != "--ordinary") {
        destination = argument;
        targetProfile.reset();
        return true;
    }
    const auto resolved = AppPaths::resolveProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    if (!resolved.root.empty() || resolved.data != ordinary.data || resolved.state != ordinary.state
        || resolved.cache != ordinary.cache || resolved.config != ordinary.config) {
        error = "Cannot use --ordinary with isolated or overridden storage paths";
        return false;
    }
    destination.clear();
    targetProfile = resolved;
    return true;
}

int runCheckpointPreview(const std::vector<std::string> &args, const std::filesystem::path &source)
{
    if (args.size() < 8)
        return fail("Use checkpoint preview with an exact choice and existing private root or --ordinary");
    const auto point = checkpointChoice(args);
    if (!point) return fail("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits");

    std::filesystem::path destination;
    std::optional<AppPaths::Profile> targetProfile;
    std::string destinationError;
    if (!parseUsedCheckpointDestination(args[7], destination, targetProfile, destinationError))
        return fail(destinationError);

    std::vector<std::string> options = sliceVec(args, 8);
    bool acceptPrefix = false;
    std::string priorGeneration, listener;
    while (!options.empty()) {
        const auto opt = takeFirst(options);
        if (opt == "--accept-prefix") {
            if (acceptPrefix) return fail("Duplicate --accept-prefix option");
            acceptPrefix = true;
        } else if (opt == "--prior-generation") {
            if (options.empty() || !priorGeneration.empty())
                return fail("Invalid --prior-generation option");
            priorGeneration = takeFirst(options);
        } else if (opt == "--listener") {
            if (options.empty() || !listener.empty())
                return fail("Invalid --listener option");
            listener = takeFirst(options);
            if (!listener.starts_with("listener_")) return fail("Invalid preview listener");
        } else {
            return fail("Invalid checkpoint preview option");
        }
    }

    if (!installRecoveryCancellation()) return fail("Cannot install checkpoint cancellation handler");
    const PreviewCheckpointRestore command{source, std::move(destination),
        {args[2], args[3], args[4]}, *point,
        std::move(priorGeneration), std::move(listener), acceptPrefix, std::move(targetProfile)};
    const auto result = previewCheckpointRestore(command, {}, [] { return recoveryInterrupted != 0; });
    if (!result) return recoveryInspectionError(result.error());

    constexpr const char *kinds[]{"current", "retained", "prefix"};
    Json ratings = Json::array();
    for (const auto &row : result->ratings) {
        ratings.push_back(Json{
            {"subject", row.subject},
            {"local_state", personalStateName(row.localState)},
            {"local_score", row.localScore ? Json(static_cast<int>(*row.localScore)) : Json(nullptr)},
            {"source_state", personalStateName(row.sourceState)},
            {"source_score", row.sourceScore ? Json(static_cast<int>(*row.sourceScore)) : Json(nullptr)},
            {"linked_active_state", personalStateName(row.linkedActiveState)},
            {"linked_active_score", row.linkedActiveScore ? Json(static_cast<int>(*row.linkedActiveScore)) : Json(nullptr)},
            {"linked_reason", ratingReasonName(row.linkedReason)},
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
            {"local_state", personalStateName(row.localState)},
            {"local_value", preferenceValueJson(row.localValue)},
            {"source_state", personalStateName(row.sourceState)},
            {"source_value", preferenceValueJson(row.sourceValue)},
            {"linked_state", personalStateName(row.linkedState)},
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
            {"state", personalStateName(row.state)},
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

int runCheckpointActivate(const std::vector<std::string> &args, const std::filesystem::path &source)
{
    if (args.size() < 11)
        return fail("Use checkpoint activate with an exact choice, destination, prior generation, operation ID and --own-library");
    const auto point = checkpointChoice(args);
    if (!point) return fail("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits");

    std::vector<std::string> options = sliceVec(args, 10);
    bool ownLibrary = false;
    bool acceptPrefix = false;
    bool sawLink = false;
    bool sawKeepSeparate = false;
    std::string listener, legacyAdoption;
    while (!options.empty()) {
        const auto opt = takeFirst(options);
        if (opt == "--own-library") {
            if (ownLibrary) return fail("Duplicate --own-library option");
            ownLibrary = true;
        } else if (opt == "--accept-prefix") {
            if (acceptPrefix) return fail("Duplicate --accept-prefix option");
            acceptPrefix = true;
        } else if (opt == "--link-listeners") {
            if (sawLink) return fail("Duplicate --link-listeners option");
            sawLink = true;
        } else if (opt == "--keep-separate") {
            if (sawKeepSeparate) return fail("Duplicate --keep-separate option");
            sawKeepSeparate = true;
        } else if (opt == "--bridge-successor") {
            if (options.empty() || !legacyAdoption.empty())
                return fail("Invalid --bridge-successor option");
            legacyAdoption = takeFirst(options);
            if (!GenerationId::parse(legacyAdoption)) return fail("Invalid legacy adoption generation");
        } else if (opt == "--listener") {
            if (options.empty() || !listener.empty())
                return fail("Invalid --listener option");
            listener = takeFirst(options);
            if (!listener.starts_with("listener_")) return fail("Invalid activation listener");
        } else {
            return fail("Invalid checkpoint activate option");
        }
    }
    if (!ownLibrary) return fail("Confirm the source is your own library with --own-library");
    if (sawLink && sawKeepSeparate)
        return fail("Choose either --link-listeners or --keep-separate, not both");

    const auto reconciliation = sawLink ? ListenerReconciliation::Link
        : sawKeepSeparate ? ListenerReconciliation::KeepSeparate : ListenerReconciliation::None;
    if (!installRecoveryCancellation()) return fail("Cannot install checkpoint cancellation handler");
    std::filesystem::path destination;
    std::optional<AppPaths::Profile> targetProfile;
    std::string destinationError;
    if (!parseUsedCheckpointDestination(args[7], destination, targetProfile, destinationError))
        return fail(destinationError);
    const ActivateCheckpointRestore command{source, std::move(destination),
        {args[2], args[3], args[4]}, *point,
        args[8], args[9], std::move(listener), reconciliation, acceptPrefix,
        std::move(legacyAdoption), std::move(targetProfile)};
    const auto result = activateCheckpointRestore(command, {}, [] { return recoveryInterrupted != 0; });
    if (!result) return recoveryInspectionError(result.error());

    const Json output{
        {"operation", result->operation},
        {"prior_generation", result->priorGeneration},
        {"local_listener", result->localListener},
        {"reconciled_listener", result->reconciledListener ? Json(*result->reconciledListener) : Json(nullptr)},
        {"reconciliation", reconciliationJsonName(result->reconciliation)},
        {"source", checkpointLineage(result->source)},
        {"tip", checkpointSegment(result->point)},
        {"installed", checkpointLineage(result->installed)},
        {"replayed", result->replayed},
    };
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runCheckpoint(const std::vector<std::string> &args)
{
    const auto verb = vecValue(args, 0);
    const auto directory = std::filesystem::path(vecValue(args, 1));
    if (verb == "restore") return runCheckpointRestore(args, directory);
    if (verb == "survivor") return runCheckpointSurvivor(args, directory, jsonErrors);
    if (verb == "preview") return runCheckpointPreview(args, directory);
    if (verb == "activate") return runCheckpointActivate(args, directory);
    if ((verb == "discover" && args.size() == 2)
        || (verb == "inspect" && args.size() == 7))
        return runRecoveryInspection(args, directory);
    Json output = Json::object();
    if (verb == "verify" && args.size() == 5) {
        const CheckpointLineage lineage{args[2], args[3], args[4]};
        const auto manifest = verifyCheckpoint(directory, lineage);
        if (!manifest) return checkpointError(manifest.error());
        output = checkpointSummary(*manifest);
    } else if ((verb == "advance" || verb == "compact") && args.size() == 2) {
        const auto path = StoreGeneration::process().selectedHistory();
        if (!path) return fail("Checkpoint publication requires a selected isolated generation");
        const auto mode = verb == "compact" ? CheckpointMode::Compact : CheckpointMode::Advance;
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
        return fail("Use checkpoint advance, compact, verify, discover, inspect, restore, preview, activate or survivor with the required arguments");
    }
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}

int runPinCopy(std::vector<std::string> arguments, bool json)
{
    if (arguments.size() != 2) {
        return fail("pin-copy needs <group-id> <path>");
    }
    std::int64_t groupId = -1;
    if (!parseInt64Strict(arguments.at(0), groupId) || groupId < 0) {
        return fail("pin-copy needs a non-negative group id");
    }
    const std::string path = arguments.at(1);
    const auto generation = StoreGeneration::process();
    const std::string featurePath = generation.features();
    if (!pathExists(featurePath)) {
        return fail(std::format("features.sqlite not found at {}", featurePath));
    }
    FeatureStore features(featurePath);
    if (!features.isOpen()) {
        return fail(std::format("features.sqlite unsupported or unreadable at {}", featurePath));
    }
    if (generation.selectedCore()) {
        const auto error = editCoreContentPin(generation, features, groupId, path);
        if (!error.empty()) return fail(error);
    } else {
        const auto groupPaths = features.pathsInGroup(groupId);
        const std::string pathStd = path;
        if (std::find(groupPaths.begin(), groupPaths.end(), pathStd) == groupPaths.end())
            return fail(std::format("path is not a member of content group {}", groupId));
        const auto library = generation.library();
        const std::string libraryPath = library.path();
        if (!pathExists(libraryPath)) {
            return fail(std::format("library database not found at {}", libraryPath));
        }
        Database db("muzaiten-pin-copy-" + muzaiten::native::randomUuidV4());
        if (!db.open(library.path())) {
            return fail(db.lastError());
        }
        if (!db.setContentGroupPin(groupId, pathStd)) {
            return fail(db.lastError());
        }
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << nj::dumpJson(Json{
            {"ok", true},
            {"content_group_id", static_cast<int64_t>(groupId)},
            {"pinned_path", path},
        }) << '\n';
    } else {
        out << "pin-copy: group " << groupId << " -> " << path << '\n';
    }
    return 0;
}

int runUnpinCopy(std::vector<std::string> arguments, bool json)
{
    if (arguments.size() != 1) {
        return fail("unpin-copy needs <group-id>");
    }
    std::int64_t groupId = -1;
    if (!parseInt64Strict(arguments.at(0), groupId) || groupId < 0) {
        return fail("unpin-copy needs a non-negative group id");
    }
    const auto generation = StoreGeneration::process();
    if (generation.selectedCore()) {
        FeatureStore features(generation.features(false));
        if (!features.isOpen()) return fail("Analysis features are unavailable");
        const auto error = editCoreContentPin(generation, features, groupId, {});
        if (!error.empty()) return fail(error);
    } else {
        const auto library = generation.library();
        const std::string libraryPath = library.path();
        if (!pathExists(libraryPath)) {
            return fail(std::format("library database not found at {}", libraryPath));
        }
        Database db("muzaiten-unpin-copy-" + muzaiten::native::randomUuidV4());
        if (!db.open(library.path())) {
            return fail(db.lastError());
        }
        if (!db.removeContentGroupPin(groupId)) {
            return fail(db.lastError());
        }
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << nj::dumpJson(Json{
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
    const std::string libraryPath = library.path();
    if (!pathExists(libraryPath)) {
        return Result(std::unexpected(std::format("library database not found at {}", libraryPath)));
    }
    if (!pathExists(IpcSocket::lockPath(generation.profile().state))) {
        LegacySource::inspectForStartup(LegacySource::Store::Library, libraryPath, generation.profile().cache);
    }
    Database db("muzaiten-genre-settings-" + muzaiten::native::randomUuidV4());
    if (!db.open(library.path())) return Result(std::unexpected(db.lastError()));
    return read(db);
}

std::expected<GenreSettings, std::string> readGenreSettings(const StoreGeneration &generation)
{
    if (const auto selected = generation.selectedCore()) {
        const auto core = CoreStore::open(*selected);
        if (!core) return std::unexpected(core.error().detail);
        auto settings = core->genreSettings();
        if (!settings) return std::unexpected(settings.error().detail);
        return std::move(*settings);
    }
    return legacyGenreSettings(generation, [](Database &db) -> std::expected<GenreSettings, std::string> {
        return GenreCuration::legacySettings(db);
    });
}

std::expected<std::string, std::string> editGenreSettings(const StoreGeneration &generation, GenreSettingsEdit edit,
    const std::string &action, const std::string &term, const std::string &canonical = {})
{
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return legacyGenreSettings(generation, [&](Database &db) -> std::expected<std::string, std::string> {
            std::string error;
            auto saved = GenreCuration::editLegacySettings(db, edit, error);
            if (saved.empty()) return std::unexpected(error);
            return saved;
        });
    }

    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), false));
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, connectTimeoutMs)) {
        const Json args{
            {"store_generation", selected->corePath().generationId().text()},
            {"action", action},
            {"term", term},
            {"canonical", canonical},
        };
        const Json request{{"command", "genre-settings-edit"}, {"args", args}};
        const std::string encodedReq = muzaiten::native::dumpJsonSafe(request) + '\n';
        if (!socket.writeAll(encodedReq, replyTimeoutMs))
            return std::unexpected("No genre settings reply from muzaiten");
        const auto replyLine = socket.readLine(4 * 1024 * 1024, replyTimeoutMs);
        if (!replyLine.has_value())
            return std::unexpected("No genre settings reply from muzaiten");
        const auto parsed = muzaiten::native::parseJson(*replyLine);
        const Json reply = (parsed && parsed->is_object()) ? *parsed : Json::object();
        if (!nj::getBool(reply, "ok"))
            return std::unexpected(nj::getString(reply, "error", "Invalid genre settings reply"));
        return nj::getString(reply, "term");
    }
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return std::unexpected(socket.lastErrorString());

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
    if (!result) return std::unexpected(result.error().detail);
    return *result;
}

int runRadioGenre(std::vector<std::string> arguments, bool json)
{
    if (arguments.empty()) {
        return fail("radio-genre needs a verb: ignore, unignore, or list");
    }
    const std::string verb = takeFirst(arguments);
    if (verb != "ignore" && verb != "unignore" && verb != "list") {
        return fail("radio-genre verb must be ignore, unignore, or list");
    }
    if (verb == "list" && !arguments.empty()) {
        return fail("radio-genre list does not take arguments");
    }
    if (verb != "list" && arguments.size() != 1) {
        return fail(std::format("radio-genre {} needs exactly one genre", verb));
    }
    const auto generation = StoreGeneration::process();
    muzaiten::core::ConsoleWriter out(stdout);
    if (verb == "list") {
        const auto settings = readGenreSettings(generation);
        if (!settings) return fail(settings.error());
        std::vector<std::string> ignored;
        ignored.reserve(static_cast<std::ptrdiff_t>(settings->ignored.size()));
        for (const auto &g : settings->ignored) ignored.push_back(g);
        sortCaseInsensitive(ignored);
        if (json) {
            out << nj::dumpJson(nj::toJsonStringArray(ignored)) << '\n';
        } else {
            for (const std::string &genre : ignored) {
                out << genre << '\n';
            }
        }
        return 0;
    }

    const std::string genreStd = GenreTags::folded(arguments.front());
    if (genreStd.empty()) return fail(std::format("radio-genre {} needs a non-empty genre", verb));
    const std::string genre = genreStd;
    const bool ignored = verb == "ignore";
    const auto saved = editGenreSettings(generation, EditIgnoredRadioGenre{genreStd, ignored, true}, verb, genre);
    if (!saved) return fail(saved.error());
    const auto &canonical = *saved;
    if (json) {
        out << nj::dumpJson(Json{
            {"ok", true},
            {"action", ignored ? "ignore" : "unignore"},
            {"genre", canonical},
        }) << '\n';
    } else {
        out << "radio-genre: " << (ignored ? "ignored " : "unignored ")
            << canonical << '\n';
    }
    return 0;
}

int runGenreAlias(std::vector<std::string> arguments, bool json)
{
    if (arguments.empty()) {
        return fail("genre-alias needs a verb: set, remove, or list");
    }
    const std::string verb = takeFirst(arguments);
    if (verb != "set" && verb != "remove" && verb != "list") {
        return fail("genre-alias verb must be set, remove, or list");
    }
    if (verb == "list" && !arguments.empty()) {
        return fail("genre-alias list does not take arguments");
    }
    if (verb == "remove" && arguments.size() != 1) {
        return fail("genre-alias remove needs exactly one alias");
    }
    if (verb == "set" && arguments.size() != 2) {
        return fail("genre-alias set needs exactly alias and canonical arguments");
    }
    const auto generation = StoreGeneration::process();
    muzaiten::core::ConsoleWriter out(stdout);
    if (verb == "list") {
        const auto settings = readGenreSettings(generation);
        if (!settings) return fail(settings.error());
        const auto &aliases = settings->aliases;
        std::vector<std::string> keys;
        keys.reserve(static_cast<std::ptrdiff_t>(aliases.size()));
        for (const auto &[k, v] : aliases) keys.push_back(k);
        sortCaseInsensitive(keys);
        if (json) {
            Json array = Json::array();
            for (const std::string &alias : keys) {
                const auto it = aliases.find(alias);
                array.push_back(Json{
                    {"alias", alias},
                    {"canonical", it != aliases.end() ? it->second : std::string{}},
                });
            }
            out << nj::dumpJson(array) << '\n';
        } else {
            for (const std::string &alias : keys) {
                const auto it = aliases.find(alias);
                out << alias << '\t' << (it != aliases.end() ? it->second : std::string{}) << '\n';
            }
        }
        return 0;
    }

    const std::string aliasStd = GenreTags::folded(arguments.front());
    if (aliasStd.empty()) {
        return fail(std::format("genre-alias {} needs a non-empty alias", verb));
    }
    const std::string alias = aliasStd;
    if (verb == "remove") {
        const auto saved = editGenreSettings(generation, EditGenreAlias{aliasStd, std::nullopt}, verb, alias);
        if (!saved) return fail(saved.error());
        if (json) {
            out << nj::dumpJson(Json{
                {"ok", true},
                {"action", "remove"},
                {"alias", alias},
            }) << '\n';
        } else {
            out << "genre-alias: removed " << alias << '\n';
        }
        return 0;
    }

    const GenreCuration::AliasValidation validation = GenreCuration::validateAlias(arguments.front(), arguments.at(1));
    if (!validation.ok()) {
        return fail(validation.error);
    }
    const auto saved = editGenreSettings(
        generation, EditGenreAlias{validation.aliasFolded, validation.canonicalFolded},
        verb, validation.aliasFolded, validation.canonicalFolded);
    if (!saved) return fail(saved.error());
    if (json) {
        out << nj::dumpJson(Json{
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
        const std::int64_t remaining = deadline.remainingTimeMs();
        if (remaining <= 0) return false;
        ready = ::poll(&event, 1, static_cast<int>(std::min<std::int64_t>(remaining, std::numeric_limits<int>::max())));
    } while (ready < 0 && errno == EINTR);
    return ready > 0 && (event.revents & POLLIN) != 0;
}

} // namespace

namespace {

bool takeRevision(std::vector<std::string> &arguments, Json &args)
{
    const auto index = indexOf(arguments, "--revision");
    if (index < 0) return true;
    removeAt(arguments, static_cast<std::size_t>(index));
    if (static_cast<std::size_t>(index) >= arguments.size()) return false;
    std::int64_t revision = -1;
    const bool ok = parseInt64Strict(takeAt(arguments, static_cast<std::size_t>(index)), revision);
    if (!ok || revision < 0 || revision > 9007199254740991LL || vecContains(arguments, "--revision"))
        return false;
    args["revision"] = static_cast<int64_t>(revision);
    return true;
}

bool takeTarget(std::vector<std::string> &arguments, Json &args, const std::vector<std::string> &allowed)
{
    for (std::size_t pos = 0; pos < arguments.size(); ++pos) {
        const auto option = arguments[pos];
        if (!option.starts_with("--") || !vecContains(allowed, option.substr(2))) continue;
        const auto key = option.substr(2);
        for (const auto &other : allowed) if (args.contains(other)) return false;
        if (pos + 1 == arguments.size() || arguments[pos + 1].empty()
            || arguments[pos + 1].starts_with("--")) return false;
        removeAt(arguments, pos);
        args[key] = takeAt(arguments, pos);
        --pos;
    }
    return true;
}

std::string expandHomePath(const std::string &path)
{
    if (path == "~") {
        return homeDirPath();
    }
    if (path.starts_with("~/")) {
        return homeDirPath() + path.substr(1);
    }
    return path;
}

std::string resolveLauncherConfigDir(int argc, char **argv, int guiCommand, const std::vector<bool> &skipArgs)
{
    std::string cliConfigDir;
    std::string cliStateRoot;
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
            cliConfigDir = muzaiten::native::trimUnicode(argv[++i]);
        } else if (word.starts_with("--config-dir=")) {
            cliConfigDir = muzaiten::native::trimUnicode(argv[i] + 13);
        } else if (word == "--state-root" && i + 1 < argc) {
            cliStateRoot = muzaiten::native::trimUnicode(argv[++i]);
        } else if (word.starts_with("--state-root=")) {
            cliStateRoot = muzaiten::native::trimUnicode(argv[i] + 13);
        } else if (word == "--dev-state") {
            cliDevState = true;
        }
    }

    if (!cliConfigDir.empty()) {
        return absoluteCleanPath(expandHomePath(cliConfigDir));
    }
    const std::string envConfigDir = muzaiten::native::trimUnicode(envVar("MUZAITEN_CONFIG_DIR"));
    if (!envConfigDir.empty()) {
        return absoluteCleanPath(expandHomePath(envConfigDir));
    }

    std::string root;
    if (!cliStateRoot.empty()) {
        root = absoluteCleanPath(expandHomePath(cliStateRoot));
    } else {
        const std::string envRoot = muzaiten::native::trimUnicode(envVar("MUZAITEN_STATE_ROOT"));
        if (!envRoot.empty()) {
            root = absoluteCleanPath(expandHomePath(envRoot));
        } else if (cliDevState || envVarIsSet("MUZAITEN_DEV_STATE")) {
            root = absoluteCleanPath("dev-state");
        }
    }
    if (!root.empty()) {
        return (std::filesystem::path(root) / "config").string();
    }

    const std::string xdgConfig = muzaiten::native::trimUnicode(envVar("XDG_CONFIG_HOME"));
    const std::string base = !xdgConfig.empty()
        ? absoluteCleanPath(expandHomePath(xdgConfig))
        : homeDirPath() + "/.config";
    return (std::filesystem::path(base) / "muzaiten").string();
}

struct ConfigUiEntry {
    bool present = false;
    std::string rawValue;
};

ConfigUiEntry readUiFromConfigFile(const std::string &configPath)
{
    std::ifstream file(configPath);
    if (!file.is_open()) {
        return {};
    }
    ConfigUiEntry entry;
    std::string section;
    bool firstLine = true;
    for (std::string rawLine; std::getline(file, rawLine);) {
        std::string line = rawLine;
        if (firstLine) {
            firstLine = false;
            if (line.starts_with("\xEF\xBB\xBF")) {
                line.erase(0, 3);
            }
        }
        line = muzaiten::native::trimUnicode(line);
        if (line.empty() || line.starts_with('#') || line.starts_with(';')) {
            continue;
        }
        if (line.starts_with('[')) {
            const std::size_t close = line.find(']');
            if (close != std::string::npos && close > 0) {
                section = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(line.substr(1, close - 1)));
            }
            continue;
        }
        if (!section.empty() && section != "general" && section != "ui") {
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(line.substr(0, eq)));
        if (key != "ui") {
            continue;
        }
        std::string val = muzaiten::native::trimUnicode(line.substr(eq + 1));
        if (!val.empty() && (val.at(0) == '"' || val.at(0) == '\'')) {
            const char quote = val.at(0);
            const std::size_t endQuote = val.find(quote, 1);
            if (endQuote != std::string::npos && endQuote > 0) {
                const std::string rest = muzaiten::native::trimUnicode(val.substr(endQuote + 1));
                if (rest.empty() || rest.starts_with('#') || rest.starts_with(';')) {
                    val = muzaiten::native::trimUnicode(val.substr(1, endQuote - 1));
                }
            }
        } else {
            for (std::size_t pos = 0; pos < val.size(); ++pos) {
                if (val.at(pos) == '#' || val.at(pos) == ';') {
                    val = muzaiten::native::trimUnicode(val.substr(0, pos));
                    break;
                }
            }
        }
        entry.present = true;
        entry.rawValue = val;
    }
    return entry;
}

bool validateExplicitUi(const std::string &value, const char *source)
{
    if (muzaiten::native::equalsIgnoreCaseAscii(value, "umber")) return true;
    if (muzaiten::native::equalsIgnoreCaseAscii(value, "qt")) {
        std::fprintf(stderr, "muzaiten: %s requests the retired Qt desktop. Use umber instead.\n", source);
    } else {
        std::fprintf(stderr, "muzaiten: invalid %s value \"%s\" (expected umber)\n", source, (value).c_str());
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
        std::string ui;
        if (word == "--ui") {
            if (++i < argc) {
                skipArgs[i] = true;
                ui = muzaiten::native::trimUnicode(argv[i]);
            }
        } else {
            ui = muzaiten::native::trimUnicode(argv[i] + 5);
        }
        if (ui.empty()) {
            std::fputs("muzaiten: --ui requires a value (expected umber)\n", stderr);
            return false;
        }
        if (!validateExplicitUi(ui, "--ui")) return false;
        explicitUi = true;
    }
    if (explicitUi) return true;

    const std::string envUi = muzaiten::native::trimUnicode(envVar("MUZAITEN_UI"));
    if (!envUi.empty()) return validateExplicitUi(envUi, "MUZAITEN_UI");

    const std::string configDir = resolveLauncherConfigDir(argc, argv, guiCommand, skipArgs);
    const std::string configPath = (std::filesystem::path(configDir) / "muzaiten.conf").string();
    const ConfigUiEntry configured = readUiFromConfigFile(configPath);
    if (!configured.present || muzaiten::native::equalsIgnoreCaseAscii(configured.rawValue, "umber"))
        return true;
    if (muzaiten::native::equalsIgnoreCaseAscii(configured.rawValue, "qt")) {
        std::fprintf(stderr, "muzaiten: warning: ui=qt in %s is obsolete. Using umber without changing the file.\n",
                     (configPath).c_str());
        return true;
    }
    std::fprintf(stderr, "muzaiten: invalid ui value \"%s\" in %s (expected umber)\n",
                 (configured.rawValue).c_str(), (configPath).c_str());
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

int runStartupProbe(const std::string &desktop, int argc, char **argv, int guiCommand, const std::vector<bool> &skipArgs)
{
    int samples = 1;
    bool json = false;
    std::vector<std::string> forwarded;
    for (int i = 1; i < argc; ++i) {
        if (i == guiCommand || (static_cast<size_t>(i) < skipArgs.size() && skipArgs[static_cast<size_t>(i)])) continue;
        const std::string word(argv[i]);
        if (word == "--samples") {
            if (++i >= argc) { std::fputs("muzaiten: --samples needs a number\n", stderr); return 2; }
            if (!parseIntStrict(argv[i], samples) || samples < 1 || samples > 20) { std::fputs("muzaiten: samples must be 1 to 20\n", stderr); return 2; }
        } else if (word == "--json") json = true;
        else forwarded.push_back(word);
    }
    if (!vecContains(forwarded, "--no-tray")) forwarded.push_back("--no-tray");
    Json measurements = Json::array();
    std::vector<double> times;
    for (int sample = 0; sample < samples; ++sample) {
        muzaiten::native::ProcessSpec spec;
        spec.executable = desktop;
        spec.args.reserve(static_cast<size_t>(forwarded.size()));
        for (const std::string &arg : forwarded) {
            spec.args.push_back(arg);
        }
        spec.env.emplace_back("MUZAITEN_REFUSE_SECOND_INSTANCE", "1");
        const auto child = muzaiten::native::runSync(spec, std::chrono::milliseconds{45000});
        if (!child.error.empty() || child.timedOut) {
            std::fputs("muzaiten: startup probe could not finish\n", stderr);
            return 1;
        }
        const auto parsed = muzaiten::native::parseJson(child.stdoutData);
        const Json result = (parsed && parsed->is_object()) ? *parsed : Json::object();
        if (child.termSignal != 0 || child.exitCode != 0 || !nj::getBool(result, "ok")) {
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
        for (const auto &row : nj::getArrayOrEmpty(result, "phases")) {
            if (nj::getString(row, "phase") == "runtime_ready" && nj::getBool(row, "ok")) {
                times.push_back(nj::getDouble(row, "ms"));
                break;
            }
        }
    }
    if (static_cast<int>(times.size()) != samples) return 1;
    std::sort(times.begin(), times.end());
    const double median = samples % 2 ? times[samples / 2] : (times[samples / 2 - 1] + times[samples / 2]) / 2;
    std::map<std::string, std::vector<double>> phases;
    for (const auto &sample : measurements) {
        for (const auto &row : nj::getArrayOrEmpty(sample, "phases")) {
            if (nj::getBool(row, "ok"))
                phases[nj::getString(row, "phase")].push_back(nj::getDouble(row, "ms"));
        }
    }
    Json medians = Json::object();
    for (auto it = phases.begin(); it != phases.end(); ++it) {
        auto values = it->second;
        if (static_cast<int>(values.size()) != samples) continue;
        std::sort(values.begin(), values.end());
        medians[it->first] = samples % 2 ? values[samples / 2]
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
        const std::string desktop = muzaiten::helper_paths::resolveHelperExecutable(exeName, umberOpts);
        if (desktop.empty()) {
            std::fprintf(stderr, "muzaiten: GUI is not installed (%s)\n", exeName);
            return 1;
        }
        if (probe) {
            if (!profile.apply()) return 1;
            LegacyUpgrade::Options look{AppPaths::resolveProfile()};
            look.checkOnly = true;
            if (StoreGeneration::coreRequested() && LegacyUpgrade::run(look).status == LegacyUpgrade::Status::Ready) {
                std::fputs("muzaiten: This library needs an upgrade first. Start Muzaiten once.\n", stderr);
                return 2;
            }
            return runStartupProbe(desktop, argc, argv, command, skipArgs);
        }
        const std::string executable = desktop;
        std::vector<char *> forwarded{const_cast<char *>(executable.data())};
        for (int i = 1; i < argc; ++i) {
            if (i != command && !skipArgs[static_cast<size_t>(i)]) forwarded.push_back(argv[i]);
        }
        forwarded.push_back(nullptr);
        execv(executable.data(), forwarded.data());
        std::fprintf(stderr, "muzaiten: could not start %s: %s\n", exeName, std::strerror(errno));
        return 1;
    }
    if (rejectRecoveryOption(selected)) return 2;
    if ((selected.empty() && !sawBareUi) || selected == "help") {
        printUsage();
        return selected.empty() && clientArguments.size() > 1 ? 1 : 0;
    }
    // Asked for after any command, help comes before anything that could act.
    // The player and the features tool have a help of their own.
    const auto asksForHelp = [](std::string_view word) { return word == "--help" || word == "-h"; };
    bool wantsHelp = false;
    for (int i = command + 1; command >= 0 && i < argc && std::string_view(argv[i]) != "--"; ++i)
        wantsHelp |= !shared[static_cast<size_t>(i)] && asksForHelp(argv[i]);
    if (wantsHelp && selected == "quit") {
        printQuitUsage();
        return 0;
    }
    if (wantsHelp && selected != "runtime" && selected != "features") {
        printUsage();
        return 0;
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
        if (wantsHelp && hasPositionalVerb) {
            printUsage();
            return 0;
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

int runProgram(int argc, char **argv) try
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
    std::vector<std::string> arguments;
    arguments.reserve(std::max(0, clientArgc - 1));
    for (int i = 1; i < clientArgc; ++i) {
        arguments.emplace_back(clientArguments[static_cast<size_t>(i)]);
    }
    // Answered locally from the compiled-in build identity, before any path,
    // store or socket is resolved: it describes this binary, not a running app.
    if (arguments.size() == 1 && arguments.front() == "--version") {
        std::printf("muzaiten %s\n", muzaiten::buildVersion);
        return 0;
    }

    const bool json = removeAll(arguments, "--json") > 0;
    jsonErrors = json;
    if (arguments.empty() || arguments.front() == "--help" || arguments.front() == "-h") {
        printUsage();
        return arguments.empty() ? 1 : 0;
    }

    std::string command = takeFirst(arguments);
    if (command == "ui") {
        if (arguments != std::vector<std::string>{"state"}) {
            fail("ui needs the subcommand state");
            return 2;
        }
        command = "ui-state";
        arguments.clear();
    }
    if (command == "instance" || command == "raise" || command == "startup"
        || command == "quit" || command == "playback-timing"
        || command == "navigate" || command == "ui-state")
        return runDesktopControlCli(command, arguments, json);
    if (command == "import") return runPortableImport(arguments, json);
    if (command == "export") return runPortableExport(arguments, json);
    if (command == "matches") return runPortableMatches(arguments, json, false);
    if (command == "match") return runPortableMatches(arguments, json, true);
    if (command == "proposals") return runPortableProposals(arguments, json);
    if (command == "identity") return runIdentityCli(arguments, json);
    if (command == "authority") return runAuthorityCli(arguments, json);
    Json args = Json::object();

    if (command == "toggle") {
        command = "play-pause";
    }
    if (command == "previous") {
        command = "prev";
    }

    // `search` is handled entirely client-side (opens the library DB directly),
    // so it works without a running instance and never touches the socket.
    // These offline commands can open a legacy library for migration or edits.
    const std::vector<std::string> legacyOwners{"search", "semantic-search", "genre-report",
        "duplicate-groups", "pin-copy", "unpin-copy",
        "radio-genre", "radio-weights", "radio-learn",
        "genre-alias"};
    std::optional<LegacySource::ProfileLease> legacyLease;
    if ((std::ranges::find(legacyOwners, command) != legacyOwners.end())) legacyLease.emplace(StoreGeneration::process(), false);
    if (command == "legacy-bridge") {
        const auto profile = AppPaths::resolveProfile();
        // The upgrade itself reports that a library is already on the new storage.
        if (arguments.empty() || arguments.front() == "upgrade" || !muzaiten::domain::HistoryPath::createdNew(profile))
            return runLegacyBridge(arguments, json);
        const StartupStorage::Report report{{{arguments.front(), profile.installationPath(),
            "This library was created new and never upgraded, so there is no older library to work with or go back to.", true}},
            "legacy-source"};
        if (json) muzaiten::core::ConsoleWriter(stdout) << muzaiten::native::dumpJson(report.json()) << '\n';
        else (void)fail(report.summary());
        return 2;
    }
    if (command == "checkpoint") {
        return runCheckpoint(arguments);
    }
    if (command == "search") {
        return runSearch(arguments, json);
    }
    if (command == "semantic-search") {
        return runSemanticSearch(arguments, json);
    }
    if (command == "genre-report") {
        return runGenreReport(arguments, json);
    }
    if (command == "features-status") {
        return runFeaturesStatus(arguments, json);
    }
    if (command == "duplicate-groups") {
        return runDuplicateGroups(arguments, json);
    }
    if (command == "pin-copy") {
        return runPinCopy(arguments, json);
    }
    if (command == "unpin-copy") {
        return runUnpinCopy(arguments, json);
    }
    if (command == "radio-genre") {
        return runRadioGenre(arguments, json);
    }
    if (command == "radio-taste") {
        return runRadioTaste(arguments);
    }
    if (command == "radio-weights") {
        return runRadioWeights(arguments, json);
    }
    if (command == "radio-learn") {
        return runRadioLearn(arguments, json);
    }
    if (command == "genre-alias") {
        return runGenreAlias(arguments, json);
    }

    if (command == "extensions") {
        const std::string verb = arguments.empty() ? "status" : takeFirst(arguments);
        if (verb == "list" || verb == "status") {
            if (arguments.size() > (verb == "status" ? 1 : 0))
                return fail("extensions list takes no arguments; status accepts an optional id");
            if (!arguments.empty()) args["id"] = takeFirst(arguments);
        } else if (verb == "check-updates") {
            if (arguments.size() > 1) return fail("check-updates accepts an optional extension ID");
            if (!arguments.empty()) args["id"] = takeFirst(arguments);
        } else if (verb == "auto-update") {
            if (arguments.size() != 2 || (arguments[1] != "on" && arguments[1] != "off"))
                return fail("Use extensions auto-update <id> on|off");
            args["id"] = arguments.front();
            args["enabled"] = (arguments[1] == "on");
        } else if (verb == "online-checks") {
            if (arguments != std::vector<std::string>{"on"} && arguments != std::vector<std::string>{"off"})
                return fail("Choose online-checks on or off");
            args["enabled"] = (arguments.front() == "on");
        } else if (verb == "install" || verb == "install-update") {
            const bool local = verb == "install";
            if (arguments.empty()) return fail("Supply the release archive or extension ID");
            if (local) args["archive"] = absoluteCleanPath(takeFirst(arguments));
            else args["id"] = takeFirst(arguments);
            while (!arguments.empty()) {
                const auto option = takeFirst(arguments);
                if (local && option == "--confirm-unsigned") args["confirm_unsigned"] = true;
                else if (local && option == "--adopt-local") args["adopt_local"] = true;
                else if (option == "--allow-offline-activation") args["allow_offline_activation"] = true;
                else if (local && option == "--signature" && !arguments.empty())
                    args["signature"] = absoluteCleanPath(takeFirst(arguments));
                else if (option == "--confirm-key" && !arguments.empty())
                    args["confirm_key"] = muzaiten::native::toUpperAscii(takeFirst(arguments));
                else return fail("Invalid extension install option");
            }
        } else if (verb == "enable" || verb == "update" || verb == "disable") {
            const bool enable = verb != "disable";
            const bool acknowledge = !enable && removeAll(arguments, "--acknowledge-backlog") > 0;
            if (arguments.empty()) return fail("Extension id is required");
            args["id"] = takeFirst(arguments);
            args["acknowledge_backlog"] = acknowledge;
            Json grants = Json::array();
            if (enable) {
                while (arguments.size() >= 2 && arguments.front() == "--grant") {
                    removeFirst(arguments);
                    grants.push_back(takeFirst(arguments));
                }
                if (!grants.empty()) args["grants"] = std::move(grants);
            }
            if (!arguments.empty()) return fail("Invalid extension approval or disable option");
        } else if (verb == "connect") {
            if (arguments.size() != 1) return fail("extensions connect needs an id");
            args["id"] = arguments.front();
        } else if (verb == "remove-connection") {
            if (arguments.size() != 3)
                return fail("extensions remove-connection needs an id, connection and generation");
            std::int64_t generation = 0;
            if (!parseInt64Strict(arguments.at(2), generation) || generation <= 0 || generation > 9007199254740991LL)
                return fail("Invalid connection generation");
            args["id"] = arguments.at(0);
            args["connection"] = arguments.at(1);
            args["generation"] = static_cast<int64_t>(generation);
        } else if (verb == "invoke") {
            if (arguments.size() < 2 || arguments.size() > 3)
                return fail("extensions invoke needs an id, action and optional JSON object");
            args["id"] = takeFirst(arguments);
            args["action"] = takeFirst(arguments);
            Json input = Json::object();
            if (!arguments.empty()) {
                const auto parsed = nj::parseJson(arguments.front());
                if (!parsed || !parsed->is_object())
                    return fail("Extension input must be a JSON object");
                input = *parsed;
            }
            args["input"] = std::move(input);
        } else return fail("Unknown extensions verb");
        command = "extensions-" + verb;
        arguments.clear();
    }
    if (command == "extensions-log") {
        if (arguments.size() != 1) return fail("extensions-log needs an extension ID");
        args["id"] = takeFirst(arguments);
    }

    if (command == "play-extension") {
        if (arguments.size() != 2) return fail("play-extension needs an extension ID and item ID");
        args["extension"] = arguments[0];
        args["item"] = arguments[1];
        arguments.clear();
    }
    bool runtimeStopWait = false;
    int runtimeStopTimeoutMs = 15000;
    if (command == "runtime") {
        if (arguments.empty()) {
            return fail("runtime needs a subcommand: start, status, or stop");
        }
        const std::string verb = takeFirst(arguments);
        if (verb == "start") {
            bool wait = true;
            bool sawWaitFlag = false;
            int timeoutMs = 15000;
            while (!arguments.empty()) {
                const std::string opt = takeFirst(arguments);
                if (opt == "--wait" && !sawWaitFlag) {
                    wait = true;
                    sawWaitFlag = true;
                } else if (opt == "--no-wait" && !sawWaitFlag) {
                    wait = false;
                    sawWaitFlag = true;
                } else if (opt == "--timeout" && !arguments.empty()) {
                    if (!parseIntStrict(takeFirst(arguments), timeoutMs) || timeoutMs < 0 || timeoutMs > 3600000) {
                        return fail("runtime start --timeout must be 0 to 3600000 ms");
                    }
                } else {
                    return fail("runtime start accepts [--wait | --no-wait] [--timeout MS]");
                }
            }
            const auto reportStartError = [json](const std::string &message) {
                if (json) {
                    const Json out{{"ok", false}, {"error", message}};
                    std::printf("%s\n", muzaiten::native::dumpJsonSafe(out).c_str());
                    return 1;
                }
                return fail(message);
            };
            // With Core asked for, the player itself creates, upgrades and
            // selects the library, which nobody else may hold meanwhile. Its
            // name is not known then. An empty name is the older storage.
            const bool core = StoreGeneration::coreRequested();
            std::optional<std::string> expectedGen;
            if (!core) {
                StoreGeneration::createIfRequested();
                const auto selected = StoreGeneration::process().selectedCore();
                expectedGen = selected ? selected->generationId().text() : std::string();
            }
            const std::string stateDir = AppPaths::stateDir(AppPaths::resolveProfile(), true);
            const std::string serverPath = IpcSocket::serverPath(stateDir);

            const auto probeRuntimeInfo = [&](Json &outInfo, int connectMs, int readMs) -> bool {
                const std::string encodedServer = serverPath;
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
                return nj::getBool(outInfo, "ok");
            };

            // With Core asked for, the selection is settled once the player is ready.
            const auto holdsOtherLibrary = [&](const Json &info) {
                if (core && nj::getBool(info, "startup_complete")) {
                    const auto selected = StoreGeneration::process().selectedCore();
                    expectedGen = selected ? selected->generationId().text() : std::string();
                }
                return expectedGen && nj::getString(info, "generation") != *expectedGen;
            };

            Json existing = Json::object();
            const bool running = probeRuntimeInfo(existing, 250, 1000);
            if (running && (!core || !wait || nj::getBool(existing, "startup_complete"))) {
                if (holdsOtherLibrary(existing)) {
                    return reportStartError("The running instance has a different store generation");
                }
                existing["started"] = false;
                existing["already_running"] = true;
                existing["waited"] = false;
                if (json) {
                    std::printf("%s\n", muzaiten::native::dumpJsonSafe(existing).c_str());
                } else {
                    std::printf("runtime already running (pid %lld, mode %s)\n",
                                static_cast<long long>(nj::getInt64(existing, "pid")),
                                nj::getBool(existing, "headless") ? "headless" : "desktop");
                    std::printf("runtime_socket: %s\n",
                                (nj::getString(existing, "runtime_socket", serverPath)).c_str());
                }
                return 0;
            }

            std::int64_t spawnedPid = 0;
            if (!running) {
                muzaiten::helper_paths::ResolveOptions runtimeOpts;
                runtimeOpts.envVar = "MUZAITEN_RUNTIME_BINARY";
                runtimeOpts.allowPathFallback = true;
                const std::string resolvedRuntime = muzaiten::helper_paths::resolveHelperExecutable(
                    "muzaiten-runtime", runtimeOpts);
                if (resolvedRuntime.empty()) {
                    return reportStartError("Runtime executable is not installed (muzaiten-runtime)");
                }
                if (!startDetachedNullIo(resolvedRuntime, spawnedPid) || spawnedPid <= 0) {
                    return reportStartError("Could not launch muzaiten-runtime");
                }
            }
            const std::int64_t awaitedPid = running ? nj::getInt64(existing, "pid") : spawnedPid;

            if (!wait) {
                const Json out{
                    {"ok", true},
                    {"started", true},
                    {"already_running", false},
                    {"waited", false},
                    {"pid", static_cast<int64_t>(spawnedPid)},
                    {"runtime_socket", serverPath},
                };
                if (json) {
                    std::printf("%s\n", muzaiten::native::dumpJsonSafe(out).c_str());
                } else {
                    std::printf("runtime started (pid %lld)\n", static_cast<long long>(spawnedPid));
                    std::printf("runtime_socket: %s\n", (serverPath).c_str());
                }
                return 0;
            }

            muzaiten::native::Deadline waitDeadline(timeoutMs);
            Json readyInfo = Json::object();
            bool becameReady = false;
            // Another start can win the profile. The player launched here then
            // exits, and the one that holds the profile lock is worth waiting for.
            // The owner writes its role into the lock file, as the sixth line. Work
            // that is no player also takes the lock, and no player follows it. A
            // record without a role may be on its way for a moment.
            std::optional<muzaiten::native::Deadline> recordDeadline;
            const auto playerHoldsProfile = [&] {
                const int fd = ::open(IpcSocket::lockPath(stateDir).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0) return false;
                const bool held = ::flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
                std::array<char, 1024> record{};
                const ssize_t size = held ? ::read(fd, record.data(), record.size()) : 0;
                ::close(fd);
                if (!held) return false;
                const std::string_view text(record.data(), size > 0 ? static_cast<std::size_t>(size) : 0);
                if (text.ends_with("\nruntime\n")) return true;
                if (std::ranges::count(text, '\n') >= 5) return false;
                if (!recordDeadline) recordDeadline.emplace(1000);
                return !recordDeadline->hasExpired();
            };
            while (!waitDeadline.hasExpired()) {
                if (probeRuntimeInfo(readyInfo, 200, 1000)) {
                    if (nj::getBool(readyInfo, "startup_complete")) {
                        becameReady = true;
                        break;
                    }
                    const Json upgrade = nj::getObjectOrEmpty(readyInfo, "upgrade");
                    if (core && nj::getString(upgrade, "state") == "closed") {
                        return reportStartError(nj::getString(upgrade, "detail", "The library stays closed"));
                    }
                    // The time limit is for the start of the player, not for a large library.
                    if (nj::getString(upgrade, "state") == "running")
                        waitDeadline = muzaiten::native::Deadline(timeoutMs);
                }
                if ((awaitedPid <= 0 || (::kill(static_cast<pid_t>(awaitedPid), 0) != 0 && errno == ESRCH)) && !playerHoldsProfile()) {
                    if (core) {
                        // The player has no terminal. The same look says why nothing opens.
                        LegacyUpgrade::Options look{AppPaths::resolveProfile()};
                        look.checkOnly = true;
                        if (const auto found = LegacyUpgrade::run(look); found.status == LegacyUpgrade::Status::Refused)
                            return reportStartError(found.detail);
                        StoreGeneration::process();
                    }
                    return reportStartError("muzaiten-runtime exited before becoming ready");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            if (!becameReady) {
                return reportStartError("Timed out waiting for muzaiten-runtime to become ready");
            }
            if (holdsOtherLibrary(readyInfo)) {
                return reportStartError("The running instance has a different store generation");
            }
            const bool started = nj::getInt64(readyInfo, "pid", spawnedPid) == spawnedPid;
            readyInfo["started"] = started;
            readyInfo["already_running"] = !started;
            readyInfo["waited"] = true;
            if (json) {
                std::printf("%s\n", muzaiten::native::dumpJsonSafe(readyInfo).c_str());
            } else {
                std::printf("runtime %s (pid %lld, mode %s)\n", started ? "started" : "already running",
                            static_cast<long long>(nj::getInt64(readyInfo, "pid", spawnedPid)),
                            nj::getBool(readyInfo, "headless") ? "headless" : "desktop");
                std::printf("runtime_socket: %s\n",
                            (nj::getString(readyInfo, "runtime_socket", serverPath)).c_str());
            }
            return 0;
        } else if (verb == "status") {
            if (!arguments.empty()) {
                return fail("runtime status takes no arguments");
            }
            command = "runtime-info";
        } else if (verb == "stop") {
            bool wait = true;
            bool sawWaitFlag = false;
            while (!arguments.empty()) {
                const std::string opt = takeFirst(arguments);
                if (opt == "--wait" && !sawWaitFlag) {
                    wait = true;
                    sawWaitFlag = true;
                } else if (opt == "--no-wait" && !sawWaitFlag) {
                    wait = false;
                    sawWaitFlag = true;
                } else if (opt == "--timeout" && !arguments.empty()) {
                    if (!parseIntStrict(takeFirst(arguments), runtimeStopTimeoutMs)
                        || runtimeStopTimeoutMs < 0 || runtimeStopTimeoutMs > 3600000) {
                        return fail("runtime stop --timeout must be 0 to 3600000 ms");
                    }
                } else {
                    return fail("runtime stop accepts [--wait | --no-wait] [--timeout MS]");
                }
            }
            runtimeStopWait = wait;
            args["wait"] = wait;
            command = "runtime-shutdown";
        } else {
            return fail("runtime needs a subcommand: start, status, or stop");
        }
    }

    const auto isQueueSliceArg = [](const std::string &word) {
        return word == "--offset"
            || word == "--limit"
            || word == "--around-current"
            || word.starts_with("--offset=")
            || word.starts_with("--limit=");
    };
    if (command == "queue" && !arguments.empty()
        && std::ranges::any_of(arguments, isQueueSliceArg)) {
        bool sawOffset = false;
        bool sawLimit = false;
        bool sawAround = false;
        while (!arguments.empty()) {
            const std::string opt = takeFirst(arguments);
            if (opt == "--around-current" && !sawAround) {
                sawAround = true;
                args["around_current"] = true;
            } else if ((opt == "--offset" || opt.starts_with("--offset=")) && !sawOffset) {
                sawOffset = true;
                std::string value;
                if (opt.starts_with("--offset=")) {
                    value = opt.substr(9);
                } else {
                    if (arguments.empty()) {
                        return fail("queue --offset needs a non-negative integer");
                    }
                    value = takeFirst(arguments);
                }
                std::int64_t offset = -1;
                if (!parseInt64Strict(value, offset) || offset < 0 || offset > std::numeric_limits<int>::max()) {
                    return fail("queue --offset needs a non-negative integer");
                }
                args["offset"] = static_cast<int64_t>(offset);
            } else if ((opt == "--limit" || opt.starts_with("--limit=")) && !sawLimit) {
                sawLimit = true;
                std::string value;
                if (opt.starts_with("--limit=")) {
                    value = opt.substr(8);
                } else {
                    if (arguments.empty()) {
                        return fail("queue --limit needs a non-negative integer");
                    }
                    value = takeFirst(arguments);
                }
                std::int64_t limit = -1;
                if (!parseInt64Strict(value, limit) || limit < 0 || limit > std::numeric_limits<int>::max()) {
                    return fail("queue --limit needs a non-negative integer");
                }
                args["limit"] = static_cast<int64_t>(limit);
            } else {
                return fail("queue slice accepts --offset N, --limit N, and --around-current");
            }
        }
    } else if (command == "jump"
               || (command == "queue" && !arguments.empty())) {
        if (!takeRevision(arguments, args) || arguments.size() != 1)
            return fail("queue jump needs one row index or occurrence ID and an optional revision");
        command = "queue-jump";
        const auto target = arguments.front();
        if (target.starts_with("occurrence_")) {
            args["occurrence"] = target;
        } else {
            int index = -1;
            if (!parseIntStrict(target, index) || index < 0) return fail("queue jump needs a row index or occurrence ID");
            args["index"] = index;
        }
    } else if (command == "enqueue") {
        if (!takeTarget(arguments, args, {"recording", "file",
                                          "playlist", "occurrence"})
            || !takeRevision(arguments, args)) return fail("Invalid enqueue target or revision");
        const bool portable = args.contains("recording") || args.contains("file")
            || args.contains("playlist") || args.contains("occurrence");
        Json paths = Json::array();
        bool play = false;
        bool next = false;
        bool stdin0 = false;
        for (const std::string &word : arguments) {
            if (word == "--play") {
                play = true;
            } else if (word == "--next") {
                next = true;
            } else if (word == "--stdin0") {
                stdin0 = true; // read NUL-separated paths from stdin (used by the picker)
            } else if (word.starts_with("--")) {
                return fail(std::format("unknown enqueue option \"{}\"", word));
            } else {
                // Resolve against the client's cwd; the server has its own.
                paths.push_back(absoluteCleanPath(word));
            }
        }
        if (portable && (stdin0 || !paths.empty()))
            return fail("Use a portable enqueue target or paths");
        if (stdin0) {
            std::string raw;
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
                if (n > 0) {
                    raw.append(buf, static_cast<std::ptrdiff_t>(n));
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            const auto chunks = muzaiten::native::split(raw, '\0');
            for (const std::string_view chunk : chunks) {
                if (!chunk.empty()) {
                    paths.push_back(std::string(chunk));
                }
            }
        }
        if (!portable && paths.empty()) return fail("enqueue needs paths or a portable target");
        if (!portable) args["paths"] = std::move(paths);
        if (play) {
            args["play"] = true;
        }
        if (next) {
            args["next"] = true;
        }
    } else if (command == "scrobble-backfill") {
        if (arguments.empty()) {
            return fail("scrobble-backfill needs a service: listenbrainz, lastfm, status, or cancel");
        }
        const std::string service = muzaiten::native::toLowerAscii(arguments.front());
        if (service == "reset") {
            if (arguments.size() < 2) {
                return fail("scrobble-backfill reset needs a service: listenbrainz or lastfm");
            }
            const std::string target = muzaiten::native::toLowerAscii(arguments.at(1));
            if (target != "listenbrainz" && target != "lastfm") {
                return fail("scrobble-backfill reset service must be listenbrainz or lastfm");
            }
            args["service"] = service;
            args["target"] = target;
        } else if (service != "listenbrainz" && service != "lastfm"
                   && service != "status" && service != "cancel") {
            return fail("scrobble-backfill service must be listenbrainz, lastfm, status, cancel, or reset");
        } else {
            args["service"] = service;
        }
    } else if (command == "start-taste-radio") {
        if (arguments.size() != 1 || !TasteProfiles::validName(arguments.front())) {
            return fail("start-taste-radio needs one local taste seed name.");
        }
        args["name"] = arguments.front();
    } else if (command == "start-radio" || command == "play-file") {
        std::vector<std::string> targets{"recording", "file"};
        if (command == "play-file") {
            targets.push_back("occurrence");
            targets.push_back("playlist");
        }
        if (!takeTarget(arguments, args, targets))
            return fail("Invalid portable playback target");
        const bool portable = !args.empty();
        if (!takeRevision(arguments, args) || (portable ? !arguments.empty() : arguments.size() != 1))
            return fail("Use one library path or portable playback target");
        if (!portable) args["path"] = absoluteCleanPath(arguments.front());
    } else if (command == "start-artist-radio") {
        if (arguments.empty()) {
            return fail("start-artist-radio needs an artist name");
        }
        args["artist"] = joinStd(arguments, " ");
    } else if (command == "start-mix") {
        if (arguments.empty()) {
            return fail("start-mix needs a mode: rediscovery or deepcuts");
        }
        args["mode"] = muzaiten::native::toLowerAscii(arguments.front());
    } else if (command == "radio-reasons") {
        if (!arguments.empty()) {
            return fail("radio-reasons does not take arguments");
        }
    } else if (command == "seek") {
        double seconds = 0.0;
        bool relative = false;
        if (arguments.empty() || !parseTime(arguments.front(), seconds, relative)) {
            return fail("seek needs a position: seconds, mm:ss, or +/-seconds");
        }
        args[relative ? "offset_ms" : "ms"] = seconds * 1000.0;
    } else if (command == "volume") {
        if (arguments.empty()) {
            return fail("volume needs a value: 0-100 or +/-N");
        }
        const std::string value = arguments.front();
        double percent = 0.0;
        if (!parseDoubleStrict(value, percent) || !std::isfinite(percent)) {
            return fail(std::format("volume value \"{}\" is not a number", value));
        }
        const bool relative = value.starts_with('+') || value.starts_with('-');
        args[relative ? "delta_percent" : "percent"] = percent;
    } else if (command == "repeat") {
        if (arguments.size() != 1) {
            return fail("repeat needs one mode: off, one, or all");
        }
        const std::string mode = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(takeFirst(arguments)));
        if (mode != "off" && mode != "one" && mode != "all") {
            return fail("repeat mode must be off, one, or all");
        }
        args["mode"] = mode;
    } else if (command == "shuffle") {
        if (arguments.size() != 1) {
            return fail("shuffle needs one mode: off, queue, library, or radio");
        }
        const std::string mode = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(takeFirst(arguments)));
        if (mode != "off" && mode != "queue"
            && mode != "library" && mode != "radio") {
            return fail("shuffle mode must be off, queue, library, or radio");
        }
        args["mode"] = mode;
    } else if (command == "prefer" || command == "rate") {
        if (!takeRevision(arguments, args)
            || !takeTarget(arguments, args, {"recording", "file", "occurrence"}))
            return fail("Invalid annotation target or revision");
        const bool prefer = command == "prefer";
        if (prefer) {
            if (arguments.size() != 1 || (arguments.front() != "like"
                && arguments.front() != "dislike" && arguments.front() != "clear"))
                return fail("prefer needs like, dislike, or clear");
            args["preference"] = takeFirst(arguments);
        } else {
            if (arguments.empty()) {
                return fail("rate needs a value: 0-5 stars, \"raw <0-100>\", or \"clear\"");
            }
            std::string value = takeFirst(arguments);
            if (value == "clear") {
                args["clear"] = true;
            } else {
                bool raw = false;
                if (value == "raw") {
                    raw = true;
                    if (arguments.empty()) {
                        return fail("rate raw needs a 0-100 value");
                    }
                    value = takeFirst(arguments);
                }
                double number = 0.0;
                const double max = raw ? 100.0 : 5.0;
                if (!parseDoubleStrict(value, number) || !std::isfinite(number) || number < 0.0 || number > max) {
                    return fail(std::format("rate value \"{}\" must be 0-{}", value, max));
                }
                args["rating"] = static_cast<int>(std::lround(raw ? number : number * 20.0));
            }
        }
        if (!arguments.empty()) return fail("Unexpected annotation argument");
    } else if (command == "telemetry-query") {
        if (arguments.empty()) {
            return fail("telemetry-query needs a subcommand: status, enable, disable, or artwork");
        }
        const std::string sub = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(takeFirst(arguments)));
        if (sub == "status") {
            if (!arguments.empty()) {
                return fail("telemetry-query status accepts only --json");
            }
            command = "debug-telemetry-status";
        } else if (sub == "enable" || sub == "disable") {
            const bool enable = (sub == "enable");
            args["enabled"] = enable;
            while (!arguments.empty()) {
                const std::string opt = takeFirst(arguments);
                if (enable && (opt == "--path" || opt.starts_with("--path="))) {
                    std::string value;
                    if (opt.starts_with("--path=")) {
                        value = opt.substr(7);
                    } else {
                        if (arguments.empty()) {
                            return fail("telemetry-query enable --path needs a file path");
                        }
                        value = takeFirst(arguments);
                    }
                    if (muzaiten::native::trimUnicode(value).empty()) {
                        return fail("telemetry-query enable --path needs a non-empty file path");
                    }
                    args["path"] = absoluteCleanPath(value);
                } else {
                    return fail(std::format("unknown telemetry-query option \"{}\"", opt));
                }
            }
            command = "debug-telemetry-set";
        } else if (sub == "artwork") {
            while (!arguments.empty()) {
                const std::string opt = takeFirst(arguments);
                if (opt == "--missing") {
                    args["only_missing"] = true;
                } else if (opt == "--limit" || opt.starts_with("--limit=")) {
                    std::string value;
                    if (opt.starts_with("--limit=")) {
                        value = opt.substr(8);
                    } else {
                        if (arguments.empty()) {
                            return fail("telemetry-query artwork --limit needs a positive integer");
                        }
                        value = takeFirst(arguments);
                    }
                    std::int64_t limitVal = 0;
                    if (!parseInt64Strict(value, limitVal) || limitVal < 1 || limitVal > 500) {
                        return fail("telemetry-query artwork --limit must be 1 to 500");
                    }
                    args["limit"] = static_cast<int64_t>(limitVal);
                } else if (opt == "--offset" || opt.starts_with("--offset=")) {
                    std::string value;
                    if (opt.starts_with("--offset=")) {
                        value = opt.substr(9);
                    } else {
                        if (arguments.empty()) {
                            return fail("telemetry-query artwork --offset needs a non-negative integer");
                        }
                        value = takeFirst(arguments);
                    }
                    std::int64_t offsetVal = -1;
                    if (!parseInt64Strict(value, offsetVal) || offsetVal < 0 || offsetVal > std::numeric_limits<int>::max()) {
                        return fail("telemetry-query artwork --offset needs a non-negative integer");
                    }
                    args["offset"] = static_cast<int64_t>(offsetVal);
                } else if (opt == "--view" || opt.starts_with("--view=")) {
                    std::string value;
                    if (opt.starts_with("--view=")) {
                        value = opt.substr(7);
                    } else {
                        if (arguments.empty()) {
                            return fail("telemetry-query artwork --view needs a view name");
                        }
                        value = takeFirst(arguments);
                    }
                    args["view"] = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(value));
                } else {
                    return fail(std::format("unknown telemetry-query artwork option \"{}\"", opt));
                }
            }
            command = "debug-telemetry-explain-artwork";
        } else {
            return fail("telemetry-query subcommand must be status, enable, disable, or artwork");
        }
    } else if (!arguments.empty() && !command.starts_with('-')) {
        return fail(std::format("{} takes no \"{}\". Nothing was done", command, arguments.front()));
    }

    const bool startsUp = command == "runtime-info" || command == "runtime-shutdown";
    if (!startsUp || !runtimeWithoutLibrary()) {
        // The older storage has no name. Sending that too lets a player on Core refuse.
        const auto core = StoreGeneration::process().selectedCore();
        args["store_generation"] = core ? core->generationId().text() : std::string();
    }
    const std::string stateDirStd = AppPaths::stateDir(AppPaths::resolveProfile(), true);
    const std::string stateDir = stateDirStd;
    const std::string encodedServerPath = IpcSocket::serverPath(stateDirStd);
    const std::string serverPath = encodedServerPath;
    const std::string_view serverPathView(encodedServerPath);
    const muzaiten::native::Deadline connectDeadline(connectTimeoutMs);
    muzaiten::native::UnixClientSocket socket;
    if (!socket.connect(serverPathView, connectTimeoutMs)) {
        muzaiten::native::UnixClientSocket owner;
        const bool starting = connectToDesktopOwner(owner, stateDir, connectDeadline, true).empty();
        socket.close();
        if (!socket.connect(serverPathView, static_cast<int>(connectDeadline.remainingTimeMs()))) {
            const bool describe = json && command == "runtime-info";
            const std::string message = starting
                ? "The desktop is open but its runtime is not ready. Check runtime_state in instance --json."
                : std::format("cannot connect to {} (is muzaiten running?)", serverPath);
            if (!describe && !(starting && json)) return fail(message);
            Json reply{{"ok", false}, {"error", message}};
            // A launcher checks the selected store before it activates a desktop without a runtime.
            if (describe) {
                reply["running"] = false;
                reply["profile"] = IpcSocket::profileId(stateDir);
                reply["generation"] = nj::getString(args, "store_generation");
            }
            std::puts(muzaiten::native::dumpJsonSafe(reply).c_str());
            return 1;
        }
    }

    const bool deferredRadioStart = command == "start-artist-radio"
        || command == "start-mix"
        || command == "start-taste-radio";
    if (deferredRadioStart && !args.contains("timeout_ms")) {
        args["timeout_ms"] = radioStartServerTimeoutMs;
    }

    int runtimePeerPidFd = -1;
    const auto closeRuntimePidFd = muzaiten::native::makeScopeGuard([&] {
        if (runtimePeerPidFd >= 0) ::close(runtimePeerPidFd);
    });
    if (command == "runtime-shutdown" && runtimeStopWait) {
        runtimePeerPidFd = openPeerPidFd(socket.fd());
    }

    const Json request{{"command", command}, {"args", args}};
    const std::string encodedRequest = muzaiten::native::dumpJsonSafe(request) + '\n';

    const bool releaseRequest = command == "extensions-install" || command == "extensions-check-updates";
    const int waitTimeoutMs = command == "extensions-install-update" ? releaseDownloadTimeoutMs
        : releaseRequest ? releaseTimeoutMs
        : (command == "runtime-shutdown" && runtimeStopWait) ? runtimeStopTimeoutMs
        : deferredRadioStart ? radioStartClientTimeoutMs : replyTimeoutMs;
    muzaiten::native::Deadline deadline(waitTimeoutMs);
    if (!socket.writeAll(encodedRequest, waitTimeoutMs)) {
        return fail("no reply from muzaiten");
    }
    const auto replyLine = socket.readLine(64 * 1024 * 1024, static_cast<int>(deadline.remainingTimeMs()));
    if (!replyLine.has_value()) {
        return fail("no reply from muzaiten");
    }

    const auto parsedResponse = muzaiten::native::parseJson(*replyLine);
    Json response = (parsedResponse && parsedResponse->is_object()) ? *parsedResponse : Json::object();
    if (command == "runtime-shutdown" && runtimeStopWait && nj::getBool(response, "ok")) {
        socket.close();
        if (runtimePeerPidFd >= 0) {
            if (!waitPidFdExit(runtimePeerPidFd, deadline)) {
                return fail("timed out waiting for runtime process exit");
            }
            response["exited"] = true;
        }
    }
    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(response).c_str());
        return nj::getBool(response, "ok") ? 0 : 1;
    }
    if (!nj::getBool(response, "ok")) {
        return fail(nj::getString(response, "error", "unknown error"));
    }
    if (command == "extensions-log") {
        for (const auto &line : nj::getArrayOrEmpty(response, "lines"))
            std::puts((nj::getStringOr(line)).c_str());
        return 0;
    }
    if (command.starts_with("extensions-")) {
        if (response.contains("extensions")) {
            const Json values = nj::getArrayOrEmpty(response, "extensions");
            for (const auto &extension : values) {
                const std::int64_t oldest = nj::getInt64(extension, "oldest_unacked_ms");
                const std::int64_t age = oldest > 0 ? std::max<std::int64_t>(0, nowEpochMs() - oldest) / 1000 : 0;
                const std::vector<std::string> granted = nj::getStringList(extension, "granted");
                std::printf("%s\t%s\tbacklog=%lld\toldest=%llds\tdiagnostics=%d\t%s\tgranted=%s\n",
                    (nj::getString(extension, "id")).c_str(),
                    (nj::getString(extension, "state")).c_str(),
                    static_cast<long long>(nj::getInt64(extension, "outbox_backlog")),
                    static_cast<long long>(age), nj::getInt(extension, "diagnostic_count"),
                    (nj::getString(extension, "last_error")).c_str(),
                    joinStd(granted, ",").c_str());
                const Json compatibility = nj::getObjectOrEmpty(extension, "compatibility");
                const std::vector<std::string> missing = nj::getStringList(compatibility, "missing");
                if (!missing.empty()) std::printf("  missing: %s\n", joinStd(missing, ", ").c_str());
                std::printf("  %s, %s\n", nj::getString(extension, "source") == "managed" ? "Managed" : "Locally managed",
                            extensionTrust(extension).c_str());
                if (!nj::getString(extension, "remote_version").empty())
                    std::printf("  Update available: %s %s\n", (nj::getString(extension, "remote_version")).c_str(),
                                (nj::getString(extension, "release_hold")).c_str());
                if (command != "extensions-status") continue;
                std::printf("  Auto-update: %s\n", nj::getBool(extension, "auto_update") ? "on" : "off");
                if (!nj::getString(extension, "auto_update_reason").empty())
                    std::printf("  %s\n", (nj::getString(extension, "auto_update_reason")).c_str());
                if (!nj::getString(extension, "failed_version").empty())
                    std::printf("  Rolled back version: %s (%s)\n", (nj::getString(extension, "failed_version")).c_str(),
                                (nj::getString(extension, "rollback_reason")).c_str());
                const auto pending = nj::getInt64(extension, "credential_cleanup_pending");
                const auto unindexed = nj::getInt64(extension, "credential_cleanup_unindexed");
                if (pending || unindexed)
                    std::printf("  credential cleanup pending: %lld slots, %lld unindexed connections\n",
                                static_cast<long long>(pending), static_cast<long long>(unindexed));
                const auto cleanupError = nj::getString(extension, "credential_cleanup_error");
                if (!cleanupError.empty()) std::printf("  %s\n", (cleanupError).c_str());
                if (nj::getBool(extension, "update_available")) {
                    const Json *changed = nj::findField(extension, "capabilities_changed");
                    const auto oldVersion = singleLine(nj::getString(extension, "approved_version"));
                    std::printf("  update: %s -> %s (capabilities %s)\n",
                        oldVersion.empty() ? "unknown" : (oldVersion).c_str(),
                        singleLine(nj::getString(extension, "version")).c_str(),
                        (!changed || changed->is_null()) ? "unknown" : nj::getBoolOr(*changed) ? "changed" : "unchanged");
                }
                for (const auto &status : nj::getArrayOrEmpty(extension, "readiness")) {
                    std::printf("  %s\t%s\t%s\t%s\n", (nj::getString(status, "capability")).c_str(),
                        (nj::getString(status, "state")).c_str(),
                        (nj::getString(status, "connection")).c_str(),
                        (nj::getString(status, "reason")).c_str());
                }
                for (const auto &connection : nj::getArrayOrEmpty(extension, "connections")) {
                    const Json work = nj::getObjectOrEmpty(connection, "work");
                    const auto count = [&work](std::string_view key) {
                        const Json *field = nj::findField(work, key);
                        return (field && field->is_number()) ? std::to_string(nj::getInt64Or(*field)) : "unknown";
                    };
                    const Json *wake = nj::findField(work, "next_wake_ms");
                    const auto state = nj::getBool(connection, "retired") ? "retired"
                        : nj::getBool(connection, "connected") ? "connected" : "disconnected";
                    std::printf("  connection=%s\tgeneration=%lld\t%s\tactive=%s\tpending=%s\tunknown=%s\tnext_wake_ms=%s\n",
                        (nj::getString(connection, "connection")).c_str(),
                        static_cast<long long>(nj::getInt64(connection, "generation")), state,
                        (count("active")).c_str(), (count("pending")).c_str(),
                        (count("unknown")).c_str(), (wake && wake->is_number()) ? (std::to_string(nj::getInt64Or(*wake))).c_str() : "none");
                }
            }
            const Json secrets = nj::getObjectOrEmpty(response, "secret_storage");
            if (command == "extensions-status" && !secrets.empty())
                std::printf("Credential storage: %s (%s)\n", (nj::getString(secrets, "backend")).c_str(),
                            (nj::getString(secrets, "state")).c_str());
            if (values.empty()) std::printf("No extensions found\n");
            if (!nj::getBool(response, "storage_ready"))
                std::printf("Report storage is not ready: %s\n", (nj::getString(response, "storage_error")).c_str());
        } else if (response.contains("trust")) {
            std::printf("Installed %s %s (%s)\n", (nj::getString(response, "id")).c_str(),
                        (nj::getString(response, "version")).c_str(), extensionTrust(response).c_str());
            if (nj::getBool(response, "review_required")) {
                const std::vector<std::string> added = nj::getStringList(response, "added_capabilities");
                std::printf("  Review required before activation: %s\n", joinStd(added, ", ").c_str());
            }
        } else if (command == "extensions-invoke") {
            std::printf("Action accepted: request %lld\n", static_cast<long long>(nj::getInt64(response, "request")));
        } else std::printf("Extension change accepted\n");
        return 0;
    }
    if (command == "debug-telemetry-status" || command == "debug-telemetry-set") {
        std::printf("enabled: %s\n", nj::getBool(response, "enabled") ? "yes" : "no");
        std::printf("session_id: %s\n", (nj::getString(response, "session_id")).c_str());
        std::printf("trace_path: %s\n", (nj::getString(response, "trace_path")).c_str());
        std::printf("events_written: %lld\n",
                    static_cast<long long>(nj::getInt64(response, "events_written")));
        std::printf("events_dropped: %lld\n",
                    static_cast<long long>(nj::getInt64(response, "events_dropped")));
        std::printf("umber_clients_reporting: %d\n",
                    nj::getInt(response, "umber_clients_reporting"));
        return 0;
    }
    if (command == "debug-telemetry-explain-artwork") {
        std::printf("session_id: %s  view: %s  tier: %d  inspected: %d  ready: %d  pending: %d  thumbhash_only: %d  fallback: %d\n",
                    (nj::getString(response, "session_id")).c_str(),
                    (nj::getString(response, "view")).c_str(),
                    nj::getInt(response, "requested_tier"),
                    nj::getInt(response, "total_inspected"),
                    nj::getInt(response, "ready_count"),
                    nj::getInt(response, "pending_count"),
                    nj::getInt(response, "thumbhash_only_count"),
                    nj::getInt(response, "fallback_count"));
        const Json rows = nj::getArrayOrEmpty(response, "rows");
        for (const auto &row : rows) {
            const int highestDiskTier = nj::getInt(row, "highest_disk_tier");
            const bool extSubjHit = nj::getBool(row, "ext_subject_hit");
            const int extSubjTier = nj::getInt(row, "ext_subject_tier");
            const bool provisional = nj::getBool(row, "ext_artwork_provisional");
            const std::string subjUri = nj::getString(row, "ext_subject_uri");
            std::vector<std::string> extras;
            if (highestDiskTier > 0) extras.push_back(std::format("disk={}", highestDiskTier));
            if (extSubjHit) extras.push_back(std::format("subj={}", extSubjTier));
            if (provisional) extras.push_back("provisional");
            if (!subjUri.empty()) extras.push_back(subjUri);
            std::printf("%4d\t%s\t%s\t%s\t%s%s%s\n",
                        nj::getInt(row, "index", -1),
                        (nj::getString(row, "verdict")).c_str(),
                        (nj::getString(row, "reason_code")).c_str(),
                        (nj::getString(row, "title")).c_str(),
                        (nj::getString(row, "art_key")).c_str(),
                        extras.empty() ? "" : "\t",
                        joinStd(extras, " ").c_str());
        }
        return 0;
    }
    if (command == "runtime-info") {
        std::printf("pid: %lld\n", static_cast<long long>(nj::getInt64(response, "pid")));
        std::printf("mode: %s\n", nj::getBool(response, "headless") ? "headless" : "desktop");
        std::printf("version: %s\n", (nj::getString(response, "version")).c_str());
        std::printf("profile: %s\n", (nj::getString(response, "profile")).c_str());
        const std::string gen = nj::getString(response, "generation");
        if (!gen.empty()) {
            std::printf("generation: %s\n", (gen).c_str());
        }
        std::printf("incarnation: %lld\n", static_cast<long long>(nj::getInt64(response, "incarnation")));
        std::printf("startup_complete: %s\n", nj::getBool(response, "startup_complete") ? "yes" : "no");
        std::printf("runtime_socket: %s\n", (nj::getString(response, "runtime_socket")).c_str());
        std::printf("connected_clients: %d\n", nj::getInt(response, "connected_clients"));
        std::printf("queue_total_count: %d\n", nj::getInt(response, "queue_total_count"));
        return 0;
    }
    if (command == "runtime-shutdown") {
        const long long pid = static_cast<long long>(nj::getInt64(response, "pid"));
        if (nj::getBool(response, "drained")) {
            std::printf("runtime stopped (pid %lld, exit %d)\n", pid, nj::getInt(response, "exit_code"));
        } else {
            std::printf("runtime shutdown requested (pid %lld)\n", pid);
        }
        return 0;
    }
    if (command == "queue") {
        const Json tracks = nj::getArrayOrEmpty(response, "tracks");
        const int current = nj::getInt(response, "index", -1);
        const int offset = nj::getInt(response, "offset", 0);
        const int totalCount = nj::getInt(response, "total_count", static_cast<int>(tracks.size()));
        const bool sliced = nj::getBool(response, "sliced", false);
        for (size_t i = 0; i < tracks.size(); ++i) {
            const Json &track = tracks.at(i);
            const int row = nj::getInt(track, "index", offset + static_cast<int>(i));
            std::printf("%c %3d  %s\n", row == current ? '>' : ' ', row,
                        (trackLine(track)).c_str());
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
                        nj::getBool(response, "has_more") ? " (more available)" : "");
        }
        return 0;
    }
    if (command == "scrobble-backfill") {
        // "status" replies carry BackfillStatus fields directly (no "backfill"
        // key); "cancel" and the service starters reply with {"backfill": ...}.
        if (!response.contains("backfill")) {
            const std::string service = nj::getString(response, "service");
            const bool running = nj::getBool(response, "running");
            std::printf("service: %s\n", (service.empty() ? "(none)" : service).c_str());
            std::printf("running: %s\n", running ? "yes" : "no");
            std::printf("processed: %s\n", std::format("{:.0f}", nj::getDouble(response, "processed")).c_str());
            std::printf("stored: %s\n", std::format("{:.0f}", nj::getDouble(response, "inserted")).c_str());
            const std::int64_t reachedTs = static_cast<std::int64_t>(nj::getDouble(response, "reachedTs"));
            if (reachedTs > 0) {
                std::printf("reached: %s\n", (formatLocalIsoDateTime(reachedTs)).c_str());
            }
            const std::int64_t total = static_cast<std::int64_t>(nj::getDouble(response, "totalListens"));
            if (total > 0) {
                std::printf("total: %s\n", (std::to_string(total)).c_str());
            }
            const std::string message = nj::getString(response, "message");
            if (!message.empty()) {
                std::printf("message: %s\n", (message).c_str());
            }
            return 0;
        }
        const std::string service = nj::getString(response, "service");
        const std::string state = nj::getString(response, "backfill", "started");
        if (service.empty()) {
            std::printf("%s\n", (state).c_str());
        } else {
            std::printf("%s: %s\n", (service).c_str(), (state).c_str());
        }
        return 0;
    }
    if (command == "start-radio" || command == "start-artist-radio"
        || command == "stop-radio" || command == "start-taste-radio") {
        std::printf("radio: %s\n", (nj::getString(response, "radio")).c_str());
        return 0;
    }
    if (command == "start-mix") {
        std::printf("mix: %s\n", (nj::getString(response, "mix")).c_str());
        return 0;
    }
    if (command == "radio-reasons") {
        printRadioReasons(response);
        return 0;
    }
    // Plain "status" replies carry the canonical track JSON at the top level,
    // while command replies wrap it under response["status"].
    Json statusObject = response;
    const Json nestedStatus = nj::getObjectOrEmpty(response, "status");
    if (nj::getValue(nestedStatus, "playback").is_object()
        || nj::getValue(nestedStatus, "track").is_object()) {
        statusObject = nestedStatus;
    }
    printStatus(statusObject);
    return 0;
} catch (const StartupStorage::Failure &failure) {
    return fail(failure.report.summary());
} catch (const StoreGeneration::Refusal &refusal) {
    if (const auto info = runtimeWithoutLibrary(); info && nj::getString(*info, "state") == "running")
        return fail("The library is being upgraded. Try again when it is ready.");
    const std::string reason(refusal.what());
    return fail(refusal.path.empty() ? reason : std::format("{} ({})", reason, refusal.path));
}

}

int main(int argc, char **argv)
{
    const int result = runProgram(argc, argv);
    const bool runtime = argc > 0 && executableBasename(argv[0]) == "muzaiten-runtime";
    if (result != 0 || runtime || (std::fflush(stdout) == 0 && std::ferror(stdout) == 0)) return result;
    std::fputs("muzaiten: Could not write the output\n", stderr);
    return 1;
}
