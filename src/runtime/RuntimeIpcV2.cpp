#include "runtime/RuntimeIpcV2Internal.h"
#include "runtime/FilesListing.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/StorageWorker.h"
#include "app/OlderDatabases.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "db/AsyncStoreWorker.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "native/Json.h"

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace muzaiten::runtime_ipc_detail {

Json makeError(const std::string &message, const std::string &code)
{
    Json out{{"error", message}};
    if (!code.empty()) out["code"] = code;
    return out;
}

int parseClampedInt(const Json &args, std::string_view key, int fallback, int minVal, int maxVal)
{
    if (!nj::hasField(args, key)) return fallback;
    const std::int64_t raw = nj::getInt64(args, key, fallback);
    return static_cast<int>(std::clamp<std::int64_t>(raw, minVal, maxVal));
}

// Computes [start, end) slice bounds for a collection of `total` items.
// `limit == 0` is unbounded and returns all items from `start` through `total`.
std::pair<int, int> computeCollectionSlice(int total, int offset, int limit) noexcept
{
    const int start = std::clamp(offset, 0, total);
    if (limit <= 0) {
        return {start, total};
    }
    const int remaining = total - start;
    return {start, start + std::min(remaining, limit)};
}

std::string hashHexShort(std::string_view input)
{
    return sha256HexStr(input).substr(0, 32);
}

std::string subjectKindName(ExtensionCatalogue::SubjectKind kind)
{
    using ExtensionCatalogue::SubjectKind;
    switch (kind) {
    case SubjectKind::Track: return "track";
    case SubjectKind::Recording: return "recording";
    case SubjectKind::Release: return "release";
    case SubjectKind::ReleaseGroup: return "release_group";
    case SubjectKind::Artist: return "artist";
    case SubjectKind::Work: return "work";
    case SubjectKind::Playlist: return "playlist";
    case SubjectKind::Genre: return "genre";
    case SubjectKind::Link: return "link";
    }
    return "track";
}

Json trackSessionJson(const ExtensionCatalogue::Session &session)
{
    return Json{{"extension_id", session.extension},
                {"connection_id", session.connection.id},
                {"connection_generation", session.connection.generation},
                {"process_generation", static_cast<std::int64_t>(session.processGeneration)}};
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

using muzaiten::runtime_ipc_detail::absoluteFilePath;
using muzaiten::runtime_ipc_detail::absoluteParentDir;
using muzaiten::runtime_ipc_detail::cleanAbsolutePath;
using muzaiten::runtime_ipc_detail::cleanPath;
using muzaiten::runtime_ipc_detail::completeBaseName;
using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::fileName;
using muzaiten::runtime_ipc_detail::formatEpochUtcYmdHm;
using muzaiten::runtime_ipc_detail::fromFsPath;
using muzaiten::runtime_ipc_detail::hashHexShort;
using muzaiten::runtime_ipc_detail::homeDir;
using muzaiten::runtime_ipc_detail::joinPath;
using muzaiten::runtime_ipc_detail::joinStrings;
using muzaiten::runtime_ipc_detail::kDefaultListLimit;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mapValue;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseInt64Or;
using muzaiten::runtime_ipc_detail::parseIntOr;
using muzaiten::runtime_ipc_detail::pathExists;
using muzaiten::runtime_ipc_detail::pathIsDir;
using muzaiten::runtime_ipc_detail::pathIsExecutable;
using muzaiten::runtime_ipc_detail::sha256HexStr;
using muzaiten::runtime_ipc_detail::subjectKindName;
using muzaiten::runtime_ipc_detail::suffixLower;
using muzaiten::runtime_ipc_detail::toFsPath;
using muzaiten::runtime_ipc_detail::trackSessionJson;

constexpr int kDefaultSearchLimit = 100;

std::string inferNoticeSeverity(const std::string &message)
{
    const std::string lower = muzaiten::native::toLowerAscii(message);
    static const std::vector<std::string> kErrorTerms{
        "failed",       "fail",        "error",
        "unable",       "could not",   "cannot",
        "can't",        "expired",     "unavailable",
        "stalled",      "refused",     "denied",
        "rejected",     "corrupt",     "damaged",
        "missing",      "timed out",   "timeout",
        "unreachable",  "broken",      "invalid",
        "unauthorized", "forbidden",   "no radio tracks",
    };
    for (const std::string &term : kErrorTerms) {
        if (lower.contains(term)) return "error";
    }
    static const std::vector<std::string> kWarningTerms{
        "warning",   "warn",     "retry",
        "retrying",  "slow",     "degraded",
        "fallback",  "offline",  "rate limit",
        "rate-limit",
    };
    for (const std::string &term : kWarningTerms) {
        if (lower.contains(term)) return "warning";
    }
    return "info";
}

bool isPlaybackNoticeMessage(const std::string &message)
{
    const std::string lower = muzaiten::native::toLowerAscii(message);
    static const std::vector<std::string> kPlaybackTerms{
        "play",     "audio",    "stream",
        "decoder",  "output",   "device",
        "alsa",     "pipewire", "pulse",
        "stall",    "buffer",   "track",
        "mpv",      "ffmpeg",   "gstreamer",
        "subsonic",
    };
    for (const std::string &term : kPlaybackTerms) {
        if (lower.contains(term)) return true;
    }
    return false;
}

std::string playInstanceStateName(muzaiten::PlayInstanceState state)
{
    using S = muzaiten::PlayInstanceState;
    switch (state) {
    case S::None: return "none";
    case S::Pending: return "pending";
    case S::Audible: return "audible";
    case S::Paused: return "paused";
    case S::Ended: return "ended";
    case S::Refused: return "refused";
    }
    return "none";
}

std::string cleanDirPath(const std::string &raw)
{
    const std::string trimmed = muzaiten::native::trimUnicode(raw);
    if (trimmed.empty()) return {};
    return cleanAbsolutePath(trimmed);
}

double cosineSimilarity(const std::vector<float> &left, const std::vector<float> &right)
{
    if (left.empty() || left.size() != right.size()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    double dot = 0.0;
    double leftNorm = 0.0;
    double rightNorm = 0.0;
    for (std::size_t i = 0; i < left.size(); ++i) {
        const double a = left[i];
        const double b = right[i];
        if (!std::isfinite(a) || !std::isfinite(b)) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        dot += a * b;
        leftNorm += a * a;
        rightNorm += b * b;
    }
    if (!(leftNorm > 0.0) || !(rightNorm > 0.0)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return dot / (std::sqrt(leftNorm) * std::sqrt(rightNorm));
}

std::string checkpointDigestHex(const muzaiten::musicdata::BundleRecoveryPoint &point)
{
    return muzaiten::native::toHex(
        std::span<const std::uint8_t>(point.digest.data(), point.digest.size()));
}

std::string checkpointKindName(muzaiten::domain::CheckpointPointKind kind)
{
    using muzaiten::domain::CheckpointPointKind;
    switch (kind) {
    case CheckpointPointKind::Current: return "current";
    case CheckpointPointKind::Retained: return "retained";
    case CheckpointPointKind::Prefix: return "prefix";
    }
    return "current";
}

std::int64_t checkpointDirSizeBytes(const std::string &dirPath)
{
    std::int64_t total = 0;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(
             toFsPath(dirPath), std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (it->is_regular_file(fec) && !fec) {
            const auto sz = it->file_size(fec);
            if (!fec) total += static_cast<std::int64_t>(sz);
        }
    }
    return total;
}

Json utf8HighlightSpans(std::string_view text, const std::vector<int> &cpPositions)
{
    Json out = Json::array();
    if (text.empty() || cpPositions.empty()) return out;

    std::vector<int> byteStart;
    std::vector<int> byteEnd;
    byteStart.reserve(text.size());
    byteEnd.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t width = 1;
        if (lead < 0x80u) width = 1;
        else if ((lead & 0xE0u) == 0xC0u) width = 2;
        else if ((lead & 0xF0u) == 0xE0u) width = 3;
        else if ((lead & 0xF8u) == 0xF0u) width = 4;
        if (i + width > text.size()) width = text.size() - i;
        byteStart.push_back(static_cast<int>(i));
        byteEnd.push_back(static_cast<int>(i + width));
        i += width;
    }

    int curStart = -1;
    int curEnd = -1;
    for (const int pos : cpPositions) {
        if (pos < 0 || static_cast<std::size_t>(pos) >= byteStart.size()) continue;
        const int s = byteStart[static_cast<std::size_t>(pos)];
        const int e = byteEnd[static_cast<std::size_t>(pos)];
        if (curStart < 0) {
            curStart = s;
            curEnd = e;
        } else if (s <= curEnd) {
            curEnd = std::max(curEnd, e);
        } else {
            out.push_back(Json::array({curStart, curEnd}));
            curStart = s;
            curEnd = e;
        }
    }
    if (curStart >= 0) {
        out.push_back(Json::array({curStart, curEnd}));
    }
    return out;
}

Json computeResultSpans(const Track &track, const Search::SearchQuery &query, bool fuzzy)
{
    const std::string &title = track.title.empty() && !track.path.empty() ? track.filename : track.title;
    const std::string path = TrackJson::publicPath(track.path);
    return Json{
        {"title",
         utf8HighlightSpans(title, Search::highlightPositions(title, query, Search::HighlightField::Title, fuzzy))},
        {"artist",
         utf8HighlightSpans(track.artistName,
                            Search::highlightPositions(track.artistName, query, Search::HighlightField::Artist, fuzzy))},
        {"album",
         utf8HighlightSpans(track.albumTitle,
                            Search::highlightPositions(track.albumTitle, query, Search::HighlightField::Album, fuzzy))},
        {"path",
         utf8HighlightSpans(path, Search::highlightPositions(path, query, Search::HighlightField::Path, fuzzy))},
    };
}

// The requested slice of one search reply. The search worker fills it and then
// posts the result to the runtime loop, which reads it from there on; the two
// threads never use it at the same time.
struct SearchReplyPage {
    struct Row {
        Json track;
        Json spans;
        bool service = false; // its track JSON needs runtime state
    };

    std::vector<Track> tracks;
    std::vector<int> scores;
    std::vector<Row> rows;
    std::unordered_map<std::string, std::string> preferences;
    std::int64_t buildUs = 0;
    int total = 0;
    int start = 0;
    int end = 0;
    bool prepared = false;
};

Json albumToJson(const Album &album, const std::string &representativePath)
{
    const std::string selectionKey = album.selectionKey();
    Json obj{
        {"id", album.id},
        {"selection_key", selectionKey},
        {"title", album.title},
        {"album_artist", album.albumArtistName},
        {"date", album.date},
        {"original_date", album.originalDate},
        {"track_count", album.trackCount},
        {"representative_dir", album.representativeDir},
        {"representative_path", representativePath},
        {"artwork_token",
         RuntimeIpcV2::artworkTokenForAlbum(
             album.representativeDir, representativePath, selectionKey)},
        {"effective_rating", album.effectiveRating0To100},
        {"has_user_rating", album.hasUserRating},
        {"average_rating", album.averageRating0To100},
        {"added_mtime", album.addedMtime},
    };
    if (album.browseId.starts_with("release_")) {
        obj["release_id"] = album.browseId;
    }
    return obj;
}

bool parseSortDescending(const Json &args)
{
    if (nj::hasField(args, "sort_desc")) {
        return nj::getBool(args, "sort_desc", false);
    }
    return muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "dir"))) == "desc";
}

MusicSort::SortField parseAlbumSortField(const std::string &sortKey)
{
    if (sortKey == "title" || sortKey == "album") {
        return MusicSort::SortField::Title;
    }
    if (sortKey == "year") {
        return MusicSort::SortField::Year;
    }
    if (sortKey == "date" || sortKey == "added"
        || sortKey == "date_added" || sortKey == "dateadded") {
        return MusicSort::SortField::DateAdded;
    }
    if (sortKey == "artist" || sortKey == "album_artist"
        || sortKey == "albumartist") {
        return MusicSort::SortField::AlbumArtist;
    }
    if (sortKey == "rating") {
        return MusicSort::SortField::Rating;
    }
    if (sortKey == "track_count" || sortKey == "tracks"
        || sortKey == "trackcount") {
        return MusicSort::SortField::TrackCount;
    }
    return MusicSort::SortField::Year;
}

std::string extractFourDigitYear(const std::string &dateStr)
{
    const std::string trimmed = muzaiten::native::trimUnicode(dateStr);
    if (trimmed.size() < 4) return {};
    const std::string prefix = trimmed.substr(0, 4);
    int year = 0;
    const auto [ptr, ec] = std::from_chars(prefix.data(), prefix.data() + prefix.size(), year);
    const bool ok = (ec == std::errc{} && ptr == prefix.data() + prefix.size());
    return (ok && year > 0) ? prefix : std::string{};
}

std::vector<std::string> legacyGroupLabelsForTrack(LibraryReader::Stores &stores, const Track &t, BrowseGroupMode mode)
{
    if (mode == BrowseGroupMode::TrackArtist) {
        const std::string artistQ = muzaiten::native::trimUnicode(t.artistName);
        const std::string name = !artistQ.empty()
            ? artistQ
            : muzaiten::native::trimUnicode(t.albumArtistName);
        return {name.empty() ? "Unknown artist" : name};
    }
    if (mode == BrowseGroupMode::Year) {
        std::string year = extractFourDigitYear(t.originalDate);
        if (year.empty()) year = extractFourDigitYear(t.date);
        return {year.empty() ? "Unknown year" : year};
    }
    if (mode == BrowseGroupMode::Genre) {
        std::vector<std::string> raw = stores.library.genresForTrack(t.path);
        if (raw.empty()) {
            const auto meta = stores.library.fullMetadata(t.path);
            if (const auto it = meta.tags.find("GENRE"); it != meta.tags.end()) {
                for (const auto &v : it->second) raw.push_back(v);
            }
        }
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;
        for (const std::string &g : raw) {
            const std::string trimmed = muzaiten::native::trimUnicode(g);
            const std::string folded = muzaiten::native::caseFold(trimmed);
            if (folded.empty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.empty()) out.push_back("Unknown genre");
        return out;
    }
    if (mode == BrowseGroupMode::Composer) {
        const auto meta = stores.library.fullMetadata(t.path);
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;
        if (const auto it = meta.tags.find("COMPOSER"); it != meta.tags.end()) {
            for (const auto &cRaw : it->second) {
                const std::string trimmed = muzaiten::native::trimUnicode(cRaw);
                const std::string folded = muzaiten::native::caseFold(trimmed);
                if (folded.empty() || seen.contains(folded)) continue;
                seen.insert(folded);
                out.push_back(trimmed);
            }
        }
        if (out.empty()) out.push_back("Unknown composer");
        return out;
    }
    const std::string albumArtistQ = muzaiten::native::trimUnicode(t.albumArtistName);
    const std::string aa = !albumArtistQ.empty()
        ? albumArtistQ
        : muzaiten::native::trimUnicode(t.artistName);
    return {aa.empty() ? "Unknown artist" : aa};
}

bool legacyLabelsMatchGroup(const std::vector<std::string> &labels, const std::string &target)
{
    const std::string foldedTarget = muzaiten::native::caseFold(target);
    for (const std::string &label : labels) {
        if (muzaiten::native::caseFold(label) == foldedTarget) {
            return true;
        }
    }
    return false;
}

} // namespace

RuntimeIpcV2::RuntimeIpcV2(AppCore &core)
    : m_core(core)
    , m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_corePlaylistsWarmTimer(*m_loop)
    , m_libraryChangedTimer(*m_loop)
    , m_idleMemoryTrimTimer(*m_loop)
    , m_searchPrepareTimer(*m_loop)
    , m_artworkSyncDwellTimer(*m_loop)
    , m_artworkReadyCoalesceTimer(*m_loop)
    , m_artworkObservationFlushTimer(*m_loop)
{
    const auto alive = m_alive.token();
    m_corePlaylistsWarmTimer.setSingleShot(true);
    m_corePlaylistsWarmTimer.setInterval(25);
    m_corePlaylistsWarmTimer.onTimeout([this, alive]() {
        if (alive.alive()) warmCorePlaylistsCache();
    });
    m_libraryChangedTimer.setSingleShot(true);
    m_libraryChangedTimer.setInterval(10000);
    m_libraryChangedTimer.onTimeout([this, alive]() {
        if (alive.alive()) flushLibraryChanged();
    });
    m_searchPrepareTimer.setSingleShot(true);
    m_searchPrepareTimer.onTimeout([this, alive]() {
        if (alive.alive()) prepareSearch();
    });
    m_idleMemoryTrimTimer.setSingleShot(true);
    m_idleMemoryTrimTimer.onTimeout([this, alive]() {
        if (alive.alive()) performIdleMemoryTrim();
    });
    m_artworkSyncDwellTimer.setSingleShot(true);
    m_artworkSyncDwellTimer.onTimeout([this, alive]() {
        if (alive.alive()) pumpArtworkSyncAdmissions();
    });
    m_artworkReadyCoalesceTimer.setSingleShot(true);
    m_artworkReadyCoalesceTimer.setInterval(16);
    m_artworkReadyCoalesceTimer.onTimeout([this, alive]() {
        if (alive.alive()) flushArtworkReadyQueues();
    });
    m_artworkObservationFlushTimer.setSingleShot(true);
    m_artworkObservationFlushTimer.setInterval(kArtworkObservationFlushDelayMs);
    m_artworkObservationFlushTimer.onTimeout([this, alive]() {
        if (alive.alive()) flushSignedArtworkObservationsNow();
    });
    m_telemetry.configureFromEnvironment(AppPaths::stateDir(m_core.m_stores.profile(), false));
}

RuntimeIpcV2::~RuntimeIpcV2()
{
    m_shuttingDown = true;
    m_telemetry.shutdown();
    m_clientTelemetryStates.clear();
    m_corePlaylistsWarmTimer.stop();
    m_corePlaylistsWarmGuard.reset();
    m_corePlaylistsWarmInFlight = false;
    invalidateCorePlaylistCaches();
    m_libraryChangedTimer.stop();
    m_idleMemoryTrimTimer.stop();
    m_searchPrepareTimer.stop();
    m_libraryChangedPending = false;
    m_deferredSearchRebuildAfterScan = false;
    m_artworkSyncDwellTimer.stop();
    m_artworkReadyCoalesceTimer.stop();
    m_artworkObservationFlushTimer.stop();
    shutdownArtworkSigning();
    resetArtworkSyncCoreReader();
    m_artworkSyncClients.clear();
    m_legacyArtworkDedupCounts.clear();
    removeLocalArtworkWatch();
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    m_alive.invalidate();
    m_storageWorker.reset();
    m_catalogueWorker.reset();
    if (m_searchRunner != nullptr) {
        auto runner = std::move(m_searchRunner);
        m_searchWorker = nullptr;
        if (runner->worker != nullptr) {
            runner->worker->supersedeBuild();
            runner->worker->requestInterruption();
        }
        runner->loop.post([runner]() {
            runner->worker.reset();
            runner->loop.quit();
        });
        if (runner->thread.joinable()) {
            runner->thread.join();
        }
    }
    if (m_artworkStore) {
        if (m_localArtworkFd >= 0 && m_loop != nullptr) {
            m_loop->removeFd(m_localArtworkFd);
            m_localArtworkFd = -1;
        }
        m_artworkStore->shutdown();
        m_artworkStore.reset();
    }
    if (m_libraryReader != nullptr) {
        m_libraryReader->stop();
    }
}

Json RuntimeIpcV2::v2Capabilities()
{
    return Json::array({
        "library",
        "search",
        "artwork",
        "artwork-sync",
        "playlists",
        "files",
        "history",
        "history-local-scrobbles",
        "scrobble",
        "scrobble-threshold",
        "ratings",
        "extensions-catalogue",
        "extensions-signin",
        "extensions-vault",
        "extensions-settings",
        "radio",
        "timebase",
        "playback-spectrum",
        "audio-profile",
        "curation",
        "analysis",
        "semantic-search",
        "recovery",
        "debug-telemetry",
    });
}

std::string RuntimeIpcV2::artworkKeyForTrack(const Track &track)
{
    if (track.hasServiceSource() || !track.extensionArtworkRef.empty() || !track.extensionArtworkSha256.empty()) {
        std::string extId;
        if (const auto media = MediaRef::fromUri(track.path)) {
            extId = media->extensionId;
        } else if (track.extensionListing) {
            extId = track.extensionListing->ownerExtension;
        }
        if (!track.extensionArtworkSha256.empty() || !track.extensionArtworkRef.empty()) {
            return "ext:" + hashHexShort(
                extId + '|' + track.extensionConnectionId + '|'
                + track.extensionArtworkRef + '|'
                + track.extensionArtworkSha256);
        }
        return {};
    }
    const std::string path = TrackJson::publicPath(track.path);
    if (path.empty()) return {};
    const std::string parentDir = TrackJson::publicPath(track.parentDir);
    const std::string dir = !parentDir.empty() ? parentDir : absoluteParentDir(path);
    if (!dir.empty()) {
        return "local:" + hashHexShort(dir);
    }
    if (!path.empty()) {
        return "local:" + hashHexShort(path);
    }
    return {};
}

std::string RuntimeIpcV2::artworkTokenForAlbum(const std::string &representativeDir, const std::string &representativePath,
                                           const std::string &selectionKey)
{
    if (!representativeDir.empty()) return "local:" + hashHexShort(representativeDir);
    if (!representativePath.empty()) return "local:" + hashHexShort(representativePath);
    if (!selectionKey.empty()) return "album:" + hashHexShort(selectionKey);
    return {};
}

static void addLocalTrackSource(Json &json, const Track &track)
{
    if (!track.localFile || track.localFile->adHoc || track.localFile->id.empty()
        || track.missing || track.hasServiceSource() || !track.extensionListingId.empty()
        || isExtensionMedia(track.path)) return;
    json["source_file"] = track.localFile->id;
    json["source_version"] = std::to_string(track.localFile->placementVersion);
    if (!track.localCatalogue || track.localCatalogue->albumKey.empty()) return;
    const auto &catalogue = *track.localCatalogue;
    // A file-only queue identity uses the file ID as a grouping key. Its Library
    // release must be resolved by file and placement version before navigation.
    if (catalogue.albumKey == track.localFile->id) return;
    json["source_album"] = catalogue.albumKey;
    const Json identity = Json::array({catalogue.albumKey, catalogue.slot,
                                       catalogue.recording, track.localFile->id});
    json["source_track"] = sha256HexStr(muzaiten::native::dumpJsonSafe(identity));
}

Json RuntimeIpcV2::trackToJson(const Track &track, int index, const TrackJsonContext *ctx)
{
    const std::string path = TrackJson::publicPath(track.path);
    const std::string rawPathQ = track.path;
    const bool isService = track.hasServiceSource() || isExtensionMedia(track.path);
    std::string extId;
    if (const auto media = MediaRef::fromUri(track.path)) {
        extId = media->extensionId;
    } else if (track.extensionListing && !track.extensionListing->ownerExtension.empty()) {
        extId = track.extensionListing->ownerExtension;
    }

    std::string parentDir;
    if (!path.empty() && !isService) {
        parentDir = TrackJson::publicPath(track.parentDir);
        if (parentDir.empty()) parentDir = absoluteParentDir(path);
    }

    Json preference = nullptr;
    bool corePreferenceKnown = false;
    if (track.hasCorePreference) {
        corePreferenceKnown = true;
        if (track.corePreference == "like"
            || track.corePreference == "dislike") {
            preference = track.corePreference;
        }
    } else if (ctx && ctx->preferences) {
        const auto it = ctx->preferences->find(rawPathQ);
        if (it != ctx->preferences->cend()) {
            if (it->second == "like" || it->second == "dislike") {
                preference = it->second;
                corePreferenceKnown = true;
            } else if (it->second == "clear") {
                corePreferenceKnown = true;
            }
        }
    }
    if (!corePreferenceKnown
        && (track.extensionLikeStatus == "like"
            || track.extensionLikeStatus == "dislike")) {
        preference = track.extensionLikeStatus;
    }

    const int userRating = (track.hasUserRating && track.effectiveRating0To100 >= 0)
        ? track.effectiveRating0To100
        : Rating::unset;

    std::string effectiveArtworkRef = track.extensionArtworkRef;
    std::string effectiveArtworkSha256 = track.extensionArtworkSha256;
    std::string effectiveListingId = track.extensionListingId;
    if (isService && effectiveArtworkRef.empty() && ctx && ctx->core) {
        if (const auto hint = ctx->core->lookupCachedExtensionArtwork(
                rawPathQ, track.extensionConnectionId)) {
            effectiveArtworkRef = hint->artworkRef;
            if (effectiveArtworkSha256.empty() && !hint->artworkSha256.empty()) {
                effectiveArtworkSha256 = hint->artworkSha256;
            }
            if (effectiveListingId.empty() && !hint->listingId.empty()) {
                effectiveListingId = hint->listingId;
            }
        }
    }

    std::string artworkKey;
    const std::string effectiveArtRefStd = effectiveArtworkRef;
    const std::string effectiveArtShaStd = effectiveArtworkSha256;
    if (effectiveArtRefStd != track.extensionArtworkRef
        || effectiveArtShaStd != track.extensionArtworkSha256) {
        Track effectiveTrack = track;
        effectiveTrack.extensionArtworkRef = effectiveArtRefStd;
        effectiveTrack.extensionArtworkSha256 = effectiveArtShaStd;
        artworkKey = artworkKeyForTrack(effectiveTrack);
    } else {
        artworkKey = artworkKeyForTrack(track);
    }
    Json json{
        // Backwards-compatible v1 keys.
        {"path", path},
        {"title", track.title.empty() && !path.empty() ? track.filename : track.title},
        {"artist", track.artistName},
        {"album", track.albumTitle},
        {"duration", std::round(static_cast<double>(track.durationMs) / 10.0) / 100.0},
        // Core v2 keys always present.
        {"duration_ms", track.durationMs},
    };
    addLocalTrackSource(json, track);
    if (!track.albumArtistName.empty()) json["album_artist"] = track.albumArtistName;
    if (track.trackNumber > 0) json["track_number"] = track.trackNumber;
    if (track.discNumber > 0) json["disc_number"] = track.discNumber;
    if (!track.date.empty()) json["date"] = track.date;
    if (!track.codec.empty()) json["codec"] = track.codec;
    if (track.sampleRateHz > 0) json["sample_rate_hz"] = track.sampleRateHz;
    if (track.bitrateKbps > 0) json["bitrate_kbps"] = track.bitrateKbps;
    if (track.bitDepth > 0) json["bit_depth"] = track.bitDepth;
    if (track.hasUserRating) json["has_user_rating"] = true;
    if (userRating >= 0) json["user_rating"] = userRating;
    if (track.effectiveRating0To100 >= 0) json["effective_rating"] = track.effectiveRating0To100;
    if (!preference.is_null()) json["preference"] = std::move(preference);
    const bool isRadioPick = ctx && ctx->radioPickPaths && ctx->radioPickPaths->contains(rawPathQ);
    if (isRadioPick) {
        json["is_radio_pick"] = true;
    }
    const bool isGenerated = isRadioPick
        || (ctx && ctx->generatedOccurrenceIds && !track.queueOccurrenceId.empty()
            && ctx->generatedOccurrenceIds->contains(track.queueOccurrenceId));
    if (isGenerated) {
        json["is_generated"] = true;
    }
    if (ctx && ctx->neverRadioPaths && ctx->neverRadioPaths->contains(rawPathQ)) {
        json["never_radio"] = true;
    }
    if (ctx && ctx->noLearnPaths && ctx->noLearnPaths->contains(rawPathQ)) {
        json["no_learn"] = true;
    }
    if (!parentDir.empty()) json["parent_dir"] = parentDir;
    if (!extId.empty()) json["extension_id"] = extId;
    if (!track.extensionConnectionId.empty()) {
        json["extension_connection_id"] = track.extensionConnectionId;
    }
    if (!effectiveArtworkRef.empty()) {
        json["extension_artwork_ref"] = effectiveArtworkRef;
    }
    if (!effectiveArtworkSha256.empty()) {
        json["extension_artwork_sha256"] = effectiveArtworkSha256;
    }
    if (!effectiveListingId.empty()) {
        json["listing_id"] = effectiveListingId;
    }
    if (!track.extensionAlbumKey.empty()) {
        json["extension_album_key"] = track.extensionAlbumKey;
    }
    if (!artworkKey.empty()) json["artwork_key"] = artworkKey;
    if (track.localCatalogue) {
        const std::string &recId = !track.localCatalogue->canonicalRecording.empty()
            ? track.localCatalogue->canonicalRecording
            : (!track.localCatalogue->recording.empty()
                   ? track.localCatalogue->recording
                   : track.localCatalogue->observedRecording);
        if (!recId.empty()) json["recording_id"] = recId;
        if (!track.localCatalogue->release.empty()) {
            json["release_id"] = track.localCatalogue->release;
        }
    }
    const Json portable = TrackJson::portable(track);
    if (portable.is_object() && !portable.empty()) json["portable"] = portable;
    if (!track.queueOccurrenceId.empty()) {
        json["occurrence_id"] = track.queueOccurrenceId;
    }
    if (index >= 0) {
        json["index"] = index;
    }
    if (track.effectiveRating0To100 >= 0) {
        json["rating"] = track.effectiveRating0To100;
    }
    return json;
}


void RuntimeIpcV2::addTrackNavigation(Json &json, const Track &track) const
{
    const bool service = track.hasServiceSource() || !track.extensionListingId.empty() || isExtensionMedia(track.path);
    if (!service) {
        if (!nj::hasField(json, "source_file")) addLocalTrackSource(json, track);
        if ((track.localFile && !track.localFile->adHoc && track.localCatalogue)
            || (!m_core.m_catalogueOwner && m_core.m_database && !track.path.empty()
                && !m_core.m_database->trackForPath(track.path).path.empty()))
            json["local_library"] = true;
        return;
    }
    if (!m_core.m_extensions || track.queueOccurrenceId.empty()) return;

    if (track.extensionEntities) {
        const auto session = m_core.m_extensions->readyTrackSession(track, ExtensionCatalogue::capability);
        if (session && track.extensionEntities->extension == session->extension) {
            using enum ExtensionCatalogue::SubjectKind;
            const auto targetFor = [&](const EntityReference &ref, ExtensionCatalogue::SubjectKind kind) -> Json {
                const std::string dest = m_core.m_extensions->declaredEntityDestination(*session, {ref, kind});
                if (dest.empty()) return Json::object();
                Json target = trackSessionJson(*session);
                target["type"] = "catalogue-detail";
                target["destination"] = dest;
                target["service"] = ref.service;
                target["item"] = ref.item;
                target["key"] = ref.key;
                target["kind"] = subjectKindName(kind);
                return target;
            };
            Json links = Json::object();
            Json artistLinks = Json::array();
            const std::size_t artistCount = track.extensionEntities->artists.size();
            const std::string trackArtistQ = track.artistName;
            std::vector<std::string> fallbackNames;
            if (track.extensionEntities->artistNames.empty() && artistCount > 1 && !track.artistName.empty()) {
                static const std::vector<std::string> kSeps = {
                    " & ",
                    ", ",
                    " feat. ",
                    " ft. ",
                };
                for (const auto &sep : kSeps) {
                    const auto parts = muzaiten::native::split(trackArtistQ, sep, false);
                    if (parts.size() == artistCount) {
                        for (const auto part : parts) fallbackNames.push_back(muzaiten::native::trimUnicode(part));
                        break;
                    }
                }
            }
            for (std::size_t i = 0; i < artistCount; ++i) {
                Json target = targetFor(track.extensionEntities->artists[i], Artist);
                if (target.empty()) continue;
                if (!nj::hasField(links, "artist"))
                    links["artist"] = target;
                std::string name;
                if (i < track.extensionEntities->artistNames.size())
                    name = muzaiten::native::trimUnicode(track.extensionEntities->artistNames[i]);
                else if (i < fallbackNames.size())
                    name = fallbackNames[i];
                else if (artistCount == 1)
                    name = muzaiten::native::trimUnicode(trackArtistQ);
                if (!name.empty())
                    target["name"] = name;
                artistLinks.push_back(std::move(target));
            }
            if (!artistLinks.empty()) links["artists"] = std::move(artistLinks);
            if (track.extensionEntities->release) {
                const Json target = targetFor(*track.extensionEntities->release, Release);
                if (!target.empty()) links["album"] = target;
            }
            if (!links.empty()) json["entity_links"] = std::move(links);
        }
    }
    if (const auto radio = m_core.m_extensions->readyTrackSession(track, "radio"))
        json["extension_radio"] = trackSessionJson(*radio);
}

Json RuntimeIpcV2::serializeTrack(const Track &track, int index) const
{
    return serializeTrack(track, index, m_core.corePreferencesForTracks({track}));
}

Json RuntimeIpcV2::serializeTrack(const Track &track, int index,
                                  const std::unordered_map<std::string, std::string> &preferences) const
{
    TrackJsonContext ctx;
    ctx.radioPickPaths = &m_core.m_radioPickPaths;
    ctx.preferences = preferences.empty() ? nullptr : &preferences;
    ctx.generatedOccurrenceIds = m_core.m_queueSession ? &m_core.m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = &m_core;
    return trackToJson(track, index, &ctx);
}

void RuntimeIpcV2::addQueueTrackIndicators(Json &json, const Track &track, int row,
                                            int current, int playNextEnd) const
{
    const bool service = track.hasServiceSource() || isExtensionMedia(track.path);
    json["missing"] = track.missing && !service;
    json["play_next_ordinal"] = (current >= -1 && row > current && row < playNextEnd ? row - current : 0);

    Json issue = nullptr;
    if (service) {
        const auto routing = m_core.serviceRouting();
        const auto route = routing->routeTrack(track);
        const std::string wait = routing->playbackWaitReason(track, route);
        std::string kind;
        switch (route.status) {
        case ServiceRouteResult::Status::Routed:
            if (!wait.empty()) kind = "waiting";
            break;
        case ServiceRouteResult::Status::Ambiguous: kind = "ambiguous"; break;
        case ServiceRouteResult::Status::ExtensionDisabled: kind = "extension-disabled"; break;
        case ServiceRouteResult::Status::ConnectionsLoading: kind = "connections-loading"; break;
        case ServiceRouteResult::Status::AccountNotSignedIn: kind = "sign-in-required"; break;
        case ServiceRouteResult::Status::ChooseAccount: kind = "choose-account"; break;
        case ServiceRouteResult::Status::NoProvider: kind = "no-provider"; break;
        }
        if (!kind.empty()) {
            const std::string message = !wait.empty() ? wait
                : !route.message.empty() ? route.message : "Playback route unavailable";
            issue = Json{{"kind", kind},
                         {"message", muzaiten::SecretRedactor::global().redactString(message)}};
        }
    }
    json["route_issue"] = std::move(issue);
}

bool RuntimeIpcV2::pathOverlapsProfile(const std::string &candidatePath, const AppPaths::Profile &profile)
{
    try {
        const auto resolved = StorePaths::resolvedPath(candidatePath);
        for (const auto &path : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
            if (path.empty()) continue;
            const auto storage = StorePaths::resolvedPath(path);
            if (StorePaths::within(resolved, storage) || StorePaths::within(storage, resolved)) {
                return true;
            }
        }
    } catch (const StorePaths::Refusal &) {
        return true;
    }
    return false;
}

void RuntimeIpcV2::wireSignals()
{
    if (m_signalsWired) return;
    m_signalsWired = true;

    const auto alive = m_alive.token();
    if (m_core.m_ipc != nullptr) {
        m_ipcDisconnectedConn = m_core.m_ipc->clientDisconnected.connectScoped(
            alive, [this](std::uint64_t clientId) { onClientDisconnected(clientId); });
        m_ipcOutboundDrainedConn = m_core.m_ipc->clientOutboundDrained.connectScoped(
            alive, [this](std::uint64_t clientId) { onClientOutboundDrained(clientId); });
    }
    if (m_core.m_scanService != nullptr) {
        m_nativeConns.push_back(m_core.m_scanService->busyChanged.connectScoped(alive, [this](bool busy) {
            if (m_libraryReader != nullptr) {
                m_libraryReader->setScanRunning(busy);
            }
            if (!busy) {
                m_lastScanProgress.reset();
                if (m_libraryChangedPending) {
                    flushLibraryChanged();
                } else if (m_deferredSearchRebuildAfterScan) {
                    m_deferredSearchRebuildAfterScan = false;
                    refreshSearchIndex();
                }
                maybeFlushSignedArtworkObservations();
                scheduleIdleMemoryTrim();
            }
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent("library",
                               {"scan_busy", "active_jobs"}, Json{
                {"running", busy},
                {"scan_pending_fill_count", nj::getValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", nj::getValue(jobs, "scan_fill_paused")},
                {"scan_settling", nj::getValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->fillStateChanged.connectScoped(alive, [this] {
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent("library",
                               {"scan_busy", "active_jobs"}, Json{
                {"running", m_core.m_scanService->running()},
                {"scan_pending_fill_count", nj::getValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", nj::getValue(jobs, "scan_fill_paused")},
                {"scan_settling", nj::getValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->progress.connectScoped(alive, [this](ScanProgress value) {
            m_lastScanProgress = value;
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent("library",
                               {"scan_progress", "active_jobs"}, Json{
                {"scan_progress", Json{
                    {"enumerated", value.enumerated},
                    {"total", value.total},
                    {"processed", value.processed},
                    {"remaining", value.remaining},
                    {"phase", value.phase},
                    {"background", value.background},
                }},
                {"scan_pending_fill_count", nj::getValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", nj::getValue(jobs, "scan_fill_paused")},
                {"scan_settling", nj::getValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->finished.connectScoped(alive, [this](ScanOutcome value) {
            m_lastScanOutcome = value;
            m_lastScanProgress.reset();
            const bool stillRunning = m_core.m_scanService != nullptr && m_core.m_scanService->running();
            if (!stillRunning) {
                if (m_libraryReader != nullptr) {
                    m_libraryReader->setScanRunning(false);
                }
                if (m_libraryChangedPending) {
                    flushLibraryChanged();
                } else if (m_deferredSearchRebuildAfterScan) {
                    m_deferredSearchRebuildAfterScan = false;
                    refreshSearchIndex();
                }
                scheduleIdleMemoryTrim();
            }
            maybeFlushSignedArtworkObservations();
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent("library",
                               {"scan_finished", "active_jobs"}, Json{
                {"scan_outcome", Json{
                    {"enumerated", value.enumerated},
                    {"indexed", value.indexed},
                    {"skipped", value.skipped},
                    {"canceled", value.canceled},
                    {"background", value.background},
                    {"error", value.error},
                }},
                {"scan_pending_fill_count", nj::getValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", nj::getValue(jobs, "scan_fill_paused")},
                {"scan_settling", nj::getValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->libraryChanged.connectScoped(alive, [this] { notifyLibraryChanged(); }));
        m_nativeConns.push_back(m_core.m_scanService->playlistsChanged.connectScoped(alive, [this] { notifyPlaylistsChanged(); }));
    }
    if (m_core.m_analysisService != nullptr) {
        m_nativeConns.push_back(m_core.m_analysisService->statusChanged.connectScoped(alive, [this](const AnalysisStatus &) {
            publishDomainEvent("library",
                               {"analysis", "active_jobs"}, Json{
                {"active_jobs", m_core.ipcActiveJobsJson()},
            });
        }));
    }
    if (m_core.m_importService) {
        m_nativeConns.push_back(m_core.m_importService->mpdFinished.connectScoped(
            alive,
            [this](int imported, const std::string &error, bool canceled) {
                m_mpdNotice = canceled ? "MPD import canceled" : error.empty()
                    ? std::format("Imported {} tracks from MPD", imported) : error;
                publishDomainEvent("library", {"mpd_import"},
                    Json{{"message", m_mpdNotice}, {"imported", imported}});
            }));
    }
    if (m_core.m_analysisService) {
        m_nativeConns.push_back(m_core.m_analysisService->semanticModelFinished.connectScoped(alive, [this](const std::string &error) {
            m_semanticModelNotice = error.empty() ? "Semantic model download complete" : error;
            publishDomainEvent("library", {"semantic_model"},
                Json{{"message", m_semanticModelNotice}});
        }));
    }
    if (m_core.m_ratingSyncService != nullptr) {
        m_nativeConns.push_back(m_core.m_ratingSyncService->ratingChanged.connectScoped(
            alive,
            [this](const std::string &path, int effectiveRating, bool) {
                notifyRatingChanged(path, effectiveRating);
            }));
        m_nativeConns.push_back(m_core.m_ratingSyncService->albumRatingChanged.connectScoped(alive, [this] {
            ++m_libraryRevision;
            invalidateCorePlaylistTracksCache();
            publishDomainEvent("library", {"album_rating"});
        }));
    }
    if (m_core.m_queueSession != nullptr) {
        m_nativeConns.push_back(m_core.m_queueSession->snapshotsChanged.connectScoped(alive, [this] {
            ++m_playlistsRevision;
            publishDomainEvent("playlists", {"queue_snapshots"});
        }));
        m_nativeConns.push_back(m_core.m_queueSession->playlistItemsChanged.connectScoped(alive, [this] { notifyPlaylistsChanged(); }));
        m_nativeConns.push_back(m_core.m_queueSession->sourceChanged.connectScoped(alive, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta("queue", {"queue_source"});
            }
        }));
    }
    if (m_core.m_extensions != nullptr) {
        m_nativeConns.push_back(m_core.m_extensions->catalogueUpdated.connectScoped(
            alive, [this](const ExtensionCatalogue::Update &update) { onCatalogueUpdated(update); }));
        m_nativeConns.push_back(m_core.m_extensions->catalogueArtworkUpdated.connectScoped(
            alive, [this](const ExtensionArtwork::RouteImage &update) { onCatalogueArtworkUpdated(update); }));
        m_nativeConns.push_back(m_core.m_extensions->extensionsChanged.connectScoped(alive, [this] {
            ++m_serviceRoutingEpoch;
            invalidateCorePlaylistTracksCache();
            publishDomainEvent("extensions", {"extensions"});
        }));
        m_nativeConns.push_back(m_core.m_extensions->extensionSettingsChanged.connectScoped(
            alive, [this](const std::string &extensionId) {
                publishDomainEvent("extensions", {"settings"},
                                   Json{{"extension_id", extensionId}});
            }));
        m_nativeConns.push_back(m_core.m_extensions->signInChanged.connectScoped(
            alive, [this](const std::string &extensionId) {
                ++m_serviceRoutingEpoch;
                invalidateCorePlaylistTracksCache();
                publishDomainEvent("extensions", {"signin"},
                                   Json{{"extension_id", extensionId}});
            }));
        m_nativeConns.push_back(m_core.m_extensions->secretVaultChanged.connectScoped(alive, [this] {
            publishDomainEvent("extensions", {"vault"});
        }));
        m_nativeConns.push_back(m_core.m_extensions->serviceRoutingChanged.connectScoped(
            alive, [this](std::shared_ptr<const ServiceRoutingTable> routing) {
                ++m_serviceRoutingEpoch;
                invalidateCorePlaylistTracksCache();
                if (m_libraryReader != nullptr) {
                    m_libraryReader->setServiceRouting(std::move(routing));
                }
                publishDomainEvent("extensions", {"service_routing"});
            }));
    }
    if (m_core.m_player != nullptr) {
        m_nativeConns.push_back(m_core.m_player->radioActiveChanged.connectScoped(alive, [this](bool active) {
            publishDomainEvent("radio", {"radio_active"},
                               Json{{"active", active}});
        }));
        m_nativeConns.push_back(m_core.m_player->stopAfterChanged.connectScoped(alive, [this] {
            if (m_core.m_player != nullptr
                && m_core.m_player->stopAfterStatus().mode == PlayerCore::StopAfterMode::None) {
                m_stopAfterModeLabel = "off";
            }
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta("playback", {"stop_after"});
            }
        }));
        m_nativeConns.push_back(m_core.m_player->libraryShufflePercentChanged.connectScoped(alive, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta("playback", {"library_shuffle_percent"});
            }
        }));
        m_nativeConns.push_back(m_core.m_player->radioShufflePercentChanged.connectScoped(alive, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta("playback", {"radio_shuffle_percent"});
            }
        }));
        m_nativeConns.push_back(m_core.m_player->timebaseChanged.connectScoped(alive,
                [this](const muzaiten::TimebaseSnapshot &tb) {
                    if (m_lastPublishedTimebase && *m_lastPublishedTimebase == tb) return;
                    m_lastPublishedTimebase = tb;
                    if (!m_core.m_inIpcCommand) {
                        ++m_core.m_ipcEffectWatermark;
                        m_core.publishIpcCoveringDelta("playback", {"timebase"});
                    }
                }));

        auto publishPlaybackError = [this](const std::string &playInstanceId, const std::string &stateName,
                                           const std::string &code, const std::string &rawMessage) {
            std::string redacted = 
                muzaiten::native::trimUnicode(muzaiten::SecretRedactor::global().redactString(rawMessage));
            if (redacted.empty()) {
                redacted = !code.empty() ? code : "Playback failed";
            }
            if (!playInstanceId.empty() && playInstanceId == m_lastPublishedFailedInstanceId
                && redacted == m_lastPublishedFailedMessage) {
                return;
            }
            m_lastPublishedFailedInstanceId = playInstanceId;
            m_lastPublishedFailedMessage = redacted;
            const std::uint64_t noticeId = ++m_nextNoticeId;
            Json payload{
                {"event", "playback_error"},
                {"notice_id", static_cast<std::int64_t>(noticeId)},
                {"play_instance_id", playInstanceId},
                {"state", stateName},
                {"severity", "error"},
                {"message", redacted},
                {"timeout_ms", 7500},
            };
            if (!code.empty()) payload["code"] = code;
            publishDomainEvent("playback",
                               {"play_instance", "playback_error"}, payload);
            publishDomainEvent("notices",
                               {"notice", "playback_error"}, payload);
        };

        m_nativeConns.push_back(m_core.m_player->playInstanceFailed.connectScoped(alive,
                [publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                       const std::string &errorCode, const std::string &errorMessage) {
                    publishPlaybackError(playInstanceId, "refused",
                                         errorCode, errorMessage);
                }));
        m_nativeConns.push_back(m_core.m_player->playInstanceChanged.connectScoped(alive,
                [this, publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                             muzaiten::PlayInstanceState state,
                                             const std::string &occurrenceId) {
                    (void)(occurrenceId);
                    const std::string qId = playInstanceId;
                    if (state == muzaiten::PlayInstanceState::Pending
                        || state == muzaiten::PlayInstanceState::Audible) {
                        if (qId != m_lastPublishedFailedInstanceId) {
                            m_lastPublishedFailedInstanceId.clear();
                            m_lastPublishedFailedMessage.clear();
                        }
                        return;
                    }
                    if (state == muzaiten::PlayInstanceState::Refused && m_core.m_player != nullptr) {
                        const std::string errMsg = m_core.m_player->playbackErrorMessage();
                        const std::string errCode = m_core.m_player->playbackErrorCode();
                        if (!errMsg.empty() || !errCode.empty()) {
                            publishPlaybackError(qId, playInstanceStateName(state), errCode, errMsg);
                        }
                    }
                }));
        m_nativeConns.push_back(m_core.m_player->playbackStallChanged.connectScoped(alive,
                [this, publishPlaybackError] {
                    const std::string reason = 
                        muzaiten::SecretRedactor::global().redactString(
                            muzaiten::native::trimUnicode(m_core.m_player->playbackStallReason()));
                    const std::string occurrence = reason.empty()
                        ? std::string{}
                        : m_core.m_player->currentOccurrenceId();
                    if (reason == m_lastPublishedStallReason && occurrence == m_lastPublishedStalledOccurrence) return;
                    m_lastPublishedStallReason = reason;
                    m_lastPublishedStalledOccurrence = occurrence;
                    publishDomainEvent("playback", {"stall"}, Json{
                        {"event", "playback_stall_changed"},
                        {"stalled_occurrence_id", occurrence},
                        {"stall_message", reason},
                    });
                    if (!reason.empty()) {
                        publishPlaybackError(m_core.m_player->playInstanceId(),
                                             "stalled",
                                             "playback_stalled", reason);
                    }
                }));
        const auto publishSkippedTrack = [this](const Track &track, const std::string &reason, const std::string &code) {
            const std::string redacted = 
                muzaiten::native::trimUnicode(muzaiten::SecretRedactor::global().redactString(reason));
            publishDomainEvent("notices", {"notice"}, Json{
                {"event", "track_skipped"},
                {"notice_id", static_cast<std::int64_t>(++m_nextNoticeId)},
                {"occurrence_id", track.queueOccurrenceId},
                {"severity", "warning"},
                {"code", code},
                {"message", redacted.empty() ? "Track skipped"
                    : std::format("Track skipped: {}", redacted)},
                {"timeout_ms", 7500},
            });
        };
        m_nativeConns.push_back(m_core.m_player->trackStartSkipped.connectScoped(
            alive, [publishSkippedTrack](const Track &track, const std::string &reason, std::string code) {
                publishSkippedTrack(track, reason, code);
            }));
        m_nativeConns.push_back(m_core.m_player->trackUnresolvable.connectScoped(alive, [publishSkippedTrack](const Track &track) {
            // A file recorded by an older library plays while it equals that record.
            if (track.localFile && track.localFile->observed.signature.size > 0
                && scanWitnessCarried(track.localFile->observed)) {
                publishSkippedTrack(track, scanPathWitness(track.path)
                    ? "The file changed after the older library recorded it. Scan the library to play it."
                    : "The file is missing. Reconnect its drive, or scan the library if the file moved.", "unresolvable");
                return;
            }
            publishSkippedTrack(track, "Track path could not be resolved", "unresolvable");
        }));
        m_nativeConns.push_back(m_core.m_player->queueTracksChanged.connectScoped(alive, [this](const std::vector<int> &) {
            if (!m_core.m_inIpcCommand)
                publishDomainEvent("queue", {"queue_tracks"});
        }));
        m_nativeConns.push_back(m_core.m_player->playNextRangeChanged.connectScoped(alive, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta("queue", {"play_next_insert_index"});
            }
        }));
    }
    if (m_core.m_playback != nullptr) {
        m_nativeConns.push_back(m_core.m_playback->outputStatusChanged.connectScoped(alive, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta("playback", {"output"});
            }
        }));
    }
    m_nativeConns.push_back(m_core.notice.connectScoped(alive, [this](const std::string &message, int timeoutMs) {
        (void)publishNotice(message, timeoutMs);
    }));
    m_nativeConns.push_back(m_core.radioLoadingChanged.connectScoped(alive, [this](bool loading) {
        publishDomainEvent("radio", {"radio_loading"},
                           Json{{"loading", loading}});
    }));
    m_nativeConns.push_back(m_core.dynamicQueueStateChanged.connectScoped(alive, [this]() {
        publishDomainEvent("queue", {"dynamic_queue"}, Json{
            {"dynamic_queue_has_more", m_core.dynamicQueueHasMore()},
            {"dynamic_queue_loading", m_core.dynamicQueueLoading()},
            {"dynamic_queue_generated", m_core.dynamicQueueIsGenerated()},
            {"queue_continuation_kind", m_core.queueContinuationKind()},
            {"queue_can_generate", m_core.queueCanGenerate()},
            {"queue_autoplay_source", m_core.queueAutoplaySource()},
            {"queue_autoplay_source_id", m_core.queueAutoplaySourceId()},
            {"queue_autoplay_preference", m_core.queueAutoplayPreference()},
            {"queue_autoplay_label", m_core.queueAutoplayLabel()},
            {"queue_autoplay_reason", m_core.queueAutoplayReason()},
            {"queue_autoplay_sources", m_core.queueAutoplaySourcesJson()},
            {"queue_autoplay_run", m_core.queueAutoplayRun()},
            {"queue_generated_start_index", m_core.queueGeneratedStartIndex()},
            {"queue_radio_start", m_core.queueRadioStartJson()},
            {"status", m_core.ipcStatus()},
        });
    }));
    m_nativeConns.push_back(m_core.featureIndexMaintenanceStarted.connectScoped(alive, [this] {
        publishDomainEvent("library",
                           {"analysis", "active_jobs"}, Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.featureIndexMaintenanceFinished.connectScoped(alive, [this] {
        publishDomainEvent("library",
                           {"analysis", "active_jobs"}, Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.queueAutoplayChanged.connectScoped(alive, [this](bool) {
        if (!m_core.m_inIpcCommand) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta("queue", {"autoplay"});
        }
    }));
    m_nativeConns.push_back(m_core.backfillStatusChanged.connectScoped(alive, [this] {
        publishDomainEvent("scrobble",
                           {"backfill", "active_jobs"}, Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.scrobbleCredentialsChanged.connectScoped(alive, [this](const std::string &id) {
        if (!id.empty()) {
            m_scrobbleLastErrors.erase(id);
            m_scrobbleLastTestStatus.erase(id);
            m_scrobbleHealth.erase(id);
        }
        publishDomainEvent("scrobble", {"credentials"},
                           Json{{"destination_id", id}});
    }));
    m_nativeConns.push_back(m_core.scrobbleDestinationDisabled.connectScoped(alive, [this](const std::string &id, const std::string &message) {
        if (!id.empty() && !message.empty()) {
            m_scrobbleLastErrors.insert_or_assign(id, message);
        }
        publishDomainEvent("scrobble", {"destination_disabled"},
                           Json{{"destination_id", id}});
    }));
    if (m_core.m_listenBrainzHub != nullptr) {
        m_nativeConns.push_back(m_core.m_listenBrainzHub->backlogProcessed.connectScoped(
            alive, [this](const std::string &id, int, int, int) {
                publishDomainEvent("scrobble", {"backlog"},
                                   Json{{"destination_id", id}});
            }));
        m_nativeConns.push_back(m_core.m_listenBrainzHub->submissionFailed.connectScoped(
            alive, [this](const std::string &id, const std::string &message) {
                if (!id.empty()) m_scrobbleLastErrors.insert_or_assign(id, message);
            }));
        m_nativeConns.push_back(m_core.m_listenBrainzHub->disabledAfterFailures.connectScoped(
            alive, [this](const std::string &id, const std::string &message) {
                if (!id.empty()) m_scrobbleLastErrors.insert_or_assign(id, message);
            }));
    }
    if (m_core.m_lastFmScrobbler != nullptr) {
        auto *mainLoop = &muzaiten::native::EventLoop::requireCurrent();
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->backlogProcessed.connectScoped(
            [this, mainLoop, alive](int, int, int) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this] {
                    publishDomainEvent("scrobble", {"backlog"},
                                       Json{{"destination_id", ScrobbleDestinationConfig::lastFmId()}});
                });
            }));
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->submissionFailed.connectScoped(
            [this, mainLoop, alive](const std::string &message) {
                const std::string qMsg = message;
                muzaiten::native::postGuarded(*mainLoop, alive, [this, qMsg] {
                    m_scrobbleLastErrors.insert_or_assign(ScrobbleDestinationConfig::lastFmId(), qMsg);
                });
            }));
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->disabledAfterFailures.connectScoped(
            [this, mainLoop, alive](const std::string &message) {
                const std::string qMsg = message;
                muzaiten::native::postGuarded(*mainLoop, alive, [this, qMsg] {
                    m_scrobbleLastErrors.insert_or_assign(ScrobbleDestinationConfig::lastFmId(), qMsg);
                });
            }));
    }
    if (m_core.m_recoveryFolder != nullptr) {
        m_nativeConns.push_back(m_core.m_recoveryFolder->changed.connectScoped(alive, [this] {
            publishDomainEvent("library", {"recovery_folder"}, Json{{"recovery_status", m_core.m_recoveryFolder->status()}});
            giveRecoveryWarning();
        }));
        if (m_core.m_ipc != nullptr) {
            // After the reply to the request of that client.
            m_nativeConns.push_back(m_core.m_ipc->clientReceives.connectScoped(alive, [this, alive, mainLoop = m_loop] {
                muzaiten::native::postGuarded(*mainLoop, alive, [this] { giveRecoveryWarning(); });
            }));
        }
    }

    onCoreCatalogueBound();
}

void RuntimeIpcV2::onCoreCatalogueBound()
{
    ++m_artworkGeneration;
    invalidateArtworkSync();
    resetArtworkEvidence();
    resetArtworkSyncCoreReader();
    invalidateCorePlaylistCaches();
    m_playlistHistory.clear();
    m_playlistImportPreviews.clear();
    // DomainCoordinator holds a single observer slot per change category;
    // RuntimeHost owns those slots and forwards Core notifications to AppCore.
}

void RuntimeIpcV2::notifyCoreRatingsChanged()
{
    ++m_libraryRevision;
    invalidateCorePlaylistTracksCache();
    refreshSearchIndex();
    publishDomainEvent("library", {"ratings"});
}

void RuntimeIpcV2::beginShutdown(std::function<void()> done)
{
    if (m_shuttingDown) {
        if (done) done();
        return;
    }
    m_shuttingDown = true;
    m_telemetry.shutdown();
    m_clientTelemetryStates.clear();
    m_corePlaylistsWarmTimer.stop();
    m_corePlaylistsWarmGuard.reset();
    m_corePlaylistsWarmInFlight = false;
    invalidateCorePlaylistCaches();
    m_libraryChangedTimer.stop();
    m_idleMemoryTrimTimer.stop();
    m_searchPrepareTimer.stop();
    m_libraryChangedPending = false;
    m_deferredSearchRebuildAfterScan = false;
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    m_pendingSearchQueries.clear();
    m_activeCatalogueArtwork.clear();
    m_queuedCatalogueArtwork.clear();
    if (m_storageWorker) m_storageWorker->stop();
    if (m_catalogueWorker) m_catalogueWorker->stop();
    m_filesListings.clear();

    struct Drain {
        int pending = 1;
        std::function<void()> done;
    };
    auto drain = std::make_shared<Drain>();
    drain->done = std::move(done);
    const auto arrived = [drain] {
        if (--drain->pending == 0 && drain->done) {
            drain->done();
        }
    };

    if (m_libraryReader != nullptr) {
        ++drain->pending;
        auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
        *conn = m_libraryReader->stopped.connectScoped(m_alive.token(), [conn, arrived] {
            conn->disconnect();
            arrived();
        });
        m_libraryReader->stop();
    }
    m_artworkSyncDwellTimer.stop();
    m_artworkReadyCoalesceTimer.stop();
    shutdownArtworkSigning();
    resetArtworkSyncCoreReader();
    m_artworkSyncClients.clear();
    m_legacyArtworkDedupCounts.clear();
    if (m_artworkStore) {
        removeLocalArtworkWatch();
        m_artworkStore->shutdown();
        m_artworkStore.reset();
    }
    if (m_searchRunner != nullptr) {
        ++drain->pending;
        auto runner = std::move(m_searchRunner);
        m_searchWorker = nullptr;
        if (runner->worker != nullptr) {
            runner->worker->supersedeBuild();
            runner->worker->requestInterruption();
        }
        auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
        const auto alive = m_alive.token();
        runner->onExit = [runner, ownerLoop, alive, arrived]() mutable {
            ownerLoop->post([runner = std::move(runner), alive, arrived]() mutable {
                if (runner->thread.joinable()) {
                    runner->thread.join();
                }
                if (alive.alive()) {
                    arrived();
                }
            });
        };
        runner->loop.post([runner]() {
            runner->worker.reset();
            runner->loop.quit();
        });
    }
    arrived();
}

bool RuntimeIpcV2::isIdleMemoryTrimTimerActiveForTest() const
{
    return m_idleMemoryTrimTimer.isActive();
}

void RuntimeIpcV2::scheduleIdleMemoryTrim()
{
    if (m_shuttingDown) return;
    int delayMs = 30000;
    if (const char *env = std::getenv("MZT_RUNTIME_IDLE_TRIM_MS"); env != nullptr && env[0] != '\0') {
        const std::string_view sv = muzaiten::native::trim(env);
        int parsed = 0;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
        if (ec == std::errc{} && ptr == sv.data() + sv.size()) delayMs = std::clamp(parsed, 20, 600000);
    }
    m_idleMemoryTrimTimer.start(delayMs);
}

void RuntimeIpcV2::performIdleMemoryTrim()
{
    if (m_shuttingDown) return;
    if (isLibraryScanActive()) {
        scheduleIdleMemoryTrim();
        return;
    }
    if (m_libraryReader != nullptr) {
        m_libraryReader->releaseIdleMemory(/*dropBrowseIndex=*/true);
    }
    m_filesListings.clear();
    m_core.trimMemoryCaches();
    if (m_searchWorker != nullptr) {
        m_searchWorker->post([w = m_searchWorker]() { w->releaseIdleMemory(); });
    }
    if (m_artworkSyncCoreReader) {
        m_artworkSyncCoreReader->shrinkMemory();
    }
    invalidateCorePlaylistTracksCache();
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
}

LibraryReader *RuntimeIpcV2::ensureLibraryReader()
{
    scheduleIdleMemoryTrim();
    scheduleSearchPreparation();
    if (m_libraryReader != nullptr) return m_libraryReader.get();
    LibraryReader::Paths paths;
    paths.library = m_core.m_stores.library(false);
    paths.playlists = m_core.m_selectedHistory ? StoreFile{} : m_core.m_stores.playlists(false);
    paths.history = m_core.legacyHistoryFile();
    paths.features = m_core.featuresPath();
    paths.selectedHistory = m_core.m_selectedHistory;
    paths.delivery = m_core.m_deliveryPath;
    auto catalogue = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};
    m_libraryReader = std::make_unique<LibraryReader>(std::move(paths), std::move(catalogue));
    m_libraryReader->setServiceRouting(m_core.serviceRouting());
    m_libraryReader->onCatalogueStored([this] {
        m_searchPrepared = false;
        scheduleSearchPreparation();
    });
    if (m_core.m_scanService != nullptr && m_core.m_scanService->running()) {
        m_libraryReader->setScanRunning(true);
    }
    return m_libraryReader.get();
}

Search::SearchWorker *RuntimeIpcV2::ensureSearchWorker()
{
    scheduleIdleMemoryTrim();
    if (m_searchWorker == nullptr) startSearchWorker();
    if (!std::exchange(m_searchUsed, true)) {
        m_searchPrepareTimer.stop();
        m_searchState = SearchIndexState::Loading;
        m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
    }
    return m_searchWorker;
}

void RuntimeIpcV2::scheduleSearchPreparation()
{
    if (m_shuttingDown || m_searchUsed || !m_core.m_selectedHistory) return;
    int delayMs = 1500;
    if (const char *env = std::getenv("MZT_SEARCH_PREPARE_MS"); env != nullptr) delayMs = std::clamp(std::atoi(env), 0, 600000);
    m_searchPrepareTimer.start(delayMs);
}

void RuntimeIpcV2::prepareSearch()
{
    // The end of a scan and the end of the first list build both come back here.
    if (m_shuttingDown || m_searchUsed || m_searchPrepared || !m_core.m_selectedHistory || isLibraryScanActive()) return;
    using namespace muzaiten::projections;
    if (!CatalogueRegistry::latest(catalogueProjectionPath(m_core.m_selectedHistory->corePath()))) return;
    if (m_searchWorker == nullptr) startSearchWorker();
    m_searchPrepared = true;
    m_searchWorker->post([w = m_searchWorker]() { w->prepareIndex(); });
}

void RuntimeIpcV2::refreshSearchIndex()
{
    if (m_searchWorker == nullptr || m_shuttingDown) return;
    if (m_searchUsed) {
        m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
        return;
    }
    m_searchPrepared = false;
    scheduleSearchPreparation();
}

void RuntimeIpcV2::startSearchWorker()
{
    auto corePath = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};
    auto runner = std::make_shared<SearchRunner>();
    runner->worker = std::make_unique<Search::SearchWorker>(
        m_core.m_stores.library(false), Search::SearchWorker::CacheWriter{}, std::move(corePath), &runner->loop);
    m_searchRunner = runner;
    m_searchWorker = runner->worker.get();

    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto alive = m_alive.token();

    m_searchWorker->indexGrew.connect(alive, [this, ownerLoop, alive](int count) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, count]() {
            m_indexedTracks = count;
            if (m_searchState == SearchIndexState::Cold) m_searchState = SearchIndexState::Loading;
        });
    });
    m_searchWorker->indexLoaded.connect(alive, [this, ownerLoop, alive](int count) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, count]() {
            m_indexedTracks = count;
            m_searchState = SearchIndexState::Ready;
            m_searchLastError.clear();
            flushPendingSearchRequests();
            publishDomainEvent("search", {"index_loaded"}, Json{
                {"index_state", searchIndexStateName()},
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });
    m_searchWorker->indexRefreshing.connect(alive, [this, ownerLoop, alive]() {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this]() {
            m_searchState = SearchIndexState::Refreshing;
        });
    });
    m_searchWorker->indexRefreshed.connect(alive, [this, ownerLoop, alive](int count) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, count]() {
            m_indexedTracks = count;
            m_searchState = SearchIndexState::Ready;
            m_searchLastError.clear();
            flushPendingSearchRequests();
            publishDomainEvent("search", {"index_refreshed"}, Json{
                {"index_state", searchIndexStateName()},
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });
    m_searchWorker->indexError.connect(alive, [this, ownerLoop, alive](const std::string &err) {
        const std::string qErr = err;
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, qErr]() {
            m_searchLastError = qErr;
            m_searchState = SearchIndexState::Error;
            flushPendingSearchRequests();
            publishDomainEvent("search", {"index_error"}, Json{
                {"index_state", searchIndexStateName()},
                {"last_error", qErr},
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });
    m_searchWorker->ratingsUpdated.connect(alive, [this, ownerLoop, alive]() {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this]() {
            publishDomainEvent("search", {"ratings_updated"}, Json{
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });

    m_searchState = SearchIndexState::Cold;
    runner->thread = std::jthread([runner]() {
        runner->loop.run();
        runner->worker.reset();
        auto exitCb = std::move(runner->onExit);
        if (exitCb) exitCb();
    });
    refreshSearchRanking();
}

void RuntimeIpcV2::refreshSearchRanking()
{
    if (m_searchWorker == nullptr) return;
    const auto config = m_core.m_database != nullptr
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting("search.ranking"))
        : Search::RankConfig::defaultConfig();
    m_searchWorker->post([worker = m_searchWorker, config]() {
        worker->setDetailedRanking(config);
    });
}

void RuntimeIpcV2::removeLocalArtworkWatch()
{
    if (m_localArtworkFd >= 0 && m_loop != nullptr) {
        m_loop->removeFd(m_localArtworkFd);
    }
    m_localArtworkFd = -1;
}

muzaiten::artwork::ArtworkStore *RuntimeIpcV2::ensureArtworkStore()
{
    if (m_artworkStore) return m_artworkStore.get();
    const std::string cacheDir = AppPaths::cacheDir(m_core.m_stores.profile(), true);
    muzaiten::artwork::StoreConfig cfg;
    cfg.cacheDir = cacheDir;
    if (m_core.m_state != nullptr) {
        cfg.fixedBudgetBytes = std::max<std::int64_t>(
            0, parseInt64Or(m_core.m_state->setting("artwork.cacheBudgetBytes"), 0));
    }
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    cfg.onLocalChange = [this, ownerLoop, alive] {
        if (!alive.alive()) return;
        ownerLoop->scheduleAfter(std::chrono::milliseconds(100), [this, alive] {
            if (alive.alive() && m_localArtworkFd >= 0) {
                deliverLocalArtworkChanges();
            }
        });
    };
    m_artworkStore = std::make_unique<muzaiten::artwork::ArtworkStore>(std::move(cfg));
    if (const int fd = m_artworkStore->localChangeDescriptor(); fd >= 0) {
        if (m_loop->addFd(fd, EPOLLIN, [this, alive](uint32_t) {
                if (alive.alive() && m_artworkStore) {
                    m_artworkStore->drainLocalChanges();
                }
            })) {
            m_localArtworkFd = fd;
        }
    }
    return m_artworkStore.get();
}

void RuntimeIpcV2::deliverLocalArtworkChanges()
{
    if (m_shuttingDown || !m_core.m_ipc || !m_artworkStore) return;
    const auto changed = m_artworkStore->takeChangedDirectories();
    if (changed.empty()) return;
    std::vector<std::uint64_t> clientIds;
    clientIds.reserve(m_artworkSyncClients.size());
    for (const auto &[cid, _] : m_artworkSyncClients) clientIds.push_back(cid);
    for (const auto id : clientIds) {
        const auto client = m_artworkSyncClients.find(id);
        if (client == m_artworkSyncClients.cend()) continue;
        Json keys = Json::array();
        const auto &dirs = client->second.localDirectories;
        for (auto it = dirs.cbegin(); it != dirs.cend(); ++it)
            if (changed.contains(it->second)) keys.push_back(it->first);
        if (!keys.empty()) m_core.m_ipc->sendEventToClient(id, Json{
            {"type", "artwork-sources-changed"},
            {"keys", std::move(keys)},
        });
    }
}

std::string RuntimeIpcV2::searchIndexStateName() const
{
    switch (m_searchState) {
    case SearchIndexState::Cold: return "cold";
    case SearchIndexState::Loading: return "loading";
    case SearchIndexState::Ready: return "ready";
    case SearchIndexState::Refreshing: return "refreshing";
    case SearchIndexState::Error: return "error";
    }
    return "cold";
}

void RuntimeIpcV2::flushLibraryChanged()
{
    m_libraryChangedTimer.stop();
    m_idleMemoryTrimTimer.stop();
    m_libraryChangedPending = false;
    if (m_shuttingDown) return;
    if (m_libraryReader != nullptr) m_libraryReader->noteCatalogueChange();
    ++m_libraryRevision;
    invalidateCorePlaylistTracksCache();
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    ++m_artworkGeneration;
    // A scan or evidence commit changes local membership. Service requests
    // keep their own account, descriptor and cache lifetime guards.
    const bool scanRunning = m_core.m_scanService != nullptr && m_core.m_scanService->running();
    if (scanRunning) {
        m_deferredSearchRebuildAfterScan = true;
    } else {
        m_deferredSearchRebuildAfterScan = false;
        refreshSearchIndex();
    }
    publishDomainEvent("library", {"library"}, Json{
        {"library_revision", static_cast<std::int64_t>(m_libraryRevision)},
    });
}

void RuntimeIpcV2::notifyLibraryChanged()
{
    if (m_shuttingDown) return;
    if (m_core.m_scanService != nullptr && m_core.m_scanService->running()) {
        m_libraryChangedPending = true;
        if (!m_libraryChangedTimer.isActive()) {
            m_libraryChangedTimer.start(10000);
        }
        return;
    }
    flushLibraryChanged();
}

std::pair<muzaiten::native::AliveToken, Async::Revision> RuntimeIpcV2::acquireLibraryReadSlot(LibraryReadKind kind)
{
    const std::uint64_t clientId = m_core.m_ipc != nullptr ? m_core.m_ipc->currentIpcClientId() : 0;
    const auto key = std::make_pair(clientId, static_cast<int>(kind));
    auto &slot = m_libraryReadSlots[key];
    if (!slot.guard) {
        slot.guard = std::make_shared<muzaiten::native::AliveGuard>();
    }
    const Async::Revision rev = ++slot.revision;
    return {slot.guard->token(), rev};
}

void RuntimeIpcV2::notifyCurrentTrackChanged(const Track &track)
{
    const std::string id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    m_lastPublishedDurationMs = track.durationMs > 0 ? track.durationMs : -1;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta("playback", {
            "current_track",
            "artwork",
            "duration",
        });
    }
}

void RuntimeIpcV2::notifyCurrentTrackUpdated(const Track &track)
{
    const std::string id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    if (track.durationMs > 0) {
        m_lastPublishedDurationMs = track.durationMs;
    }
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta("playback", {
            "current_track",
            "duration",
        });
    }
}

void RuntimeIpcV2::notifyDurationChanged(std::int64_t durationMs)
{
    if (durationMs <= 0) return;
    if (m_lastPublishedDurationMs >= 0 && std::abs(durationMs - m_lastPublishedDurationMs) < 50) {
        return;
    }
    m_lastPublishedDurationMs = durationMs;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta("playback", {"duration"});
    }
}

void RuntimeIpcV2::notifyPlaylistsChanged()
{
    ++m_playlistsRevision;
    invalidateCorePlaylistCaches();
    publishDomainEvent("playlists", {"playlists"}, Json{
        {"playlists_revision", static_cast<std::int64_t>(m_playlistsRevision)},
    });
}

void RuntimeIpcV2::notifyRatingChanged(const std::string &path, int effectiveRating, const std::string &recordingSubject,
                                       const std::string &extensionConnectionId)
{
    ++m_libraryRevision;
    invalidateCorePlaylistTracksCache();
    const std::string pathStd = path;
    const std::string recordingStd = recordingSubject;
    if (!m_searchUsed) {
        refreshSearchIndex();
    } else if (m_searchWorker != nullptr && !m_shuttingDown) {
        m_searchWorker->post([w = m_searchWorker, pathStd, effectiveRating, recordingStd]() {
            w->updateTrackRating(pathStd, effectiveRating, recordingStd, /*persistCache=*/true);
        });
    }
    Json payload{
        {"path", TrackJson::publicPath(pathStd)},
        {"effective_rating",
         effectiveRating < 0 ? Json(nullptr) : Json(effectiveRating)},
    };
    if (!extensionConnectionId.empty()) {
        payload["extension_connection_id"] = extensionConnectionId;
    }
    publishDomainEvent("library", {"rating"}, payload);
}


std::string RuntimeIpcV2::currentArtworkKey() const
{
    if (m_core.m_player != nullptr) {
        const std::string liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return liveId;
        }
    }
    if (!m_currentArtworkKey.empty()) return m_currentArtworkKey;
    if (m_core.m_player != nullptr) {
        return artworkKeyForTrack(m_core.m_player->currentTrack());
    }
    return {};
}

std::string RuntimeIpcV2::currentArtworkPath() const
{
    if (m_core.m_player != nullptr) {
        const std::string liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return {};
        }
    }
    if (!m_currentArtworkPath.empty() && pathExists(m_currentArtworkPath)) {
        return m_currentArtworkPath;
    }
    return {};
}

bool RuntimeIpcV2::publishNotice(const std::string &message, int timeoutMs)
{
    const std::string redacted =
        muzaiten::native::trimUnicode(muzaiten::SecretRedactor::global().redactString(message));
    if (redacted.empty()) return false;
    const std::string severity = inferNoticeSeverity(redacted);
    const int effectiveTimeoutMs = timeoutMs > 0
        ? timeoutMs
        : (severity == "error" ? 7000 : 4000);
    const std::uint64_t noticeId = ++m_nextNoticeId;
    const Json payload{
        {"event", "notice"},
        {"notice_id", static_cast<std::int64_t>(noticeId)},
        {"message", redacted},
        {"timeout_ms", effectiveTimeoutMs},
        {"severity", severity},
    };
    const bool given = publishDomainEvent("notices", {"notice"}, payload);
    if (isPlaybackNoticeMessage(redacted)) {
        publishDomainEvent("playback", {"notice"}, payload);
    }
    return given;
}

void RuntimeIpcV2::giveRecoveryWarning()
{
    auto *folder = m_core.m_recoveryFolder.get();
    if (m_shuttingDown || folder == nullptr || m_core.m_ipc == nullptr || !m_core.m_ipc->hasReceiver("notices")) return;
    const auto warning = folder->pendingWarning();
    if (warning.empty()) return;
    // A window that is behind drops events. The warning then waits for the next chance.
    if (publishNotice(warning, 60000)) folder->warningGiven();
}

bool RuntimeIpcV2::publishDomainEvent(const std::string &domain, const std::vector<std::string> &changedKeys, const Json &extra)
{
    if (m_shuttingDown || m_core.m_ipc == nullptr) return false;
    ++m_core.m_ipcEffectWatermark;
    Json payload = extra.is_object() ? extra : Json::object();
    payload["type"] = "delta";
    payload["domain"] = domain;
    payload["revision"] = static_cast<std::int64_t>(m_core.m_ipcEffectWatermark);
    payload["effect_watermark"] = static_cast<std::int64_t>(m_core.m_ipcEffectWatermark);
    payload["changed_keys"] = nj::toJsonStringArray(changedKeys);
    return m_core.m_ipc->publishEvent(domain, m_core.m_ipcEffectWatermark, payload);
}

std::optional<Json> RuntimeIpcV2::dispatch(const std::string &command, const Json &args,
                                           const std::string &effectiveActor, std::uint64_t effectiveCommandId)
{
    (void)(effectiveCommandId);

    bool matched = true;
    Json result = [&]() -> Json {
    // Library
    if (command == "library-artists") return handleLibraryArtists(args);
    if (command == "library-albums") return handleLibraryAlbums(args);
    if (command == "library-tracks") return handleLibraryTracks(args);
    if (command == "library-track-details") return handleLibraryTrackDetails(args);
    if (command == "library-roots-list") return handleLibraryRootsList();
    if (command == "library-roots-add") return handleLibraryRootsAdd(args);
    if (command == "library-roots-remove") return handleLibraryRootsRemove(args);
    if (command == "library-link-roots-list") return handleLibraryLinkRootsList();
    if (command == "library-link-roots-apply") return handleLibraryLinkRootsApply(args);
    if (command == "library-mpd") return handleMpdSource(args);
    if (command == "library-remove-missing") return handleRemoveMissing();
    if (command == "library-scan-config") return handleLibraryScanConfig(args);
    if (command == "library-scan-start") return handleLibraryScanStart(args);
    if (command == "library-scan-status") return handleLibraryScanStatus();
    if (command == "library-scan-cancel") return handleLibraryScanCancel();
    if (command == "library-scan-resume") return handleLibraryScanResume();
    if (command == "library-scan-discard") return handleLibraryScanDiscard();

    // Search
    if (command == "search-query") return handleSearchQuery(args, /*legacyShape=*/false);
    if (command == "search") return handleSearchQuery(args, /*legacyShape=*/true);
    if (command == "search-status") return handleSearchStatus();
    if (command == "search-rebuild") return handleSearchRebuild();

    // Artwork
    if (command == "artwork-resolve") return handleArtworkResolve(args);
    if (command == "artwork-sync") return handleArtworkSync(args);
    if (command == "artwork-cache-status") return handleArtworkCacheStatus();
    if (command == "artwork-cache-set-budget") return handleArtworkCacheSetBudget(args);
    if (command == "artwork-cache-clear") return handleArtworkCacheClear();

    // Debug Telemetry & Side-Effect-Free Artwork Explain
    if (command == "debug-telemetry-status") return handleDebugTelemetryStatus();
    if (command == "debug-telemetry-set") return handleDebugTelemetrySet(args);
    if (command == "debug-telemetry-client-state") return handleDebugTelemetryClientState(args);
    if (command == "debug-telemetry-explain-artwork") return handleDebugTelemetryExplainArtwork(args);

    // Queue & Transport extras
    if (command == "queue-play-next") return handleQueuePlayNext(args, effectiveActor);
    if (command == "queue-deduplicate") return handleQueueDeduplicate(effectiveActor);
    if (command == "queue-collapse-play-next") return handleQueueCollapsePlayNext();
    if (command == "queue-set-autoplay") return handleQueueSetAutoplay(args);
    if (command == "queue-set-autoplay-source") return handleQueueSetAutoplaySource(args);
    if (command == "queue-play-config") return handleQueuePlayConfig(args);
    if (command == "queue-set-live-mirror") return handleQueueSetLiveMirror(args);
    if (command == "queue-load-more") return handleQueueLoadMore(args);
    if (command == "queue-playlist-diff") return handleQueuePlaylistDiff(args);
    if (command == "observed-diff") return handleObservedDiff(args, effectiveActor);
    if (command == "queue-playlist-remote") return handleQueuePlaylistRemote(args);
    if (command == "queue-playlist-edit-diff") return handleQueuePlaylistDiff(args, effectiveActor, true);
    if (command == "queue-playlist-sync") return handleQueuePlaylistSync(args, effectiveActor);
    if (command == "stop-after-status") return handleStopAfterStatus();
    if (command == "stop-after-set") return handleStopAfterSet(args);
    if (command == "shuffle-percent") return handleShufflePercent(args);

    // Output / Playback Profile & Playback Resume
    if (command == "playback-spectrum") return handlePlaybackSpectrum(args);
    if (command == "audio-profile-status") return handleAudioProfileStatus();
    if (command == "audio-profile-set") return handleAudioProfileSet(args);
    if (command == "audio-device-takeover") return handleAudioDeviceTakeover(args);
    if (command == "audio-device-release") return handleAudioDeviceRelease(args);
    if (command == "playback-resume-status") return handlePlaybackResumeStatus();
    if (command == "playback-resume-apply") return handlePlaybackResumeApply(args);

    // Playlists & Auto-saved Queue Snapshots
    if (command == "observed-playlists") return handleObservedPlaylists(args, effectiveActor);
    if (command == "playlists-list") return handlePlaylistsList(args);
    if (command == "playlist-tracks") return handlePlaylistTracks(args);
    if (command == "playlist-create") return handlePlaylistCreate(args);
    if (command == "playlist-rename") return handlePlaylistRename(args);
    if (command == "playlist-delete") return handlePlaylistDelete(args);
    if (command == "playlist-add-items"
        || command == "playlist-remove-items"
        || command == "playlist-reorder-items"
        || command == "playlist-move-items"
        || command == "playlist-insert-items"
        || command == "playlist-edit-match"
        || command == "playlist-edit-comment"
        || command == "playlist-resolve-multi-matches"
        || command == "playlist-remove-missing"
        || command == "playlist-remove-duplicates"
        || command == "playlist-undo"
        || command == "playlist-redo"
        || command == "playlist-export")
        return handlePlaylistEdit(command, args, effectiveActor);
    if (command == "playlist-play") return handlePlaylistPlayOrEnqueue(args, /*play=*/true, effectiveActor);
    if (command == "playlist-enqueue") return handlePlaylistPlayOrEnqueue(args, /*play=*/false, effectiveActor);
    if (command == "playlist-import-file") return handlePlaylistImportFile(args);
    if (command == "queue-snapshots-list") return handleQueueSnapshotsList();
    if (command == "queue-snapshot-tracks") return handleQueueSnapshotTracks(args);
    if (command == "queue-snapshot-restore") return handleQueueSnapshotRestore(args);
    if (command == "queue-snapshot-merge") {
        const std::string key = nj::getString(args, "key");
        if (key.empty()) return makeError("Choose a saved queue", "invalid-request");
        if (!m_core.m_queueSession) return makeError("Queue session is unavailable");
        const auto snapshot = m_core.m_queueSession->queueSnapshotByKey(key);
        if (snapshot.empty()) return makeError("Queue snapshot not found", "not-found");
        const int added = m_core.m_queueSession->mergeSnapshot(snapshot, effectiveActor);
        if (added <= 0) return makeError("Saved queue has no tracks to add", "empty-queue");
        return Json{{"added", added}, {"status", m_core.ipcStatus()}};
    }
    if (command == "queue-snapshot-save-as") return handleQueueSnapshotSaveAs(args);
    if (command == "queue-snapshots-remove") return handleQueueSnapshotsRemove(args);

    // Files
    if (command == "files-roots") return handleFilesRoots();
    if (command == "files-list") return handleFilesList(args);
    if (command == "files-import-directory") return handleFilesImportDirectory(args);

    // History & Scrobblers
    if (command == "history-list") return handleHistoryList(args);
    if (command == "history-stats") return handleHistoryStats();
    if (command == "history-scrobble-selected") return handleHistoryScrobbleSelected(args);
    if (command == "history-forget-behavior") return handleHistoryForgetBehavior(args);
    if (command == "scrobblers-status") return handleScrobblersStatus();
    if (command == "scrobblers-set-offline") return handleScrobblersSetOffline(args);
    if (command == "scrobblers-set-threshold") return handleScrobblersSetThreshold(args);
    if (command == "scrobbler-retry-pending") return handleScrobblerRetryPending(args);
    if (command == "scrobbler-clear-backlog") return handleScrobblerClearBacklog(args);
    if (command == "scrobbler-set-enabled") return handleScrobblerSetEnabled(args);
    if (command == "scrobbler-add") return handleScrobblerAdd(args);
    if (command == "scrobbler-remove") return handleScrobblerRemove(args);
    if (command == "scrobbler-credentials-set") return handleScrobblerCredentialsSet(args);
    if (command == "scrobbler-credential-action") return handleScrobblerCredentialAction(args);
    if (command == "scrobbler-test") return handleScrobblerTest(args);
    if (command == "scrobbler-lastfm-auth-begin") return handleScrobblerLastFmAuthBegin(args);
    if (command == "scrobbler-backfill-start") return handleScrobblerBackfillStart(args);
    if (command == "scrobbler-backfill-cancel") return handleScrobblerBackfillCancel();
    if (command == "scrobbler-backfill-reset") return handleScrobblerBackfillReset(args);

    // Rating / Flags
    if (command == "rating-tags-sync") return handleRatingTagsSync(args);
    if (command == "rating-review-list") return handleRatingReview(args, false);
    if (command == "rating-review-resolve") return handleRatingReview(args, true);
    if (command == "personal-annotation-inspect") return handlePersonalAnnotation(args, false);
    if (command == "personal-annotation-clear-rating")
        return handlePersonalAnnotation(args, false, true);
    if (command == "personal-annotation-resolve") return handlePersonalAnnotation(args, true);
    if (command == "duplicate-copies-list") return handleDuplicateCopies(args, false);
    if (command == "duplicate-copy-pin") return handleDuplicateCopies(args, true);
    if (command == "rate-album") return handleRateAlbum(args);
    if (command == "track-flags-get") return handleTrackFlagsGet(args);
    if (command == "track-flags-set") return handleTrackFlagsSet(args);

    // Extensions Catalogue
    if (command == "extension-catalogue-open") return handleExtensionCatalogueOpen(args);
    if (command == "extension-catalogue-browse") return handleExtensionCatalogueBrowse(args);
    if (command == "extension-catalogue-search") return handleExtensionCatalogueSearch(args);
    if (command == "extension-catalogue-detail") return handleExtensionCatalogueDetail(args);
    if (command == "extension-catalogue-close") return handleExtensionCatalogueClose(args);
    if (command == "extension-catalogue-action") return handleExtensionCatalogueAction(args);
    if (command == "extension-catalogue-direct-action") return handleExtensionCatalogueDirectAction(args);
    if (command == "extension-accounts-list") return handleExtensionAccountsList(args);
    if (command == "extension-account-switch") return handleExtensionAccountSwitch(args);

    // Extension Sign-In & Secret Vault
    if (command == "extension-management-options") return handleExtensionManagementOptions(args);
    if (command == "extension-capability-grant") return handleExtensionCapabilityGrant(args);
    if (command == "extension-settings-get") return handleExtensionSettingsGet(args);
    if (command == "extension-settings-set") return handleExtensionSettingsSet(args);
    if (command == "extension-credentials-copy") return handleExtensionCredentialsCopy(args);
    if (command == "extension-signin-begin") return handleExtensionSignInBegin(args);
    if (command == "extension-signin-view") return handleExtensionSignInView(args);
    if (command == "extension-signin-answer") return handleExtensionSignInAnswer(args);
    if (command == "extension-signin-launch") return handleExtensionSignInLaunch(args);
    if (command == "extension-signin-cancel") return handleExtensionSignInCancel(args);
    if (command == "extension-vault-status") return handleExtensionVaultStatus();
    if (command == "extension-vault-select-backend") return handleExtensionVaultSelectBackend(args);
    if (command == "extension-vault-open") return handleExtensionVaultOpen(args);
    if (command == "extension-vault-lock") return handleExtensionVaultLock();

    // Radio, Taste, Ranking, Genre Curation
    if (command == "extension-radio-start") return handleExtensionRadioStart(args, effectiveActor);
    if (command == "queue-radio-cancel") return handleQueueRadioCancel(args);
    if (command == "radio-status") return handleRadioStatus();
    if (command == "radio-toggle") return handleRadioToggle(args);
    if (command == "radio-refresh") return handleRadioRefresh(args);
    if (command == "radio-config-set") return handleRadioConfigSet(args);
    if (command == "radio-profiles-list") return handleRadioProfilesList();
    if (command == "radio-profile-edit") return handleRadioProfileEdit(args);
    if (command == "radio-profile-exchange") return handleRadioProfileExchange(args);
    if (command == "radio-profile-select") return handleRadioProfileSelect(args);
    if (command == "radio-profile-undo") return handleRadioProfileUndo();
    if (command == "radio-profile-redo") return handleRadioProfileRedo();
    if (command == "taste-profile-status") return handleTasteProfileStatus();
    if (command == "taste-profile-exclude") return handleTasteProfileExclude(args);
    if (command == "ranking-config-get") return handleRankingConfigGet();
    if (command == "ranking-config-set") return handleRankingConfigSet(args);
    if (command == "genre-curation-status") return handleGenreCurationStatus();
    if (command == "genre-curation-set") return handleGenreCurationSet(args);

    // Audio Analysis & Semantic Search
    if (command == "analysis-status") return handleAnalysisStatus();
    if (command == "semantic-provider-status") return handleSemanticProvider(args, false);
    if (command == "semantic-model-download") return handleSemanticProvider(args, true);
    if (command == "analysis-semantic-config") return handleAnalysisSemanticConfig(args);
    if (command == "analysis-start") return handleAnalysisStart(args);
    if (command == "analysis-cancel") return handleAnalysisCancel();
    if (command == "semantic-search-status") return handleSemanticSearchStatus();
    if (command == "semantic-search-query") return handleSemanticSearchQuery(args);

    // Checkpoints, Recovery Folder, Legacy Adoption
    if (command == "checkpoints-list") return handleCheckpointsList(args);
    if (command == "checkpoint-restore") return handleCheckpointRestore(args);
    if (command == "recovery-folder-set") return handleRecoveryFolderSet(args);
    if (command == "legacy-adoption-status") return handleLegacyAdoptionStatus();
    if (command == "legacy-adoption-run") return handleLegacyAdoptionRun(args);
    if (command == "older-library-status") {
        Json status = OlderDatabases::status(m_core.m_stores);
        status["removing"] = m_olderLibraryRemoving;
        return status;
    }
    if (command == "older-library-remove") return handleOlderLibraryRemove();
    if (command == "ui-legacy-settings-export") return handleUiLegacySettingsExport();

    matched = false;
    return Json::object();
    }();

    if (!matched) {
        return std::nullopt;
    }
    return std::optional<Json>(std::in_place, std::move(result));
}

// ============================================================================
// 1. Library
// ============================================================================

namespace {

// Lets one read list songs whose tags are not read yet, by the names guessed
// from their path. The connection is shared, so the choice ends with the read.
class GuessedSongs final {
public:
    GuessedSongs(Database &library, bool visible) : m_library(library) { m_library.setGuessedPlaceholdersVisible(visible); }
    ~GuessedSongs() { m_library.setGuessedPlaceholdersVisible(false); }
    GuessedSongs(const GuessedSongs &) = delete;
    GuessedSongs &operator=(const GuessedSongs &) = delete;

private:
    Database &m_library;
};

} // namespace

Json RuntimeIpcV2::handleLibraryArtists(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(nj::getString(args, "group_mode"));
    const std::string filter = muzaiten::native::trimUnicode(nj::getString(args, "filter"));
    const std::string sortKey = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "sort")));
    const bool descending = parseSortDescending(args);
    const bool showPlaceholders = nj::getBool(args, "show_placeholders",
        m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1");
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [revision = m_libraryRevision, sharedReply, filter, sortKey, descending, offset, limit](std::vector<Artist> artists) mutable {
        if (!filter.empty()) {
            std::vector<Artist> matched;
            matched.reserve(artists.size());
            for (const Artist &a : artists) {
                if (muzaiten::native::containsCaseInsensitive(a.name, filter)
                    || muzaiten::native::containsCaseInsensitive(a.sortName, filter)) {
                    matched.push_back(a);
                }
            }
            artists = std::move(matched);
        }

        const bool sortByCount = sortKey == "album_count";
        std::stable_sort(artists.begin(), artists.end(), [sortByCount, descending](const Artist &a, const Artist &b) {
            if (sortByCount && a.albumCount != b.albumCount) {
                return descending ? (a.albumCount > b.albumCount) : (a.albumCount < b.albumCount);
            }
            const std::string ka = a.sortName.empty() ? a.name : a.sortName;
            const std::string kb = b.sortName.empty() ? b.name : b.sortName;
            const int cmp = muzaiten::native::compareCollate(ka, kb);
            if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
            return a.selectionKey() < b.selectionKey();
        });

        const int total = static_cast<int>(artists.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        Json arr = Json::array();
        for (int i = start; i < end; ++i) {
            const Artist &a = artists.at(i);
            arr.push_back(Json{
                {"id", a.id},
                {"selection_key", a.selectionKey()},
                {"name", a.name},
                {"sort_name", a.sortName},
                {"album_count", a.albumCount},
            });
        }
        if (*sharedReply) {
            (*sharedReply)(Json{
                {"revision", static_cast<std::int64_t>(revision)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
                {"has_more", end < total},
                {"artists", std::move(arr)},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto [ctx, readRevision] = acquireLibraryReadSlot(LibraryReadKind::Artists);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Artists;
        query.groupMode = mode;
        query.showPlaceholders = showPlaceholders;
        reader->localCatalogue(ctx, readRevision, std::move(query),
            [finish = std::move(finish), sharedReply](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError("Request superseded by a newer library query", "superseded"));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Library read failed" : res.error.message));
                    return;
                }
                finish(std::move(res.value->artists));
            });
        return Json::object();
    }

    reader->read(ctx, readRevision,
        [mode, showPlaceholders](LibraryReader::Stores &stores) -> std::vector<Artist> {
            const GuessedSongs guessed(stores.library, showPlaceholders);
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const auto v = stores.library.albumArtists();
                return std::vector<Artist>(v.begin(), v.end());
            }
            // Group legacy library tracks by track_artist, genre, year, or composer.
            std::unordered_map<std::string, std::string> displayByFolded;
            std::unordered_map<std::string, std::unordered_set<std::string>> albumsByFolded;
            for (const Track &t : stores.library.allTracks()) {
                const std::string albumKey = t.albumArtistName + '\x1f'
                    + t.albumTitle;
                for (const std::string &label : legacyGroupLabelsForTrack(stores, t, mode)) {
                    const std::string folded = muzaiten::native::caseFold(label);
                    if (!displayByFolded.contains(folded)) {
                        displayByFolded.insert_or_assign(folded, label);
                    }
                    albumsByFolded[folded].insert(albumKey);
                }
            }
            std::vector<Artist> out;
            out.reserve(albumsByFolded.size());
            for (auto it = albumsByFolded.cbegin(); it != albumsByFolded.cend(); ++it) {
                Artist a;
                a.name = mapValue(displayByFolded, it->first);
                a.albumCount = static_cast<int>(it->second.size());
                out.push_back(std::move(a));
            }
            return out;
        },
        [finish = std::move(finish), sharedReply](Async::Result<std::vector<Artist>> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError("Request superseded by a newer library query", "superseded"));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Library read failed" : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryAlbums(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(nj::getString(args, "group_mode"));
    const std::string artist = nj::getString(args, "artist");
    const std::string filter = muzaiten::native::trimUnicode(nj::getString(args, "filter"));
    const std::string sortKey = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "sort")));
    const bool descending = parseSortDescending(args);
    const bool reverseGroups = nj::getBool(args, "reverse_groups", false);
    const bool showPlaceholders = nj::getBool(args, "show_placeholders",
        m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1");
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", kDefaultListLimit, 0, kMaxCollectionLimit);

    const MusicSort::SortField field = parseAlbumSortField(sortKey);

    struct AlbumRow {
        Album album;
        std::string representativePath;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [revision = m_libraryRevision, sharedReply, filter, field, descending, reverseGroups, offset, limit](
                      std::vector<AlbumRow> rows) mutable {
        if (!filter.empty()) {
            std::vector<AlbumRow> matched;
            matched.reserve(rows.size());
            for (auto &row : rows) {
                if (muzaiten::native::containsCaseInsensitive(row.album.title, filter)
                    || muzaiten::native::containsCaseInsensitive(row.album.albumArtistName, filter)
                    || muzaiten::native::containsCaseInsensitive(row.album.date, filter)) {
                    matched.push_back(std::move(row));
                }
            }
            rows = std::move(matched);
        }

        const auto cmp = MusicSort::makeComparator<Album>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, reverseGroups);
        std::stable_sort(rows.begin(), rows.end(), [&cmp](const AlbumRow &a, const AlbumRow &b) {
            return cmp(a.album, b.album);
        });

        const int total = static_cast<int>(rows.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        Json arr = Json::array();
        for (int i = start; i < end; ++i) {
            arr.push_back(albumToJson(rows.at(i).album, rows.at(i).representativePath));
        }
        if (*sharedReply) {
            (*sharedReply)(Json{
                {"revision", static_cast<std::int64_t>(revision)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
                {"has_more", end < total},
                {"playlist_editions", true},
                {"albums", std::move(arr)},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto [ctx, readRevision] = acquireLibraryReadSlot(LibraryReadKind::Albums);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Albums;
        query.artist = artist;
        query.groupMode = mode;
        query.showPlaceholders = showPlaceholders;
        query.allArtists = artist.empty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        query.reverseGroups = reverseGroups;
        reader->localCatalogue(ctx, readRevision, std::move(query),
            [revision = m_libraryRevision, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError("Request superseded by a newer library query", "superseded"));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Library read failed" : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const auto &albums = res.value->albums;
                    const auto &repPaths = res.value->albumRepresentativePaths;
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(albums.size());
                    Json arr = Json::array();
                    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(albums.size()); ++i) {
                        const std::string rep = i < static_cast<std::ptrdiff_t>(repPaths.size()) ? repPaths.at(i) : std::string{};
                        arr.push_back(albumToJson(albums.at(i), rep));
                    }
                    if (*sharedReply) {
                        (*sharedReply)(Json{
                            {"revision", static_cast<std::int64_t>(revision)},
                            {"total_count", total},
                            {"offset", start},
                            {"limit", limit},
                            {"has_more", end < total},
                            {"playlist_editions", true},
                            {"albums", std::move(arr)},
                        });
                    }
                    return;
                }
                std::vector<AlbumRow> rows;
                const auto &albums = res.value->albums;
                const auto &repPaths = res.value->albumRepresentativePaths;
                rows.reserve(albums.size());
                for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(albums.size()); ++i) {
                    const std::string rep = i < static_cast<std::ptrdiff_t>(repPaths.size()) ? repPaths.at(i) : std::string{};
                    rows.push_back({albums.at(i), rep});
                }
                finish(std::move(rows));
            });
        return Json::object();
    }

    reader->read(ctx, readRevision,
        [artist, mode, showPlaceholders](LibraryReader::Stores &stores) -> std::vector<AlbumRow> {
            const GuessedSongs guessed(stores.library, showPlaceholders);
            std::vector<AlbumRow> rows;
            if (artist.empty()) {
                const std::vector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
                rows.reserve(static_cast<std::ptrdiff_t>(all.size()));
                for (const Database::AlbumWithPath &entry : all) {
                    rows.push_back({entry.album, entry.representativePath});
                }
                return rows;
            }
            const std::string artistStd = artist;
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const std::vector<Album> albums = stores.library.albumsForArtist(artistStd);
                std::unordered_map<std::string, std::string> firstPathByAlbum;
                for (const Track &t : stores.library.tracksForArtist(artistStd)) {
                    firstPathByAlbum.try_emplace(t.albumTitle, t.path);
                }
                rows.reserve(static_cast<std::ptrdiff_t>(albums.size()));
                for (const Album &a : albums) {
                    const auto it = firstPathByAlbum.find(a.title);
                    rows.push_back({a, it != firstPathByAlbum.end() ? it->second : std::string{}});
                }
                return rows;
            }
            const std::vector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
            std::unordered_map<std::string, Database::AlbumWithPath> albumByKey;
            albumByKey.reserve(all.size());
            for (const Database::AlbumWithPath &entry : all) {
                albumByKey.insert_or_assign(entry.album.albumArtistName + '\x1f' + entry.album.title, entry);
            }
            struct MatchedAlbum {
                int trackCount = 0;
                std::string firstTrackPath;
            };
            std::unordered_map<std::string, MatchedAlbum> matchedByKey;
            std::vector<std::string> orderKeys;
            for (const Track &t : stores.library.allTracks()) {
                if (!legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                    continue;
                }
                const std::string albumKey = t.albumArtistName + '\x1f' + t.albumTitle;
                auto it = matchedByKey.find(albumKey);
                if (it == matchedByKey.end()) {
                    orderKeys.push_back(albumKey);
                    matchedByKey.emplace(albumKey, MatchedAlbum{1, t.path});
                } else {
                    ++it->second.trackCount;
                }
            }
            rows.reserve(static_cast<std::ptrdiff_t>(orderKeys.size()));
            for (const std::string &albumKey : orderKeys) {
                const MatchedAlbum &m = matchedByKey.at(albumKey);
                const auto albIt = albumByKey.find(albumKey);
                if (albIt != albumByKey.end()) {
                    Album alb = albIt->second.album;
                    alb.trackCount = m.trackCount;
                    const std::string &rep = !albIt->second.representativePath.empty()
                        ? albIt->second.representativePath
                        : m.firstTrackPath;
                    rows.push_back({std::move(alb), rep});
                }
            }
            return rows;
        },
        [finish = std::move(finish), sharedReply](Async::Result<std::vector<AlbumRow>> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError("Request superseded by a newer library query", "superseded"));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Library read failed" : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryTracks(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(nj::getString(args, "group_mode"));
    const std::string artist = nj::getString(args, "artist");
    std::vector<std::string> albums;
    if (const Json *albumsVal = nj::findField(args, "albums"); albumsVal && albumsVal->is_array()) {
        for (const auto &v : *albumsVal) {
            if (v.is_string()) {
                const std::string s = nj::getStringOr(v);
                if (!s.empty()) albums.push_back(s);
            }
        }
    }
    const std::string filter = muzaiten::native::trimUnicode(nj::getString(args, "filter"));
    const std::string sortKey = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "sort")));
    const bool descending = parseSortDescending(args);
    const bool showPlaceholders = nj::getBool(args, "show_placeholders",
        m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1");
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", kDefaultListLimit, 0, kMaxCollectionLimit);

    MusicSort::SortField field = MusicSort::SortField::TrackNumber;
    if (sortKey == "title") field = MusicSort::SortField::Title;
    else if (sortKey == "album") field = MusicSort::SortField::AlbumTitle;
    else if (sortKey == "artist") field = MusicSort::SortField::Artist;
    else if (sortKey == "duration") field = MusicSort::SortField::Duration;
    else if (sortKey == "year") field = MusicSort::SortField::Year;
    else if (sortKey == "rating") field = MusicSort::SortField::Rating;
    else if (sortKey == "date") field = MusicSort::SortField::DateAdded;

    struct TrackPage {
        std::vector<Track> tracks;
        std::unordered_set<std::string> neverRadio;
        std::unordered_set<std::string> noLearn;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    // The rows belong to the library as it is asked for, not as it is when the
    // reply leaves. A client compares revisions to join pages.
    const auto revision = m_libraryRevision;
    auto finish = [this, revision, sharedReply, filter, field, descending, offset, limit](TrackPage page) mutable {
        auto &tracks = page.tracks;
        if (!filter.empty()) {
            std::vector<Track> matched;
            matched.reserve(tracks.size());
            for (const Track &t : tracks) {
                if (muzaiten::native::containsCaseInsensitive(t.title, filter)
                    || muzaiten::native::containsCaseInsensitive(t.artistName, filter)
                    || muzaiten::native::containsCaseInsensitive(t.albumTitle, filter)
                    || muzaiten::native::containsCaseInsensitive(t.albumArtistName, filter)
                    || muzaiten::native::containsCaseInsensitive(t.filename, filter)) {
                    matched.push_back(t);
                }
            }
            tracks = std::move(matched);
        }

        const auto cmp = MusicSort::makeComparator<Track>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
        std::stable_sort(tracks.begin(), tracks.end(), cmp);

        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &page.neverRadio;
        ctx.noLearnPaths = &page.noLearn;

        Json arr = Json::array();
        for (int i = start; i < end; ++i) {
            arr.push_back(trackToJson(tracks.at(i), -1, &ctx));
        }
        if (*sharedReply) {
            (*sharedReply)(Json{
                {"revision", static_cast<std::int64_t>(revision)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
                {"has_more", end < total},
                {"tracks", std::move(arr)},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    const std::string sourceFile = nj::getString(args, "source_file");
    auto [reqCtx, readRevision] = acquireLibraryReadSlot(
        sourceFile.empty() ? LibraryReadKind::Tracks : LibraryReadKind::TrackSource);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Tracks;
        query.sourceFile = sourceFile;
        query.artist = artist;
        query.albums = albums;
        query.groupMode = mode;
        query.showPlaceholders = showPlaceholders;
        query.allArtists = artist.empty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        reader->localCatalogue(reqCtx, readRevision, std::move(query),
            [this, revision, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError("Request superseded by a newer library query", "superseded"));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Library read failed" : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(res.value->tracks.size());
                    TrackJsonContext jsonCtx;
                    jsonCtx.radioPickPaths = &m_core.m_radioPickPaths;
                    Json arr = Json::array();
                    for (const Track &t : res.value->tracks) {
                        arr.push_back(trackToJson(t, -1, &jsonCtx));
                    }
                    if (*sharedReply) {
                        (*sharedReply)(Json{
                            {"revision", static_cast<std::int64_t>(revision)},
                            {"total_count", total},
                            {"offset", start},
                            {"limit", limit},
                            {"has_more", end < total},
                            {"tracks", std::move(arr)},
                        });
                    }
                    return;
                }
                TrackPage page;
                page.tracks = std::move(res.value->tracks);
                finish(std::move(page));
            });
        return Json::object();
    }

    reader->read(reqCtx, readRevision,
        [artist, albums, mode, showPlaceholders](LibraryReader::Stores &stores) -> TrackPage {
            const GuessedSongs guessed(stores.library, showPlaceholders);
            TrackPage page;
            const std::vector<std::string> albumsStd = albums;
            if (artist.empty()) {
                const auto v = stores.library.allTracks(albumsStd);
                page.tracks = std::vector<Track>(v.begin(), v.end());
            } else if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const auto v = stores.library.tracksForArtist(artist, albumsStd);
                page.tracks = std::vector<Track>(v.begin(), v.end());
            } else {
                const std::vector<Track> all = stores.library.allTracks(albumsStd);
                page.tracks.reserve(static_cast<std::ptrdiff_t>(all.size()));
                for (const Track &t : all) {
                    if (legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                        page.tracks.push_back(t);
                    }
                }
            }
            for (const auto &p : stores.library.flaggedPaths(Database::TrackFlag::NeverRadio)) {
                page.neverRadio.insert(p);
            }
            for (const auto &p : stores.library.flaggedPaths(Database::TrackFlag::NoLearn)) {
                page.noLearn.insert(p);
            }
            return page;
        },
        [finish = std::move(finish), sharedReply](Async::Result<TrackPage> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError("Request superseded by a newer library query", "superseded"));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Library read failed" : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryTrackDetails(const Json &args)
{
    const std::string pathArg = nj::getString(args, "path");
    const std::string connArg = muzaiten::native::trimUnicode(nj::getString(args, "extension_connection_id"));
    const std::string recordingArg = nj::getString(args, "recording");
    const std::string fileArg = nj::getString(args, "file");
    if (pathArg.empty() && recordingArg.empty() && fileArg.empty()) {
        return makeError("library-track-details requires \"path\", \"recording\", or \"file\"",
                         "invalid-request");
    }

    struct DetailBundle {
        Track track;
        MetadataBlob::FullMetadata fullMeta;
        std::vector<std::string> genres;
        std::string origin = "library";
        Json extensionInfo = Json::object();
        bool neverRadio = false;
        bool noLearn = false;
        int listenCount = 0;
        std::int64_t lastPlayedSecs = 0;
    };

    const auto buildBundleJson = [this](const DetailBundle &bundle) -> Json {
        std::unordered_set<std::string> neverSet;
        std::unordered_set<std::string> noLearnSet;
        const std::string bundlePathQ = bundle.track.path;
        if (bundle.neverRadio) neverSet.insert(bundlePathQ);
        if (bundle.noLearn) noLearnSet.insert(bundlePathQ);
        const std::unordered_map<std::string, std::string> prefs = m_core.corePreferencesForTracks({bundle.track});
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &neverSet;
        ctx.noLearnPaths = &noLearnSet;
        ctx.preferences = prefs.empty() ? nullptr : &prefs;

        Json tagsObj = Json::object();
        for (const auto &[k, vals] : bundle.fullMeta.tags) {
            Json arr = Json::array();
            for (const auto &v : vals) arr.push_back(v);
            tagsObj[k] = std::move(arr);
        }
        const std::string codec = !bundle.track.codec.empty()
            ? bundle.track.codec
            : bundle.fullMeta.codec;
        const int sampleRate = bundle.track.sampleRateHz > 0 ? bundle.track.sampleRateHz : bundle.fullMeta.sampleRateHz;
        const int bitrate = bundle.track.bitrateKbps > 0 ? bundle.track.bitrateKbps : bundle.fullMeta.bitrateKbps;
        const int bitDepth = bundle.track.bitDepth > 0 ? bundle.track.bitDepth : bundle.fullMeta.bitDepth;
        const int channels = bundle.track.channels > 0 ? bundle.track.channels : bundle.fullMeta.channels;
        const auto joinTag = [&](const char *key, const std::string &sep) -> std::string {
            const auto it = bundle.fullMeta.tags.find(key);
            if (it == bundle.fullMeta.tags.end()) return {};
            std::vector<std::string> list;
            list.reserve(static_cast<std::ptrdiff_t>(it->second.size()));
            for (const auto &v : it->second) list.push_back(v);
            return joinStrings(list, sep);
        };
        const std::string composer = joinTag("COMPOSER", "; ");
        const std::string comment = joinTag("COMMENT", "\n");
        const std::string genreJoined = joinStrings(bundle.genres, ", ");
        const std::string dateYear = extractFourDigitYear(bundle.track.date);
        const std::string yearStr = !dateYear.empty()
            ? dateYear
            : extractFourDigitYear(bundle.track.originalDate);
        const int yearVal = parseIntOr(yearStr, 0);
        const int playCount = std::max(bundle.track.playCount, bundle.listenCount);
        const double durationSec = static_cast<double>(bundle.track.durationMs) / 1000.0;
        const std::string publicPath = TrackJson::publicPath(bundle.track.path);
        const std::string titleDisplay = bundle.track.title.empty() && !publicPath.empty()
            ? (!bundle.track.filename.empty() ? bundle.track.filename : completeBaseName(publicPath))
            : bundle.track.title;

        Json trackObj = trackToJson(bundle.track, -1, &ctx);
        addTrackNavigation(trackObj, bundle.track);
        if (bundle.origin == "library" && !bundle.track.hasServiceSource())
            trackObj["local_library"] = true;
        if (!composer.empty()) trackObj["composer"] = composer;
        if (!genreJoined.empty()) trackObj["genre"] = genreJoined;
        if (!comment.empty()) trackObj["comment"] = comment;
        if (yearVal > 0) trackObj["year"] = yearVal;
        if (channels > 0) trackObj["channels"] = channels;
        if (bundle.track.fileSize > 0) trackObj["file_size"] = bundle.track.fileSize;
        trackObj["duration_sec"] = durationSec;
        trackObj["play_count"] = playCount;
        trackObj["date_added"] = bundle.track.fileMtime;
        trackObj["last_played"] = bundle.lastPlayedSecs;

        Json out{
            {"found", true},
            {"origin", bundle.origin},
            {"title", titleDisplay},
            {"artist", bundle.track.artistName},
            {"album", bundle.track.albumTitle},
            {"album_artist", bundle.track.albumArtistName},
            {"composer", composer},
            {"genre", genreJoined},
            {"date", bundle.track.date},
            {"year", yearVal},
            {"track_number", bundle.track.trackNumber},
            {"disc_number", bundle.track.discNumber},
            {"comment", comment},
            {"path", publicPath},
            {"file_size", bundle.track.fileSize},
            {"codec", codec},
            {"bitrate_kbps", bitrate},
            {"sample_rate_hz", sampleRate},
            {"bit_depth", bitDepth},
            {"channels", channels},
            {"duration_sec", durationSec},
            {"duration_ms", bundle.track.durationMs},
            {"play_count", playCount},
            {"date_added", bundle.track.fileMtime},
            {"last_played", bundle.lastPlayedSecs},
            {"track", trackObj},
            {"audio", Json{
                {"codec", codec},
                {"sample_rate_hz", sampleRate},
                {"bitrate_kbps", bitrate},
                {"bit_depth", bitDepth},
                {"channels", channels},
                {"duration_ms", bundle.track.durationMs},
                {"duration_sec", durationSec},
                {"file_size", bundle.track.fileSize},
                {"file_mtime", bundle.track.fileMtime},
            }},
            {"metadata", Json{
                {"tags", std::move(tagsObj)},
            }},
            {"genres", nj::toJsonStringArray(bundle.genres)},
            {"rating", Json{
                {"file_rating", bundle.track.rating0To100},
                {"effective_rating", bundle.track.effectiveRating0To100},
                {"has_user_rating", bundle.track.hasUserRating},
                {"user_rating",
                 (bundle.track.hasUserRating && bundle.track.effectiveRating0To100 >= 0)
                     ? bundle.track.effectiveRating0To100 : Rating::unset},
            }},
            {"flags", Json{
                {"never_radio", bundle.neverRadio},
                {"no_learn", bundle.noLearn},
            }},
        };
        if (const Json *pref = nj::findField(trackObj, "preference")) {
            out["preference"] = *pref;
        }
        if (bundle.extensionInfo.is_object() && !bundle.extensionInfo.empty()) {
            out["extension"] = bundle.extensionInfo;
        }
        return out;
    };

    const auto findQueueTrack = [this, &connArg](const std::string &needle) -> std::optional<Track> {
        if (needle.empty() || m_core.m_player == nullptr) return std::nullopt;
        const std::string needleStd = needle;
        const std::string connStd = connArg;
        const bool needleExt = isExtensionMedia(needleStd);
        const std::string cleanedNeedle = needleExt ? needle : cleanPath(needle);
        const std::string absNeedle = needleExt ? needle : absoluteFilePath(needle);
        const auto matches = [&](const Track &t) {
            if (t.path.empty()) return false;
            if (!connStd.empty() && t.extensionConnectionId != connStd) return false;
            if (t.path == needleStd) return true;
            if (!needleExt && !isExtensionMedia(t.path)) {
                const std::string tc = cleanPath(t.path);
                return tc == cleanedNeedle || tc == absNeedle;
            }
            return false;
        };
        const Track cur = m_core.m_player->currentTrack();
        if (matches(cur)) return cur;
        for (const Track &t : m_core.m_player->queue()) {
            if (matches(t)) return t;
        }
        return std::nullopt;
    };

    // The play history is read on the library reader's worker, because its table
    // can need rebuilding after a play. Details are sent without it if it fails.
    const auto sendWithPlays = [this, buildBundleJson](std::shared_ptr<muzaiten::native::AliveGuard> ctx,
                                   Track track, DetailBundle bundle, std::function<void(Json)> send) {
        ensureLibraryReader()->read(ctx->token(), 1,
            [track = std::move(track)](LibraryReader::Stores &stores) { return stores.trackPlays(track); },
            [ctx, buildBundleJson, bundle = std::move(bundle), send = std::move(send)](
                Async::Result<LibraryReader::Stores::TrackPlays> res) mutable {
                if (res.ok() && res.value) {
                    bundle.listenCount = res.value->count;
                    bundle.lastPlayedSecs = res.value->lastPlayedAtSecs;
                }
                send(buildBundleJson(bundle));
            });
    };

    const auto buildExtensionReply = [this, &sendWithPlays](const Track &extTrack) -> Json {
        DetailBundle bundle;
        bundle.origin = "extension";
        bundle.track = extTrack;
        std::string extId;
        if (const auto media = MediaRef::fromUri(extTrack.path)) {
            extId = media->extensionId;
        } else if (extTrack.extensionListing && !extTrack.extensionListing->ownerExtension.empty()) {
            extId = extTrack.extensionListing->ownerExtension;
        }
        std::string service;
        if (extTrack.extensionListing && !extTrack.extensionListing->service.empty()) {
            service = extTrack.extensionListing->service;
        } else {
            service = extId;
        }
        std::string provider;
        if (m_core.m_extensions != nullptr && !extId.empty()) {
            for (const auto &st : m_core.m_extensions->extensions()) {
                if (st.id == extId) {
                    provider = st.name;
                    break;
                }
            }
        }
        if (provider.empty()) {
            provider = !extTrack.sourceAttribution.empty() ? extTrack.sourceAttribution : extId;
        }
        Json extInfo{
            {"extension_id", extId},
            {"provider", provider},
            {"service", service},
        };
        if (!extTrack.extensionConnectionId.empty()) {
            extInfo["connection_id"] = extTrack.extensionConnectionId;
        }
        if (!extTrack.extensionListingId.empty()) {
            extInfo["listing_id"] = extTrack.extensionListingId;
        }
        if (!extTrack.sourceAttribution.empty()) {
            extInfo["source_attribution"] = extTrack.sourceAttribution;
        }
        if (!extTrack.isrc.empty()) {
            extInfo["isrc"] = extTrack.isrc;
        }
        bundle.extensionInfo = std::move(extInfo);
        const std::string bundlePathQ = bundle.track.path;
        bundle.neverRadio = m_core.trackFlag(bundlePathQ, "never_radio");
        bundle.noLearn = m_core.trackFlag(bundlePathQ, "no_learn");
        auto deferred = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!deferred) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(deferred));
        sendWithPlays(std::make_shared<muzaiten::native::AliveGuard>(), extTrack, std::move(bundle), [sharedReply](Json json) {
            if (*sharedReply) (*sharedReply)(std::move(json));
        });
        return Json::object();
    };

    Track resolved;
    bool fromLibrary = false;
    if (!recordingArg.empty()) {
        const auto tracks = m_core.portableTracks("recording", recordingArg);
        if (!tracks.empty()) {
            resolved = tracks.front();
            fromLibrary = true;
        } else {
            return makeError("Track not found", "not-found");
        }
    } else if (!fileArg.empty()) {
        const auto tracks = m_core.portableTracks("file", fileArg);
        if (!tracks.empty()) {
            resolved = tracks.front();
            fromLibrary = true;
        } else {
            return makeError("Track not found", "not-found");
        }
    } else {
        if (isExtensionMedia(pathArg)) {
            if (const auto queued = findQueueTrack(pathArg)) {
                return buildExtensionReply(*queued);
            }
            Json errObj = makeError(
                std::format("Extension track is unavailable: {}", pathArg),
                "track_unavailable");
            errObj["path"] = pathArg;
            return errObj;
        }

        const auto queued = findQueueTrack(pathArg);
        if (queued && (isExtensionMedia(queued->path) || queued->hasServiceSource())) {
            return buildExtensionReply(*queued);
        }

        const auto sources = m_core.radioSources();
        const std::string cleanedPath = cleanPath(pathArg);
        const std::string absPath = absoluteFilePath(pathArg);
        resolved = sources.trackForPath(absPath);
        if (resolved.path.empty() && cleanedPath != absPath) {
            resolved = sources.trackForPath(cleanedPath);
        }
        if (resolved.path.empty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(absPath);
            if (resolved.path.empty() && cleanedPath != absPath) {
                resolved = m_core.m_database->trackForPath(cleanedPath);
            }
        }
        if (!resolved.path.empty()) {
            fromLibrary = true;
        } else {
            // Ad-hoc local file probe outside library scan roots.
            const std::string probePath = absPath.empty() ? cleanedPath : absPath;
            const std::string probeName = fileName(probePath);
            const std::string displayName = probeName.empty() ? probePath : probeName;
            const std::string publicProbe = TrackJson::publicPath(probePath);
#ifdef __unix__
            const std::string nativePath = probePath;
            struct stat st {};
            if (::stat(nativePath.data(), &st) != 0) {
                const int err = errno;
                if (err == ENOENT || err == ENOTDIR) {
                    Json errObj = makeError(
                        std::format("Local file not found on disk: {}", displayName),
                        "file_missing");
                    errObj["path"] = publicProbe;
                    errObj["os_error"] = std::string(std::strerror(err));
                    return errObj;
                }
                if (err == EACCES || err == EPERM) {
                    Json errObj = makeError(
                        std::format("Cannot read local file (permission denied): {}", displayName),
                        "permission_denied");
                    errObj["path"] = publicProbe;
                    errObj["os_error"] = std::string(std::strerror(err));
                    return errObj;
                }
                Json errObj = makeError(
                    std::format("Cannot read audio metadata: {}", std::strerror(err)),
                    "unreadable_audio");
                errObj["path"] = publicProbe;
                errObj["os_error"] = std::string(std::strerror(err));
                return errObj;
            }
            if (S_ISDIR(st.st_mode)) {
                Json errObj = makeError(
                    std::format("Cannot read audio metadata: path is a directory ({})", displayName),
                    "unreadable_audio");
                errObj["path"] = publicProbe;
                return errObj;
            }
            const bool rootNoReadBits = (::geteuid() == 0)
                && ((st.st_mode & (S_IRUSR | S_IRGRP | S_IROTH)) == 0);
            if (rootNoReadBits || ::access(nativePath.data(), R_OK) != 0) {
                const int err = rootNoReadBits ? EACCES : errno;
                if (err == EACCES || err == EPERM) {
                    Json errObj = makeError(
                        std::format("Cannot read local file (permission denied): {}", displayName),
                        "permission_denied");
                    errObj["path"] = publicProbe;
                    errObj["os_error"] = std::string(std::strerror(err));
                    return errObj;
                }
                Json errObj = makeError(
                    std::format("Cannot read audio metadata: {}", std::strerror(err)),
                    "unreadable_audio");
                errObj["path"] = publicProbe;
                errObj["os_error"] = std::string(std::strerror(err));
                return errObj;
            }
            const int probeFd = ::open(nativePath.data(), O_RDONLY | O_CLOEXEC);
            if (probeFd < 0) {
                const int err = errno;
                if (err == EACCES || err == EPERM) {
                    Json errObj = makeError(
                        std::format("Cannot read local file (permission denied): {}", displayName),
                        "permission_denied");
                    errObj["path"] = publicProbe;
                    errObj["os_error"] = std::string(std::strerror(err));
                    return errObj;
                }
                if (err == ENOENT || err == ENOTDIR) {
                    Json errObj = makeError(
                        std::format("Local file not found on disk: {}", displayName),
                        "file_missing");
                    errObj["path"] = publicProbe;
                    errObj["os_error"] = std::string(std::strerror(err));
                    return errObj;
                }
                Json errObj = makeError(
                    std::format("Cannot read audio metadata: {}", std::strerror(err)),
                    "unreadable_audio");
                errObj["path"] = publicProbe;
                errObj["os_error"] = std::string(std::strerror(err));
                return errObj;
            }
            ::close(probeFd);
            const std::int64_t probedSize = static_cast<std::int64_t>(st.st_size);
#else
            if (!probeInfo.exists()) {
                Json errObj = makeError(
                    std::format("Local file not found on disk: {}", displayName),
                    "file_missing");
                errObj["path"] = publicProbe;
                return errObj;
            }
            if (probeInfo.isDir()) {
                Json errObj = makeError(
                    std::format("Cannot read audio metadata: path is a directory ({})", displayName),
                    "unreadable_audio");
                errObj["path"] = publicProbe;
                return errObj;
            }
            if (!probeInfo.isReadable()) {
                Json errObj = makeError(
                    std::format("Cannot read local file (permission denied): {}", displayName),
                    "permission_denied");
                errObj["path"] = publicProbe;
                return errObj;
            }
            const std::int64_t probedSize = probeInfo.size();
#endif
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return makeError("Deferred IPC reply is unavailable");
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            struct AdhocOutcome {
                DetailBundle bundle;
                std::string scanError;
            };
            ensureLibraryReader()->read(ctx->token(), 1,
                [probePath, probedSize, queued](LibraryReader::Stores &stores) -> AdhocOutcome {
                    AdhocOutcome outcome;
                    TagReader tagReader;
                    MetadataBlob::FullMetadata fullMeta;
                    Track probed = tagReader.read(probePath, &fullMeta);
                    if (!probed.scanError.empty()) {
                        outcome.scanError = probed.scanError;
                        return outcome;
                    }
                    if (probed.fileSize <= 0 && probedSize > 0) probed.fileSize = probedSize;
                    if (queued) {
                        if (probed.title.empty()) probed.title = queued->title;
                        if (probed.artistName.empty()) probed.artistName = queued->artistName;
                        if (probed.albumTitle.empty()) probed.albumTitle = queued->albumTitle;
                        if (probed.albumArtistName.empty()) probed.albumArtistName = queued->albumArtistName;
                        if (probed.date.empty()) probed.date = queued->date;
                        if (probed.durationMs <= 0 && queued->durationMs > 0) probed.durationMs = queued->durationMs;
                        if (probed.effectiveRating0To100 < 0 && queued->effectiveRating0To100 >= 0) {
                            probed.effectiveRating0To100 = queued->effectiveRating0To100;
                            probed.hasUserRating = queued->hasUserRating;
                        }
                    }
                    outcome.bundle.origin = "adhoc_local";
                    outcome.bundle.track = std::move(probed);
                    outcome.bundle.fullMeta = std::move(fullMeta);
                    for (const auto &g : GenreTags::fromMetadata(outcome.bundle.fullMeta)) {
                        outcome.bundle.genres.push_back(g);
                    }
                    if (outcome.bundle.genres.empty()) {
                        if (const auto it = outcome.bundle.fullMeta.tags.find("GENRE"); it != outcome.bundle.fullMeta.tags.end()) {
                            for (const auto &v : it->second) outcome.bundle.genres.push_back(v);
                        }
                    }
                    outcome.bundle.neverRadio = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NeverRadio);
                    outcome.bundle.noLearn = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NoLearn);
                    Track played = outcome.bundle.track;
                    if (queued) {
                        played.localFile = queued->localFile;
                        played.localCatalogue = queued->localCatalogue;
                    }
                    try {
                        const auto plays = stores.trackPlays(played);
                        outcome.bundle.listenCount = plays.count;
                        outcome.bundle.lastPlayedSecs = plays.lastPlayedAtSecs;
                    } catch (const AsyncStoreRejection &) {
                        // The file's own details stand without the history.
                    }
                    return outcome;
                },
                [ctx, sharedReply, buildBundleJson, publicProbe](Async::Result<AdhocOutcome> res) mutable {
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(
                            res.error.message.empty() ? "Track details failed" : res.error.message));
                        return;
                    }
                    if (!res.value->scanError.empty()) {
                        Json errObj = makeError(
                            std::format("Cannot read audio metadata: {}", res.value->scanError),
                            "unreadable_audio");
                        errObj["path"] = publicProbe;
                        (*sharedReply)(std::move(errObj));
                        return;
                    }
                    (*sharedReply)(buildBundleJson(res.value->bundle));
                });
            return Json::object();
        }
    }

    if (fromLibrary && (isExtensionMedia(resolved.path) || resolved.hasServiceSource())) {
        return buildExtensionReply(resolved);
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto sendBundle = [sharedReply, buildBundleJson](DetailBundle bundle) mutable {
        if (*sharedReply) {
            (*sharedReply)(buildBundleJson(bundle));
        }
    };

    auto *reader = ensureLibraryReader();
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    if (reader->readsLocalCatalogue() && resolved.localFile) {
        reader->localFileDetails(ctx->token(), resolved,
            [this, ctx, resolved, sharedReply, sendWithPlays](Async::Result<LibraryReader::LocalFileDetails> res) {
                DetailBundle bundle;
                bundle.origin = "library";
                bundle.track = resolved;
                if (res.ok() && res.value && *res.value) {
                    bundle.track = (*res.value)->first;
                    bundle.fullMeta = (*res.value)->second;
                    bundle.genres = GenreTags::fromMetadata(bundle.fullMeta);
                    // The order in which the older storage lists them.
                    std::ranges::sort(bundle.genres, {}, GenreTags::folded);
                }
                const std::string bundlePathQ = bundle.track.path;
                bundle.neverRadio = m_core.trackFlag(bundlePathQ, "never_radio");
                bundle.noLearn = m_core.trackFlag(bundlePathQ, "no_learn");
                sendWithPlays(ctx, resolved, std::move(bundle), [sharedReply](Json json) {
                    if (*sharedReply) (*sharedReply)(std::move(json));
                });
            });
        return Json::object();
    }

    reader->read(ctx->token(), 1,
        [resolved](LibraryReader::Stores &stores) -> DetailBundle {
            DetailBundle bundle;
            bundle.origin = "library";
            bundle.track = stores.library.trackForPath(resolved.path);
            if (bundle.track.path.empty()) bundle.track = resolved;
            stores.library.enrichTrackForStatus(bundle.track);
            bundle.fullMeta = stores.library.fullMetadata(bundle.track.path);
            bundle.genres = stores.library.genresForTrack(bundle.track.path);
            if (bundle.genres.empty()) {
                if (const auto it = bundle.fullMeta.tags.find("GENRE"); it != bundle.fullMeta.tags.end()) {
                    for (const auto &v : it->second) bundle.genres.push_back(v);
                }
            }
            bundle.neverRadio = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NeverRadio);
            bundle.noLearn = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NoLearn);
            const auto plays = stores.trackPlays(bundle.track);
            bundle.listenCount = plays.count;
            bundle.lastPlayedSecs = plays.lastPlayedAtSecs;
            return bundle;
        },
        [ctx, sendBundle = std::move(sendBundle), sharedReply](Async::Result<DetailBundle> res) mutable {
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? "Track details failed" : res.error.message));
                return;
            }
            sendBundle(std::move(*res.value));
        });
    return Json::object();
}

namespace {

// The library stores this time as SQLite's UTC text. Every other time in the
// protocol is a number of seconds, and 0 means never.
std::int64_t epochOfStoredTime(const std::string &text)
{
    std::istringstream in(text);
    std::chrono::sys_seconds time;
    in >> std::chrono::parse("%F %T", time);
    return in.fail() ? 0 : static_cast<std::int64_t>(time.time_since_epoch().count());
}

} // namespace

void RuntimeIpcV2::replyWithLibraryRoots(IpcServer::Reply reply)
{
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> Json {
            Json roots = Json::array();
            for (const ScanRoot &r : stores.library.scanRoots()) {
                int trackCount = 0;
                if (const auto fps = stores.library.trackFingerprints(r.path); fps.has_value()) {
                    for (const auto &[fpPath, fp] : *fps) {
                        if (!fp.missing) ++trackCount;
                    }
                }
                roots.push_back(Json{
                    {"id", r.id},
                    {"name", r.name},
                    {"path", r.path},
                    {"exists", pathIsDir(r.path)},
                    {"track_count", trackCount},
                    {"scan_enabled", r.scanEnabled},
                    {"library_enabled", r.libraryEnabled},
                    {"last_scanned_at", epochOfStoredTime(r.lastScannedAt)},
                    {"last_error", r.lastError},
                });
            }
            return roots;
        },
        [ctx, reply = std::move(reply)](Async::Result<Json> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty()
                    ? "Failed to list source directories" : res.error.message));
                return;
            }
            reply(Json{{"roots", *res.value}});
        });
}

Json RuntimeIpcV2::handleLibraryRootsList()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    replyWithLibraryRoots(std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryRootsAdd(const Json &args)
{
    if (m_core.m_database == nullptr) {
        return makeError("Library database is unavailable", "unavailable");
    }
    const int targetId = nj::getInt(args, "id", 0);
    const std::string cleaned = cleanDirPath(nj::getString(args, "path"));
    if (cleaned.empty() && targetId <= 0) {
        return makeError("library-roots-add requires a non-empty \"path\"",
                         "invalid-request");
    }
    const std::vector<ScanRoot> precheck = m_core.m_database->scanRoots();
    bool matchesExisting = false;
    for (const ScanRoot &r : precheck) {
        if (targetId > 0) {
            if (r.id == targetId) {
                matchesExisting = true;
                break;
            }
        } else if (!cleaned.empty() && cleanDirPath(r.path) == cleaned) {
            matchesExisting = true;
            break;
        }
    }
    if (!matchesExisting) {
        if (targetId > 0 || cleaned.empty()) {
            return makeError("Source directory not found", "not-found");
        }
        if (!pathIsDir(cleaned)) {
            return makeError(std::format("Directory does not exist: {}", cleaned),
                             "not-found");
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const std::string explicitName = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    const bool hasScanEnabled = nj::hasField(args, "scan_enabled");
    const bool hasLibraryEnabled = nj::hasField(args, "library_enabled");
    const bool scanEnabled = nj::getBool(args, "scan_enabled", true);
    const bool libraryEnabled = nj::getBool(args, "library_enabled", true);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.beginLibraryRootsUpdate([this, alive, targetId, cleaned, explicitName, hasScanEnabled, hasLibraryEnabled,
                                    scanEnabled, libraryEnabled, sharedReply]() mutable {
        if (!alive.alive()) return;
        const std::vector<ScanRoot> existing = m_core.m_database->scanRoots();
        ScanRoot target;
        bool found = false;
        for (const ScanRoot &r : existing) {
            if (targetId > 0) {
                if (r.id == targetId) {
                    target = r;
                    found = true;
                    break;
                }
            } else if (!cleaned.empty() && cleanDirPath(r.path) == cleaned) {
                target = r;
                found = true;
                break;
            }
        }
        if (!found) {
            if (targetId > 0) {
                m_core.endLibraryRootsUpdate(std::nullopt);
                if (*sharedReply) {
                    (*sharedReply)(makeError("Source directory not found",
                                             "not-found"));
                }
                return;
            }
            target.name = (!explicitName.empty()
                ? explicitName
                : (fileName(cleaned).empty() ? cleaned : fileName(cleaned)));
            target.path = cleaned;
            target.scanEnabled = scanEnabled;
            target.libraryEnabled = libraryEnabled;
        } else {
            if (!explicitName.empty()) target.name = explicitName;
            if (hasScanEnabled) target.scanEnabled = scanEnabled;
            if (hasLibraryEnabled) target.libraryEnabled = libraryEnabled;
        }
        if (!m_core.m_database->saveScanRoot(target)) {
            const std::string err = m_core.m_database->lastError();
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.empty() ? "Failed to save source directory" : err));
            return;
        }
        const std::vector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(std::vector<ScanRoot>(updated.begin(), updated.end()));
        notifyLibraryChanged();
        if (*sharedReply) {
            replyWithLibraryRoots(std::move(*sharedReply));
        }
    });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryRootsRemove(const Json &args)
{
    if (m_core.m_database == nullptr) {
        return makeError("Library database is unavailable", "unavailable");
    }
    const std::string cleaned = cleanDirPath(nj::getString(args, "path"));
    const int targetId = nj::getInt(args, "id", 0);
    if (cleaned.empty() && targetId <= 0) {
        return makeError("library-roots-remove requires \"path\" or \"id\"",
                         "invalid-request");
    }

    const std::vector<ScanRoot> existing = m_core.m_database->scanRoots();
    int foundId = 0;
    for (const ScanRoot &r : existing) {
        if ((targetId > 0 && r.id == targetId)
            || (!cleaned.empty() && cleanDirPath(r.path) == cleaned)) {
            foundId = r.id;
            break;
        }
    }
    if (foundId <= 0) {
        return makeError("Source directory not found", "not-found");
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.beginLibraryRootsUpdate([this, alive, foundId, sharedReply]() mutable {
        if (!alive.alive()) return;
        if (!m_core.m_database->removeScanRoot(foundId)) {
            const std::string err = m_core.m_database->lastError();
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.empty() ? "Failed to remove source directory" : err));
            return;
        }
        const std::vector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(std::vector<ScanRoot>(updated.begin(), updated.end()));
        notifyLibraryChanged();
        if (*sharedReply) {
            replyWithLibraryRoots(std::move(*sharedReply));
        }
    });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryLinkRootsList()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> Json {
            Json rootsArr = Json::array();
            const std::vector<LinkRoot> roots = stores.library.linkRoots();
            for (const LinkRoot &lr : roots) {
                const auto affected = stores.library.trackFingerprints(cleanDirPath(lr.sourcePrefix));
                rootsArr.push_back(Json{
                    {"id", lr.id},
                    {"name", lr.name},
                    {"source_prefix", lr.sourcePrefix},
                    {"target_prefix", lr.targetPrefix},
                    {"old_prefix", lr.sourcePrefix},
                    {"new_prefix", lr.targetPrefix},
                    {"priority", lr.priority},
                    {"readable", lr.readable},
                    {"writable", lr.writable},
                    {"enabled", lr.enabled},
                    {"target_exists", pathIsDir(lr.targetPrefix)},
                    {"affected_tracks", affected ? affected->size() : 0U},
                });
            }
            std::unordered_set<std::string> unlinkedSet;
            for (const ScanRoot &sr : stores.library.scanRoots()) {
                const std::string srPathQ = sr.path;
                if (!pathIsDir(srPathQ)) {
                    bool covered = false;
                    for (const LinkRoot &lr : roots) {
                        const std::string src = lr.sourcePrefix;
                        if (lr.enabled && !src.empty()
                            && (srPathQ == src || srPathQ.starts_with(src + '/'))) {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered) unlinkedSet.insert(srPathQ);
                }
            }
            for (const std::string &missingStd : stores.library.missingTrackPaths()) {
                const std::string missingPath = missingStd;
                const std::string parent = absoluteParentDir(missingPath);
                if (parent.empty() || pathIsDir(parent)) continue;
                bool covered = false;
                for (const LinkRoot &lr : roots) {
                    const std::string src = lr.sourcePrefix;
                    if (lr.enabled && !src.empty()
                        && (missingPath == src || missingPath.starts_with(src + '/'))) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) unlinkedSet.insert(parent);
            }
            std::vector<std::string> unlinkedList(unlinkedSet.begin(), unlinkedSet.end());
            std::sort(unlinkedList.begin(), unlinkedList.end(), [](const std::string &a, const std::string &b) {
                return muzaiten::native::toLowerAscii(a) < muzaiten::native::toLowerAscii(b);
            });
            return Json{
                {"link_roots", std::move(rootsArr)},
                {"unlinked_prefixes", nj::toJsonStringArray(unlinkedList)},
            };
        },
        [ctx, reply = std::move(reply)](Async::Result<Json> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty()
                    ? "Failed to list link roots" : res.error.message));
                return;
            }
            reply(*res.value);
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryLinkRootsApply(const Json &args)
{
    if (m_core.m_database == nullptr) {
        return makeError("Library database is unavailable", "unavailable");
    }
    const std::string oldRaw = nj::hasField(args, "old_prefix")
        ? nj::getString(args, "old_prefix")
        : nj::getString(args, "source_prefix");
    const std::string newRaw = nj::hasField(args, "new_prefix")
        ? nj::getString(args, "new_prefix")
        : nj::getString(args, "target_prefix");
    const bool remove = nj::getBool(args, "remove", false);

    const std::string oldPrefix = cleanDirPath(oldRaw);
    const std::string newPrefix = cleanDirPath(newRaw);
    if (oldPrefix.empty()) {
        return makeError("library-link-roots-apply requires a non-empty \"old_prefix\"",
                         "invalid-request");
    }
    if (!remove) {
        if (newPrefix.empty()) {
            return makeError("library-link-roots-apply requires a non-empty \"new_prefix\"",
                             "invalid-request");
        }
        if (!pathIsDir(newPrefix)) {
            return makeError(std::format("Target directory does not exist: {}", newPrefix),
                             "not-found");
        }
    }

    const std::vector<LinkRoot> existing = m_core.m_database->linkRoots();
    LinkRoot match;
    bool found = false;
    for (const LinkRoot &lr : existing) {
        if (cleanDirPath(lr.sourcePrefix) == oldPrefix) {
            match = lr;
            found = true;
            break;
        }
    }

    if (remove) {
        if (!found) {
            return makeError(std::format("Link root not found for prefix: {}", oldPrefix),
                             "not-found");
        }
        if (!m_core.m_database->removeLinkRoot(match.id)) {
            return makeError(m_core.m_database->lastError());
        }
        publishDomainEvent("library", {"link_roots"});
        return Json{
            {"updated_count", 0},
            {"removed", true},
            {"message", std::format("Removed link root for {}.", oldPrefix)},
        };
    }

    LinkRoot target = found ? match : LinkRoot{};
    target.name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    if (target.name.empty()) {
        target.name = found && !match.name.empty()
            ? match.name
            : (fileName(newPrefix).empty() ? newPrefix : fileName(newPrefix));
    }
    target.sourcePrefix = oldPrefix;
    target.targetPrefix = newPrefix;
    if (nj::hasField(args, "priority")) {
        target.priority = nj::getInt(args, "priority", 100);
    } else if (!found) {
        target.priority = 100 + static_cast<int>(existing.size()) * 10;
    }
    // A new link starts as LinkRoot declares it. An existing link keeps what the request leaves out.
    target.readable = nj::getBool(args, "readable", target.readable);
    // The permission to write into files belongs to the folder it was given for.
    if (found && cleanDirPath(match.targetPrefix) != newPrefix) target.writable = LinkRoot{}.writable;
    target.writable = nj::getBool(args, "writable", target.writable);
    target.enabled = nj::getBool(args, "enabled", target.enabled);

    if (!m_core.m_database->saveLinkRoot(target)) {
        return makeError(m_core.m_database->lastError());
    }

    int updatedCount = 0;
    if (const auto fps = m_core.m_database->trackFingerprints(oldPrefix); fps.has_value()) {
        updatedCount = static_cast<int>(fps->size());
    }
    publishDomainEvent("library", {"link_roots"});
    return Json{
        {"updated_count", updatedCount},
        {"old_prefix", oldPrefix},
        {"new_prefix", newPrefix},
        {"message",
         std::format("Linked {} to {} ({} library tracks matched).", oldPrefix, newPrefix, updatedCount)},
    };
}

Json RuntimeIpcV2::handleMpdSource(const Json &args)
{
    if (!m_core.m_state || !m_core.m_importService) return makeError("MPD import is unavailable");
    auto &settings = *m_core.m_state;
    auto &service = *m_core.m_importService;
    const std::string action = nj::getString(args, "action", "status");
    MpdImportRequest request;
    request.host = settings.setting("mpd.host", request.host);
    request.port = static_cast<std::uint16_t>(
        std::clamp(parseIntOr(settings.setting("mpd.port", "6600"), 6600), 0, 65535));
    request.musicDirectory = settings.setting("mpd.musicDirectory");
    request.configPath = settings.setting("mpd.configPath");
    if (action == "settings" || action == "import") {
        const Json *host = nj::findField(args, "host");
        const Json *directory = nj::findField(args, "music_directory");
        const Json *password = nj::findField(args, "password");
        const int port = nj::hasField(args, "port") ? nj::getInt(args, "port", -1) : request.port;
        if ((host != nullptr && (!host->is_string() || muzaiten::native::trimUnicode(nj::getStringOr(*host)).empty()))
            || (directory != nullptr && !directory->is_string()) || port <= 0 || port > 65535
            || (password != nullptr && (!password->is_string() || nj::getStringOr(*password).contains('\0')
                || nj::getStringOr(*password).contains('\n') || nj::getStringOr(*password).contains('\r')))) {
            return makeError("Enter a host, a port from 1 to 65535, and a valid music directory and password",
                             "invalid-request");
        }
        request.host = muzaiten::native::trimUnicode((host ? nj::getStringOr(*host, request.host) : request.host));
        request.port = static_cast<std::uint16_t>(port);
        request.musicDirectory = muzaiten::native::trimUnicode((directory ? nj::getStringOr(*directory, request.musicDirectory) : request.musicDirectory));
        request.password = password ? nj::getStringOr(*password) : settings.setting("mpd.password");
        if (action == "import" && (service.mpdRunning() || request.musicDirectory.empty())) {
            return makeError(service.mpdRunning() ? "MPD import is already running"
                : "Set the MPD music directory before importing", "mpd-unavailable");
        }
        if (host != nullptr) settings.setSetting("mpd.host", request.host);
        if (nj::hasField(args, "port")) settings.setSetting("mpd.port", std::to_string(port));
        if (directory != nullptr) settings.setSetting("mpd.musicDirectory", request.musicDirectory);
        if (password != nullptr) settings.setSetting("mpd.password", request.password);
        if (action == "import") service.importMpd(request);
    } else if (action == "cancel") {
        service.cancelMpd();
    } else if (action != "status") {
        return makeError("Choose status, settings, import, or cancel", "invalid-request");
    }
    return Json{
        {"host", request.host}, {"port", request.port},
        {"music_directory", request.musicDirectory},
        {"password_set", !settings.setting("mpd.password").empty()},
        {"running", service.mpdRunning()}, {"message", m_mpdNotice},
    };
}

Json RuntimeIpcV2::handleRemoveMissing()
{
    if (m_core.m_selectedHistory) {
        return makeError("Rescan Core library sources to refresh missing files",
                         "rescan-required");
    }
    if (!m_core.m_database || !m_core.m_playlistDb) {
        return makeError("The library is unavailable");
    }
    const auto removed = m_core.m_database->removeMissingTracks(m_core.m_database->missingTrackPaths());
    if (!removed) return makeError(m_core.m_database->lastError());
    if (!removed->empty()) {
        if (m_core.m_playlistDb->markItemsMissing(*removed) < 0) {
            return makeError(m_core.m_playlistDb->lastError());
        }
        const std::unordered_set<std::string> paths(removed->cbegin(), removed->cend());
        std::vector<int> rows;
        const auto &queue = m_core.m_player->queue();
        for (std::size_t row = 0; row < queue.size(); ++row) {
            if (paths.contains(queue.at(row).path)) rows.push_back(static_cast<int>(row));
        }
        if (!rows.empty()) m_core.m_player->removeRows(rows);
        publishDomainEvent("library", {"missing_tracks"});
        notifyPlaylistsChanged();
    }
    return Json{{"removed", static_cast<int>(removed->size())}};
}

Json RuntimeIpcV2::handleLibraryScanConfig(const Json &args)
{
    if (!m_core.m_state) return makeError("Runtime settings are unavailable");
    const Json *profile = nj::findField(args, "power");
    const Json *placeholders = nj::findField(args, "show_placeholders");
    const Json *excludedDirs = nj::findField(args, "excluded_directories");
    const Json *resetExcluded = nj::findField(args, "reset_excluded_directories");
    if (profile != nullptr && (!profile->is_string()
        || (nj::getStringOr(*profile) != "background"
            && nj::getStringOr(*profile) != "balanced"
            && nj::getStringOr(*profile) != "turbo"))) {
        return makeError("Choose Background, Balanced, or Turbo", "invalid-request");
    }
    if (placeholders != nullptr && !placeholders->is_boolean()) {
        return makeError("show_placeholders must be a boolean", "invalid-request");
    }
    if (resetExcluded != nullptr && !resetExcluded->is_boolean()) {
        return makeError("reset_excluded_directories must be a boolean", "invalid-request");
    }
    std::vector<std::string> parsedExcluded;
    if (excludedDirs != nullptr) {
        if (!excludedDirs->is_array()) {
            return makeError("excluded_directories must be an array of strings", "invalid-request");
        }
        parsedExcluded.reserve(excludedDirs->size());
        for (const Json &entry : *excludedDirs) {
            if (!entry.is_string()) {
                return makeError("excluded_directories entries must be strings", "invalid-request");
            }
            parsedExcluded.push_back(entry.get<std::string>());
        }
    }
    const std::string profileKey = "scan.profile";
    const std::string guessedKey = "scan.guessedPlaceholders";
    const bool doResetExcluded = resetExcluded != nullptr && resetExcluded->get<bool>();
    const bool exclusionsUpdated = doResetExcluded || excludedDirs != nullptr;
    const bool guessedChanged = placeholders != nullptr
        && placeholders->get<bool>() != (m_core.m_state->setting(guessedKey, "0") == "1");
    if (profile != nullptr) m_core.m_state->setSetting(profileKey, nj::getStringOr(*profile));
    if (placeholders != nullptr) m_core.m_state->setSetting(guessedKey, placeholders->get<bool>() ? "1" : "0");
    if (doResetExcluded) {
        ScanService::resetExcludedDirectories(*m_core.m_state, m_core.m_database.get());
    } else if (excludedDirs != nullptr) {
        ScanService::saveExcludedDirectories(*m_core.m_state, parsedExcluded, m_core.m_database.get());
    }
    const Json config{
        {"power", m_core.m_state->setting(profileKey, "balanced")},
        {"show_placeholders", m_core.m_state->setting(guessedKey, "0") == "1"},
        {"excluded_directories", ScanService::excludedDirectoriesJson(*m_core.m_state)},
    };
    if (profile != nullptr || placeholders != nullptr || exclusionsUpdated) {
        publishDomainEvent("library", {"scan_config"},
                           Json{{"scan_config", config}});
    }
    if (exclusionsUpdated || guessedChanged) {
        flushLibraryChanged();
    }
    return config;
}

Json RuntimeIpcV2::handleLibraryScanStart(const Json &args)
{
    if (m_core.m_scanService == nullptr) {
        return makeError("Scan service is unavailable");
    }
    const std::string root = muzaiten::native::trimUnicode(nj::getString(args, "root"));
    const int rootId = nj::getInt(args, "root_id", 0);
    const bool force = nj::getBool(args, "force", false);
    if (m_core.m_scanService->scanning()) {
        return Json{
            {"started", false},
            {"running", m_core.m_scanService->running()},
            {"scanning", m_core.m_scanService->scanning()},
            {"root", root.empty() ? std::string{} : cleanPath(root)},
            {"root_id", rootId},
            {"message", "A scan is already running."},
        };
    }
    std::string cleanRoot;
    bool hasEnabledRoots = true;
    if (!root.empty()) {
        cleanRoot = cleanPath(root);
        m_core.m_scanService->startScan(cleanRoot, rootId);
    } else {
        if (m_core.m_database != nullptr) {
            hasEnabledRoots = false;
            const std::vector<ScanRoot> roots = m_core.m_database->scanRoots();
            for (const ScanRoot &r : roots) {
                if (r.scanEnabled) {
                    hasEnabledRoots = true;
                    break;
                }
            }
        }
        if (hasEnabledRoots) {
            m_core.m_scanService->scanEnabledSourceDirectories(force);
        }
    }
    const bool running = m_core.m_scanService->running();
    const bool scanning = m_core.m_scanService->scanning();
    const bool started = !cleanRoot.empty()
        ? (running || scanning)
        : (hasEnabledRoots && (running || scanning));
    std::string msg;
    if (!cleanRoot.empty()) {
        msg = started
            ? std::format("Started scan of {}.", cleanRoot)
            : std::format("Could not start scan of {}.", cleanRoot);
    } else if (!hasEnabledRoots) {
        msg = "No scan-enabled source directories.";
    } else if (!started) {
        msg = "No scan started for enabled source directories.";
    } else {
        msg = "Started scan of enabled source directories.";
    }
    return Json{
        {"started", started},
        {"running", running},
        {"scanning", scanning},
        {"root", cleanRoot},
        {"root_id", rootId},
        {"message", msg},
    };
}

Json RuntimeIpcV2::handleLibraryScanStatus()
{
    const bool running = m_core.m_scanService != nullptr && m_core.m_scanService->running();
    const bool scanning = m_core.m_scanService != nullptr && m_core.m_scanService->scanning();
    const bool idle = m_core.m_scanService == nullptr || m_core.m_scanService->idle();
    const Json jobs = m_core.ipcActiveJobsJson();
    Json out{
        {"running", running},
        {"scanning", scanning},
        {"idle", idle},
        {"scan_pending_fill_count", nj::getValue(jobs, "scan_pending_fill_count")},
        {"scan_fill_paused", nj::getValue(jobs, "scan_fill_paused")},
        {"scan_settling", nj::getValue(jobs, "scan_settling")},
        {"active_jobs", jobs},
        {"revision", static_cast<std::int64_t>(m_libraryRevision)},
    };
    if (m_lastScanProgress) {
        out["progress"] = Json{
            {"enumerated", m_lastScanProgress->enumerated},
            {"total", m_lastScanProgress->total},
            {"processed", m_lastScanProgress->processed},
            {"remaining", m_lastScanProgress->remaining},
            {"phase", m_lastScanProgress->phase},
            {"background", m_lastScanProgress->background},
        };
    } else {
        out["progress"] = nullptr;
    }
    if (m_lastScanOutcome) {
        out["last_outcome"] = Json{
            {"enumerated", m_lastScanOutcome->enumerated},
            {"indexed", m_lastScanOutcome->indexed},
            {"skipped", m_lastScanOutcome->skipped},
            {"canceled", m_lastScanOutcome->canceled},
            {"background", m_lastScanOutcome->background},
            {"error", m_lastScanOutcome->error},
        };
    } else {
        out["last_outcome"] = nullptr;
    }
    return out;
}

Json RuntimeIpcV2::handleLibraryScanCancel()
{
    if (m_core.m_scanService == nullptr) {
        return makeError("Scan service is unavailable");
    }
    m_core.m_scanService->cancel();
    return Json{
        {"canceled", true},
        {"running", m_core.m_scanService->running()},
        {"active_jobs", m_core.ipcActiveJobsJson()},
    };
}

Json RuntimeIpcV2::handleLibraryScanResume()
{
    if (m_core.m_scanService == nullptr) {
        return makeError("Scan service is unavailable");
    }
    m_core.m_scanService->resumeFill();
    return Json{
        {"running", m_core.m_scanService->running()},
        {"active_jobs", m_core.ipcActiveJobsJson()},
    };
}

Json RuntimeIpcV2::handleLibraryScanDiscard()
{
    if (m_core.m_scanService == nullptr) {
        return makeError("Scan service is unavailable");
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        // Direct non-IPC call fallback (e.g. unit test calling dispatch directly).
        auto syncResult = std::make_shared<std::optional<Json>>();
        const auto alive = m_alive.token();
        m_core.m_scanService->discardPendingFill([this, alive, syncResult](bool ok, const std::string &error) {
            if (!alive.alive()) return;
            *syncResult = ok
                ? Json{{"active_jobs", m_core.ipcActiveJobsJson()}}
                : makeError(error.empty() ? "Could not discard pending metadata fill" : error);
        });
        return syncResult->value_or(Json{{"active_jobs", m_core.ipcActiveJobsJson()}});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.m_scanService->discardPendingFill([this, alive, sharedReply](bool ok, const std::string &error) {
        if (!alive.alive() || !*sharedReply) return;
        if (!ok) {
            (*sharedReply)(makeError(error.empty() ? "Could not discard pending metadata fill" : error));
            return;
        }
        (*sharedReply)(Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    });
    return Json::object();
}

// ============================================================================
// 2. 98k Search
// ============================================================================

Json RuntimeIpcV2::handleSearchQuery(const Json &args, bool legacyShape)
{
    const std::string query = muzaiten::native::trimUnicode(nj::getString(args, "query"));
    if (query.empty()) {
        return makeError("search needs a non-empty \"query\"", "invalid-request");
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    PendingSearchRequest req;
    req.queryId = nj::hasField(args, "query_id")
        ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "query_id", 0)))
        : m_nextSearchQueryId++;
    if (req.queryId == 0) req.queryId = m_nextSearchQueryId++;
    req.query = query;
    req.fuzzy = nj::getBool(args, "fuzzy", false);
    req.offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    req.limit = legacyShape
        ? parseClampedInt(args, "limit", 50, 1, 500)
        : parseClampedInt(args, "limit", kDefaultSearchLimit, 0, kMaxCollectionLimit);
    req.includeSpans = !legacyShape && nj::getBool(args, "include_spans", true);
    req.legacyShape = legacyShape;
    const auto *request = m_core.m_ipc->currentRequest();
    req.ordered = !request || !request->hasRequestId;
    req.reply = std::move(reply);

    dispatchOrQueueSearch(std::move(req));
    return Json::object();
}

void RuntimeIpcV2::dispatchOrQueueSearch(PendingSearchRequest req)
{
    (void)ensureSearchWorker();
    if (m_searchState == SearchIndexState::Cold || m_searchState == SearchIndexState::Loading) {
        m_pendingSearchQueries.push_back(std::move(req));
        return;
    }
    executeSearchRequest(std::move(req));
}

void RuntimeIpcV2::flushPendingSearchRequests()
{
    auto pending = std::exchange(m_pendingSearchQueries, {});
    for (auto &req : pending) {
        executeSearchRequest(std::move(req));
    }
}

void RuntimeIpcV2::executeSearchRequest(PendingSearchRequest req)
{
    if (m_shuttingDown || m_searchWorker == nullptr) {
        if (req.reply) req.reply(makeError("Search worker is unavailable"));
        return;
    }
    scheduleIdleMemoryTrim();
    const auto submitStart = std::chrono::steady_clock::now();
    const std::uint64_t queryId = req.queryId;
    const std::string query = req.query;
    const bool fuzzy = req.fuzzy;
    auto page = std::make_shared<SearchReplyPage>();
    auto corePath = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};

    // Runs on the search worker, so it reads only its captures. Everything that
    // depends on runtime state is added by the reply callback below.
    auto project = [page, corePath = std::move(corePath), fuzzy, ordered = req.ordered, offset = req.offset, limit = req.limit,
                    includeSpans = req.includeSpans && !req.legacyShape](
                       Search::DetailedQueryResult &res, const Search::SearchQuery &parsed) {
        const auto stepStart = std::chrono::steady_clock::now();
        if (!page->prepared) {
            page->prepared = true;
            page->total = static_cast<int>(res.results.size());
            const auto [start, end] = computeCollectionSlice(page->total, offset, limit);
            page->start = start;
            page->end = end;
            page->tracks.reserve(static_cast<std::size_t>(end - start));
            page->rows.reserve(static_cast<std::size_t>(end - start));
            page->scores.reserve(static_cast<std::size_t>(end - start));
            for (int i = start; i < end; ++i) {
                const auto &scored = res.results.at(static_cast<std::size_t>(i));
                page->tracks.push_back(Search::trackFromRecord(scored.rec));
                page->scores.push_back(scored.score);
            }
            res.results = std::vector<Search::ScoredResult>();
            if (corePath) page->preferences = AppCore::corePreferencesFrom(*corePath, page->tracks);
        }

        TrackJsonContext ctx;
        ctx.preferences = page->preferences.empty() ? nullptr : &page->preferences;
        constexpr std::size_t kRowsPerStep = 16;
        const std::size_t stop = ordered ? page->tracks.size()
                                         : std::min(page->tracks.size(), page->rows.size() + kRowsPerStep);
        while (page->rows.size() < stop) {
            const Track &track = page->tracks[page->rows.size()];
            SearchReplyPage::Row row;
            row.service = track.hasServiceSource() || isExtensionMedia(track.path);
            if (!row.service) row.track = trackToJson(track, -1, &ctx);
            if (includeSpans) row.spans = computeResultSpans(track, parsed, fuzzy);
            page->rows.push_back(std::move(row));
        }
        page->buildUs += std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - stepStart).count();
        return page->rows.size() == page->tracks.size();
    };

    m_searchWorker->submitDetailedQuery(
        queryId, query, fuzzy, m_alive.token(),
        [this, req = std::move(req), submitStart, page](Search::DetailedQueryResult res) mutable {
            if (!req.reply) return;
            const auto assembleStart = std::chrono::steady_clock::now();
            TrackJsonContext ctx;
            ctx.radioPickPaths = &m_core.m_radioPickPaths;
            ctx.preferences = page->preferences.empty() ? nullptr : &page->preferences;
            ctx.generatedOccurrenceIds = m_core.m_queueSession ? &m_core.m_queueSession->generatedOccurrenceIds() : nullptr;
            ctx.core = &m_core;

            Json resultsArr = Json::array();
            for (std::size_t i = 0; i < page->rows.size(); ++i) {
                SearchReplyPage::Row &row = page->rows[i];
                const Track &track = page->tracks[i];
                if (row.service) {
                    // Service rows resolve artwork hints held by the runtime.
                    row.track = trackToJson(track, -1, &ctx);
                } else if (m_core.m_radioPickPaths.contains(track.path)) {
                    row.track["is_radio_pick"] = true;
                    row.track["is_generated"] = true;
                }
                if (req.legacyShape) {
                    resultsArr.push_back(std::move(row.track));
                    continue;
                }
                Json entry = Json::object();
                entry["score"] = page->scores[i];
                entry["track"] = std::move(row.track);
                if (req.includeSpans) entry["spans"] = std::move(row.spans);
                resultsArr.push_back(std::move(entry));
            }
            if (req.legacyShape) {
                req.reply(Json{{"results", std::move(resultsArr)}});
                return;
            }

            const auto assembleEnd = std::chrono::steady_clock::now();
            const std::int64_t spansUs = page->buildUs
                + std::chrono::duration_cast<std::chrono::microseconds>(assembleEnd - assembleStart).count();
            const std::int64_t totalUs = std::chrono::duration_cast<std::chrono::microseconds>(assembleEnd - submitStart).count();

            req.reply(Json{
                {"query_id", static_cast<std::int64_t>(req.queryId)},
                {"index_state", searchIndexStateName()},
                {"indexed_tracks", res.indexedTracks},
                {"total_matches", res.totalMatches},
                {"hidden_matches", res.hiddenMatches},
                {"offset", page->start},
                {"limit", req.limit},
                {"has_more", page->end < page->total},
                {"timing_us", Json{
                    {"parse_us", res.parseUs},
                    {"match_us", res.matchUs},
                    {"spans_us", spansUs},
                    {"total_us", totalUs},
                    {"narrowing_cache_hit", res.narrowingCacheHit},
                }},
                {"results", std::move(resultsArr)},
            });
        },
        std::move(project));
}

Json RuntimeIpcV2::handleSearchStatus()
{
    (void)ensureSearchWorker();
    return Json{
        {"index_state", searchIndexStateName()},
        {"indexed_tracks", m_indexedTracks},
        {"last_error", m_searchLastError},
    };
}

Json RuntimeIpcV2::handleSearchRebuild()
{
    auto *worker = ensureSearchWorker();
    m_searchState = m_indexedTracks > 0 ? SearchIndexState::Refreshing : SearchIndexState::Loading;
    worker->post([worker]() { worker->rebuildIndex(); });
    return Json{
        {"rebuilding", true},
        {"index_state", searchIndexStateName()},
        {"indexed_tracks", m_indexedTracks},
    };
}

// ============================================================================
// 3. Artwork
// ============================================================================


Json RuntimeIpcV2::handleFilesRoots()
{
    Json libraryRoots = Json::array();
    Json linkRoots = Json::array();
    if (m_core.m_database != nullptr) {
        for (const ScanRoot &r : m_core.m_database->scanRoots()) {
            libraryRoots.push_back(Json{
                {"id", r.id},
                {"name", r.name},
                {"path", r.path},
                {"scan_enabled", r.scanEnabled},
                {"library_enabled", r.libraryEnabled},
            });
        }
        for (const LinkRoot &lr : m_core.m_database->linkRoots()) {
            linkRoots.push_back(Json{
                {"id", lr.id},
                {"name", lr.name},
                {"source_prefix", lr.sourcePrefix},
                {"target_prefix", lr.targetPrefix},
                {"priority", lr.priority},
                {"readable", lr.readable},
                {"writable", lr.writable},
                {"enabled", lr.enabled},
            });
        }
    }
    return Json{
        {"library_roots", std::move(libraryRoots)},
        {"link_roots", std::move(linkRoots)},
        {"home_dir", homeDir()},
    };
}

Json RuntimeIpcV2::handleFilesList(const Json &args)
{
    const std::string modeRaw = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "mode")));
    FilesListingRequest request;
    request.mode = modeRaw.empty() ? "library" : modeRaw;
    if (request.mode != "library" && request.mode != "system") {
        return makeError("files-list \"mode\" must be library or system", "invalid-request");
    }
    const bool system = request.mode == "system";
    request.directory = nj::getString(args, "directory");
    if (!request.directory.empty()) request.directory = cleanPath(request.directory);
    if (system && request.directory.empty()) request.directory = homeDir();
    request.sortKey = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "sort")));
    request.descending = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "dir"))) == "desc";
    request.showUnsupported = nj::getBool(args, "show_unsupported", false);
    FilesPage page;
    page.offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    page.limit = parseClampedInt(args, "limit", kDefaultListLimit, 0, kMaxCollectionLimit);
    page.pageEntries = nj::getBool(args, "page_entries", false);

    const std::string basis = nj::getString(args, "basis");
    if (!basis.empty()) {
        const FilesListingPtr *held = m_filesListings.object(request.cacheKey());
        if (held != nullptr && (*held)->key == basis) {
            scheduleIdleMemoryTrim();
            return filesPageReply(request, **held, page);
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    FilesListingDone answer = [this, request, page, ifKey = nj::getString(args, "if_key"), reply = std::move(reply)](
                                  const FilesListingPtr &listing, const std::string &error) {
        if (!listing) {
            reply(makeError(error));
            return;
        }
        if (listing->missing) {
            reply(makeError("Directory does not exist", "not-found"));
            return;
        }
        if (listing->unreadable) {
            reply(makeError("Directory cannot be read", "unreadable"));
            return;
        }
        // Only entry pages carry the key that a later request can name.
        if (page.pageEntries) {
            m_filesListings.insert(request.cacheKey(), listing, listing->approximateBytes);
        }
        if (page.offset == 0 && !ifKey.empty() && ifKey == listing->key) {
            reply(Json{
                {"mode", request.mode},
                {"directory", request.directory},
                {"listing_key", listing->key},
                {"unchanged", true},
            });
            return;
        }
        reply(filesPageReply(request, *listing, page));
    };
    if (system) listSystemFiles(request, std::move(answer));
    else listLibraryFiles(request, page.pageEntries, std::move(answer));
    return Json::object();
}

void RuntimeIpcV2::listSystemFiles(const FilesListingRequest &request, FilesListingDone done)
{
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->recordedDirectory(ctx->token(), 1, request.directory, /*includeRows=*/true,
        [this, ctx, request, done = std::move(done)](Async::Result<LibraryReader::DirectoryCatalogue> result) {
            // A listing without catalogue data is still useful, so a failed read
            // only leaves membership unknown.
            const bool known = result.ok() && result.value.has_value();
            LibraryReader::DirectoryCatalogue catalogue;
            if (known) catalogue = std::move(*result.value);
            if (m_shuttingDown) {
                done(nullptr, "The runtime is shutting down");
                return;
            }
            if (!m_storageWorker) {
                m_storageWorker = std::make_unique<StorageWorker<FilesListingPtr>>(*m_loop);
            }
            const auto held = std::make_shared<const LibraryReader::DirectoryCatalogue>(std::move(catalogue));
            const auto answerWithoutStorage = [this, request, held](const FilesListingDone &answer) {
                if (held->rows.tracks.empty() && held->rows.directories.empty()) {
                    FilesListing none;
                    none.unreadable = true;
                    answer(std::make_shared<const FilesListing>(std::move(none)), {});
                    return;
                }
                if (!m_catalogueWorker) {
                    m_catalogueWorker = std::make_unique<StorageWorker<FilesListingPtr>>(*m_loop);
                }
                const bool accepted = m_catalogueWorker->submit(
                    [request, held] { return listFilesInCatalogue(request, *held, /*offline=*/true); },
                    [answer](FilesListingPtr listing) {
                        const bool failed = listing == nullptr;
                        answer(std::move(listing), failed ? "Directory listing failed" : "");
                    });
                if (!accepted) answer(nullptr, "Directory listing failed");
            };
            if (!m_storageWorker->responsive()) {
                answerWithoutStorage(done);
                return;
            }
            // Storage can stop answering after a request was accepted, for that
            // request and for those behind it. Whichever comes first, the disk or
            // the deadline, answers; the other finds the answer taken.
            struct Pending {
                FilesListingDone done;
                muzaiten::native::NativeTimer deadline;
            };
            const auto pending = std::make_shared<Pending>(done, muzaiten::native::NativeTimer(*m_loop));
            const bool accepted = m_storageWorker->submit(
                [request, known, held] { return listFilesOnDisk(request, *held, known); },
                [pending](FilesListingPtr listing) {
                    pending->deadline.stop();
                    const auto answer = std::exchange(pending->done, nullptr);
                    if (!answer) return;
                    const bool failed = listing == nullptr;
                    answer(std::move(listing), failed ? "Directory listing failed" : "");
                });
            if (!accepted) {
                done(nullptr, "Directory listing failed");
                return;
            }
            pending->deadline.setSingleShot(true);
            pending->deadline.onTimeout([waiting = std::weak_ptr(pending), answerWithoutStorage] {
                const auto expired = waiting.lock();
                if (!expired) return;
                if (const auto answer = std::exchange(expired->done, nullptr)) answerWithoutStorage(answer);
            });
            pending->deadline.start(static_cast<int>(std::chrono::milliseconds(m_storageWorker->kStallLimit).count()));
        });
}

void RuntimeIpcV2::listLibraryFiles(const FilesListingRequest &request, bool countChildren, FilesListingDone done)
{
    auto list = [this, request, done = std::move(done)](LibraryReader::DirectoryCatalogue catalogue) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->localDirectory(ctx->token(), 1, request.directory,
            [this, ctx, request, done, catalogue = std::move(catalogue)](
                Async::Result<LibraryReader::DirectoryRows> result) mutable {
                if (!result.ok() || !result.value) {
                    done(nullptr, result.error.message.empty() ? "Directory listing failed" : result.error.message);
                    return;
                }
                catalogue.rows = std::move(*result.value);
                muzaiten::native::ThreadPool::global().submitTo(*m_loop, m_alive.token(),
                    [request, catalogue = std::move(catalogue)]() mutable {
                        return listFilesInCatalogue(request, std::move(catalogue), /*offline=*/false);
                    },
                    [done](FilesListingPtr listing) { done(std::move(listing), {}); });
            });
    };
    if (!countChildren || request.directory.empty()) {
        list({});
        return;
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->recordedDirectory(ctx->token(), 1, request.directory, /*includeRows=*/false,
        [ctx, list = std::move(list)](Async::Result<LibraryReader::DirectoryCatalogue> result) {
            LibraryReader::DirectoryCatalogue catalogue;
            if (result.ok() && result.value) catalogue = std::move(*result.value);
            list(std::move(catalogue));
        });
}

Json RuntimeIpcV2::filesPageReply(const FilesListingRequest &request, const FilesListing &listing,
                                  const FilesPage &page) const
{
    const std::string parent = request.directory.empty() || request.directory == "/"
        ? std::string{} : absoluteParentDir(request.directory);
    const auto directoryJson = [](const FilesListing::Directory &directory) {
        return Json{{"name", directory.name}, {"path", directory.path}};
    };
    const auto otherJson = [](const FilesListing::OtherFile &file) {
        return Json{{"name", file.name}, {"path", file.path}, {"size", file.size}};
    };
    // Reads preferences once for the page; each read opens the Core store.
    const auto preferencesFor = [&](std::size_t first, std::size_t last) {
        std::vector<Track> tracks;
        tracks.reserve(last - first);
        for (std::size_t i = first; i < last; ++i) tracks.push_back(listing.tracks[i].track);
        return tracks.empty() ? std::unordered_map<std::string, std::string>{}
                              : m_core.corePreferencesForTracks(tracks);
    };
    const auto trackJson = [&](const FilesListing::Row &row,
                               const std::unordered_map<std::string, std::string> &preferences) {
        Json json = serializeTrack(row.track, -1, preferences);
        if (listing.catalogueKnown) json["in_library"] = row.inLibrary;
        if (row.track.fileSize > 0) json["file_size"] = row.track.fileSize;
        return json;
    };

    if (!page.pageEntries) {
        const int total = static_cast<int>(listing.tracks.size());
        const auto [start, end] = computeCollectionSlice(total, page.offset, page.limit);
        const auto first = static_cast<std::size_t>(start);
        const auto last = static_cast<std::size_t>(end);
        const auto preferences = preferencesFor(first, last);
        Json directories = Json::array();
        for (const auto &directory : listing.directories) directories.push_back(directoryJson(directory));
        Json otherFiles = Json::array();
        for (const auto &file : listing.otherFiles) otherFiles.push_back(otherJson(file));
        Json tracks = Json::array();
        for (std::size_t i = first; i < last; ++i) tracks.push_back(trackJson(listing.tracks[i], preferences));
        Json json{
            {"mode", request.mode},
            {"directory", request.directory},
            {"parent_directory", parent},
            {"root_directories", nj::toJsonStringArray(listing.rootDirectories)},
            {"directories", std::move(directories)},
            {"total_count", total},
            {"offset", start},
            {"limit", page.limit},
            {"has_more", end < total},
            {"tracks", std::move(tracks)},
            {"unsupported_files", std::move(otherFiles)},
        };
        if (listing.offline) json["offline"] = true;
        return json;
    }

    // An entry page counts directories, sidecars and tracks against one cursor.
    // The track-only contract returns complete auxiliary arrays on every call.
    const std::size_t directoryCount = listing.directories.size();
    const std::size_t trackStart = directoryCount + listing.otherFiles.size();
    const std::size_t total = trackStart + listing.tracks.size();
    const auto offset = static_cast<std::size_t>(page.offset);
    if (total > static_cast<std::size_t>(kMaxCollectionLimit) || offset > total || page.limit <= 0 || page.limit > 500)
        return makeError("Invalid Files page range", "invalid-request");
    const std::size_t end = std::min(total, offset + static_cast<std::size_t>(page.limit));
    const auto preferences = preferencesFor(
        std::max(offset, trackStart) - trackStart, std::max(end, trackStart) - trackStart);

    Json directories = Json::array();
    Json otherFiles = Json::array();
    Json tracks = Json::array();
    std::size_t bytes = 0;
    std::size_t cursor = offset;
    for (; cursor < end; ++cursor) {
        Json *target = nullptr;
        Json row;
        if (cursor < directoryCount) {
            const auto &directory = listing.directories[cursor];
            target = &directories;
            row = directoryJson(directory);
            if (directory.trackCount) row["track_count"] = *directory.trackCount;
            if (!directory.representativePath.empty()) row["representative_path"] = directory.representativePath;
        } else if (cursor < trackStart) {
            target = &otherFiles;
            row = otherJson(listing.otherFiles[cursor - directoryCount]);
        } else {
            target = &tracks;
            row = trackJson(listing.tracks[cursor - trackStart], preferences);
        }
        bytes += muzaiten::native::dumpJsonSafe(row).size() + 1;
        if (bytes > 512 * 1024) {
            if (cursor == offset) return makeError("File metadata exceeds the page budget");
            break;
        }
        target->push_back(std::move(row));
    }
    Json json{
        {"mode", request.mode},
        {"directory", request.directory},
        {"parent_directory", parent},
        {"page_entries", true},
        {"listing_key", listing.key},
        {"directories", std::move(directories)},
        {"unsupported_files", std::move(otherFiles)},
        {"tracks", std::move(tracks)},
        {"total_count", static_cast<int>(total)},
        {"offset", page.offset},
        {"limit", page.limit},
        {"has_more", cursor < total},
    };
    if (listing.offline) json["offline"] = true;
    if (page.offset == 0) {
        const auto &summary = listing.summary;
        Json summaryJson{
            {"track_count", static_cast<int>(listing.tracks.size())},
            {"dir_count", static_cast<int>(listing.directories.size())},
            {"other_count", static_cast<int>(listing.otherFiles.size())},
            {"duration_ms", summary.durationMs},
            {"size_bytes", summary.sizeBytes},
        };
        if (listing.catalogueKnown) summaryJson["in_library_count"] = summary.inLibraryCount;
        if (!summary.representativePath.empty()) summaryJson["representative_path"] = summary.representativePath;
        if (!summary.title.empty()) summaryJson["title"] = summary.title;
        if (!summary.artist.empty()) summaryJson["artist"] = summary.artist;
        if (summary.year > 0) summaryJson["year"] = summary.year;
        if (!summary.codec.empty()) summaryJson["codec"] = summary.codec;
        if (summary.sampleRateHz > 0) summaryJson["sample_rate_hz"] = summary.sampleRateHz;
        if (summary.bitDepth > 0) summaryJson["bit_depth"] = summary.bitDepth;
        if (summary.averageRating) summaryJson["average_rating"] = *summary.averageRating;
        json["summary"] = std::move(summaryJson);
    }
    return json;
}

Json RuntimeIpcV2::handleFilesImportDirectory(const Json &args)
{
    const std::string dir = muzaiten::native::trimUnicode(nj::getString(args, "directory"));
    if (dir.empty()) {
        return makeError("files-import-directory requires \"directory\"", "invalid-request");
    }
    const std::string cleaned = cleanPath(dir);
    if (!pathIsDir(cleaned)) {
        return makeError("Directory does not exist", "not-found");
    }
    if (m_core.m_scanService == nullptr) {
        return makeError("Scan service is unavailable");
    }
    bool started = false;
    std::string message;
    const auto scope = m_core.m_database != nullptr
        ? m_core.m_database->localExplorerScope(cleaned) : std::optional<std::vector<std::string>>{};
    if (m_core.m_scanService->scanning()) {
        message = "A scan is already running.";
    } else if (scope && scope->empty()) {
        // The library shows only songs under an enabled source directory.
        message = "This folder is not in an enabled source directory. "
                  "Add it under Library > Source directories...";
    } else {
        m_core.m_scanService->startScan(cleaned, 0);
        started = m_core.m_scanService->scanning();
        message = started ? std::format("Started scan of {}.", cleaned)
                          : std::format("Could not start scan of {}.", cleaned);
    }
    return Json{
        {"started", started},
        {"directory", cleaned},
        {"running", m_core.m_scanService->running()},
        {"message", std::move(message)},
    };
}

// ============================================================================
// 7. History & Scrobblers
// ============================================================================


void RuntimeIpcV2::onClientDisconnected(std::uint64_t clientId)
{
    if (clientId == 0) return;
    m_playlistImportPreviews.erase(clientId);
    cleanupClientArtworkSync(clientId);
    m_clientTelemetryStates.erase(clientId);
    for (int kind = 0; kind <= static_cast<int>(LibraryReadKind::TrackSource); ++kind) {
        auto it = m_libraryReadSlots.find(std::make_pair(clientId, kind));
        if (it != m_libraryReadSlots.end()) {
            it->second.guard.reset();
            m_libraryReadSlots.erase(it);
        }
    }
    cancelClientSignIns(clientId);
    std::vector<std::string> toClose;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it->second.clientId == clientId) toClose.push_back(it->first);
    }
    for (const std::string &routeId : toClose) {
        failCatalogueArtworkForRoute(routeId);
        m_catalogueRoutes.erase(routeId);
        m_closedCatalogueErrors.erase(routeId);
        if (m_core.m_extensions != nullptr) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}


Json RuntimeIpcV2::handleSemanticProvider(const Json &args, bool download)
{
    auto *service = m_core.m_analysisService;
    const std::string binary = AppCore::featuresBinary();
    if (!service || binary.empty()) {
        return makeError("The audio analysis helper is unavailable", "unavailable");
    }
    if (download) {
        const std::string components = nj::getString(args, "components");
        if ((components != "full" && components != "audio")
            || !nj::getBool(args, "confirmed", false)) {
            return makeError("Confirm which semantic model components to download", "invalid-request");
        }
        if (service->modelRunning()) return makeError("A model download is already running", "busy");
        m_semanticModelNotice.clear();
        service->downloadSemanticModel(binary, components);
        return Json{{"started", service->modelRunning()}};
    }
    if (service->semanticStatusRunning()) {
        return makeError("The semantic provider is already being checked", "busy");
    }
    const std::uint64_t expected = std::max(m_semanticStatusSerial + 1, service->nextSemanticStatusGeneration());
    m_semanticStatusSerial = expected;
    auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
    const auto serviceAlive = service->aliveToken();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn, service, serviceAlive, expected]() {
        conn->disconnect();
        if (serviceAlive.alive()) service->cancelSemanticStatus(expected);
    }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    *conn = service->semanticStatusFinished.connectScoped(
        alive,
        [this, alive, conn, send, expected](std::uint64_t serial, Json result, const std::string &error) {
            if (serial != expected) return;
            conn->disconnect();
            if (!alive.alive() || !*send) return;
            if (!error.empty()) return (*send)(makeError(error, "semantic-provider-error"));
            if (!result.is_object()) result = Json::object();
            result["model_running"] = (m_core.m_analysisService != nullptr && m_core.m_analysisService->modelRunning());
            result["model_notice"] = m_semanticModelNotice;
            (*send)(result);
        });
    if (!service->requestSemanticStatus(binary, expected)) {
        conn->disconnect();
        if (*send) {
            (*send)(makeError("The audio analysis helper is shutting down",
                              "unavailable"));
        }
    }
    return Json::object();
}

Json RuntimeIpcV2::handleAnalysisSemanticConfig(const Json &args)
{
    if (!m_core.m_analysisService || !m_core.m_state) {
        return makeError("Semantic analysis is unavailable");
    }
    const Json *enabled = nj::findField(args, "enabled");
    const Json *providerPath = nj::findField(args, "provider_path");
    const auto enabledKey = "analysis.semantic.enabled";
    const auto providerKey = "analysis.semantic.providerPath";
    if (enabled != nullptr && !enabled->is_boolean()) {
        return makeError("enabled must be a boolean", "invalid-request");
    }
    if (providerPath != nullptr && (!providerPath->is_string()
        || (!nj::getStringOr(*providerPath).empty() && !pathIsExecutable(nj::getStringOr(*providerPath))))) {
        return makeError("Choose an executable semantic provider", "invalid-request");
    }
    const std::string enabledKeyStd = enabledKey;
    const std::string providerKeyStd = providerKey;
    if (enabled != nullptr) m_core.m_state->setSetting(enabledKeyStd,
        enabled->get<bool>() ? "true" : "false");
    if (providerPath != nullptr) m_core.m_state->setSetting(providerKeyStd, nj::getStringOr(*providerPath));
    if (enabled != nullptr || providerPath != nullptr) {
        publishDomainEvent("library", {"semantic_config"});
    }
    return Json{
        {"enabled", m_core.m_state->setting(enabledKeyStd) == "true"},
        {"provider_path", m_core.m_state->setting(providerKeyStd)},
        {"model_running", m_core.m_analysisService->modelRunning()},
        {"model_notice", m_semanticModelNotice},
    };
}

// Reads the whole library, so the analysis replies keep the number for one library revision.
static std::int64_t countLibraryTracks(LibraryReader::Stores &stores)
{
    if (stores.selectedCatalogue == nullptr) {
        return static_cast<std::int64_t>(stores.library.allTracks().size());
    }
    const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
    if (!core) return 0;
    const auto files = SelectedRadioLibrary::read(*core, stores.library);
    return files ? static_cast<std::int64_t>(files->size()) : 0;
}

std::optional<std::int64_t> RuntimeIpcV2::countedLibraryTracks() const
{
    if (!m_countedLibrary || m_countedLibrary->first != m_libraryRevision) return std::nullopt;
    return m_countedLibrary->second;
}

Json RuntimeIpcV2::handleAnalysisStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    struct AnalysisSnapshot {
        FeatureStore::Status fs;
        std::int64_t totalTracks = 0;
        bool storeOpen = false;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [counted = countedLibraryTracks()](LibraryReader::Stores &stores) -> AnalysisSnapshot {
            AnalysisSnapshot snap;
            snap.storeOpen = stores.features.isOpen();
            if (snap.storeOpen) {
                snap.fs = stores.features.status();
            }
            snap.totalTracks = counted ? *counted : countLibraryTracks(stores);
            return snap;
        },
        [this, ctx, sharedReply, revision = m_libraryRevision](Async::Result<AnalysisSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? "Analysis status read failed"
                                                                   : res.error.message));
                return;
            }
            const AnalysisSnapshot &snap = *res.value;
            if (snap.totalTracks > 0) m_countedLibrary.emplace(revision, snap.totalTracks);
            const AnalysisStatus svc = m_core.m_analysisService != nullptr
                ? m_core.m_analysisService->status()
                : AnalysisStatus{};
            const std::string binary = AppCore::featuresBinary();
            const bool available = m_core.m_analysisService != nullptr && !binary.empty();

            std::string provider = m_core.m_state != nullptr
                ? muzaiten::native::trimUnicode(m_core.m_state->setting("analysis.semantic.providerPath"))
                : std::string{};
            if (provider.empty() && !snap.fs.embeddingModel.empty()) {
                provider = snap.fs.embeddingModel;
            }
            if (provider.empty() && available) {
                provider = "dsp";
            }

            const std::int64_t analyzed = std::max<std::int64_t>(0, snap.fs.ok);
            const std::int64_t failed = std::max<std::int64_t>(0, snap.fs.failed);
            const std::int64_t total = std::max<std::int64_t>(snap.totalTracks, analyzed + failed);
            const std::int64_t pending = std::max<std::int64_t>(0, total - analyzed - failed);

            double progress = 0.0;
            if (svc.running && nj::hasField(svc.progress, "done")
                && nj::hasField(svc.progress, "total")) {
                const double pDone = nj::getDouble(svc.progress, "done", 0.0);
                const double pTotal = nj::getDouble(svc.progress, "total", 0.0);
                if (pTotal > 0.0) progress = std::clamp(pDone / pTotal, 0.0, 1.0);
            } else if (total > 0) {
                progress = std::clamp(static_cast<double>(analyzed) / static_cast<double>(total), 0.0, 1.0);
            }

            std::string message;
            if (svc.running) {
                message = svc.phase.empty()
                    ? "Audio analysis is running."
                    : std::format("Audio analysis running ({}).", svc.phase);
            } else if (!available) {
                message = "Audio analysis helper binary (muzaiten) was not found.";
            } else if (total == 0) {
                message = "No tracks in library to analyze.";
            } else if (pending == 0) {
                message = std::format("All {} tracks analyzed.", analyzed);
            } else {
                message = std::format("{} of {} tracks analyzed ({} pending).", analyzed, total, pending);
            }

            (*sharedReply)(Json{
                {"running", svc.running},
                {"available", available},
                {"provider", provider},
                {"analyzed_tracks", analyzed},
                {"total_tracks", total},
                {"pending_tracks", pending},
                {"failed_tracks", failed},
                {"progress", std::round(progress * 10000.0) / 10000.0},
                {"message", message},
                {"phase", svc.phase},
                {"elapsed_secs", svc.elapsedSecs},
                {"embedded_groups", snap.fs.embeddedGroups},
                {"embedding_model", snap.fs.embeddingModel},
                {"dsp_version", snap.fs.dspVersion},
                {"expected_dsp_version", snap.fs.expectedDspVersion},
                {"index_maintenance_running", m_core.featureIndexMaintenanceRunning()},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleAnalysisStart(const Json &args)
{
    if (m_core.m_analysisService == nullptr) {
        return makeError("Analysis service is unavailable", "unavailable");
    }
    if (m_core.m_analysisService->running()) {
        return Json{
            {"running", true},
            {"started", false},
            {"message", "Audio analysis is already running."},
        };
    }
    const std::string binary = AppCore::featuresBinary();
    if (binary.empty()) {
        return makeError("Audio analysis helper binary (muzaiten) was not found.",
                         "unavailable");
    }
    const int power = std::clamp(nj::getInt(args, "power", 0), 0, 2);
    const bool force = nj::getBool(args, "force", false);
    m_core.m_analysisService->start(binary, power, force);
    publishDomainEvent("library", {"analysis"});
    return Json{
        {"running", m_core.m_analysisService->running()},
        {"started", true},
        {"force", force},
        {"message", "Audio analysis started."},
    };
}

Json RuntimeIpcV2::handleAnalysisCancel()
{
    if (m_core.m_analysisService == nullptr) {
        return Json{
            {"running", false},
            {"cancelled", false},
        };
    }
    const bool wasRunning = m_core.m_analysisService->running();
    if (wasRunning) {
        m_core.m_analysisService->cancel();
        publishDomainEvent("library", {"analysis"});
    }
    return Json{
        {"running", m_core.m_analysisService->running()},
        {"cancelled", wasRunning},
    };
}

Json RuntimeIpcV2::handleSemanticSearchStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    struct SemanticSnap {
        bool storeOpen = false;
        FeatureStore::Status fs;
        FeatureStore::SemanticGeneration gen;
        std::int64_t totalTracks = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [counted = countedLibraryTracks()](LibraryReader::Stores &stores) -> SemanticSnap {
            SemanticSnap snap;
            snap.storeOpen = stores.features.isOpen();
            if (snap.storeOpen) {
                snap.fs = stores.features.status();
                snap.gen = stores.features.activeSemanticGeneration();
            }
            snap.totalTracks = counted ? *counted : countLibraryTracks(stores);
            return snap;
        },
        [this, ctx, sharedReply, revision = m_libraryRevision](Async::Result<SemanticSnap> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? "Semantic search status read failed"
                                                                   : res.error.message));
                return;
            }
            const SemanticSnap &snap = *res.value;
            if (snap.totalTracks > 0) m_countedLibrary.emplace(revision, snap.totalTracks);
            const bool binaryAvailable = !AppCore::featuresBinary().empty();
            const std::string providerPath = m_core.m_state != nullptr
                ? muzaiten::native::trimUnicode(m_core.m_state->setting("analysis.semantic.providerPath"))
                : std::string{};
            const std::string &model = !snap.gen.model.empty() ? snap.gen.model : snap.fs.embeddingModel;
            const bool available = binaryAvailable && (!providerPath.empty() || snap.gen.valid());
            const bool ready = binaryAvailable && snap.storeOpen && snap.fs.embeddedGroups > 0 && snap.gen.valid();

            std::string message;
            if (ready) {
                message = std::format("Semantic search ready ({} indexed groups).", snap.fs.embeddedGroups);
            } else if (!binaryAvailable) {
                message = "Semantic search helper binary (muzaiten) was not found.";
            } else if (!snap.storeOpen || snap.fs.embeddedGroups <= 0 || !snap.gen.valid()) {
                message = "No semantic embeddings are indexed yet. Run audio analysis with a semantic provider first.";
            } else {
                message = "Semantic search is unavailable.";
            }

            (*sharedReply)(Json{
                {"available", available},
                {"ready", ready},
                {"indexed_tracks", snap.fs.embeddedGroups},
                {"total_tracks", snap.totalTracks},
                {"model", model},
                {"message", message},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleSemanticSearchQuery(const Json &args)
{
    const std::string query = muzaiten::native::trimUnicode(nj::getString(args, "query"));
    if (query.empty()) {
        return makeError("semantic-search-query requires a non-empty \"query\"",
                         "invalid-request");
    }
    const int limit = parseClampedInt(args, "limit", 0, 0, kMaxCollectionLimit);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    struct SemanticQueryPrecheck {
        bool ready = false;
        FeatureStore::SemanticGeneration gen;
        std::string reason;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> SemanticQueryPrecheck {
            SemanticQueryPrecheck pre;
            if (!stores.features.isOpen()) {
                pre.reason = "Feature store is not open. Run audio analysis first.";
                return pre;
            }
            const auto st = stores.features.status();
            const auto gen = stores.features.activeSemanticGeneration();
            if (st.embeddedGroups <= 0 || !gen.valid()) {
                pre.reason = "Semantic search embeddings are not available. Run audio analysis with a semantic provider first.";
                return pre;
            }
            pre.ready = true;
            pre.gen = gen;
            return pre;
        },
        [this, ctx, query, limit, sharedReply](Async::Result<SemanticQueryPrecheck> preRes) mutable {
            if (!*sharedReply) return;
            if (!preRes.ok() || !preRes.value) {
                const std::string msg = preRes.error.message.empty()
                    ? "Semantic search read failed"
                    : preRes.error.message;
                (*sharedReply)(Json{
                    {"error", msg},
                    {"code", "unavailable"},
                    {"message", msg},
                });
                return;
            }
            if (!preRes.value->ready) {
                const std::string msg = preRes.value->reason;
                (*sharedReply)(Json{
                    {"error", msg},
                    {"code", "unavailable"},
                    {"message", msg},
                });
                return;
            }

            const FeatureStore::SemanticGeneration gen = preRes.value->gen;
            const StoreFile settingsFile = m_core.m_stores.settings(false);
            const std::string featuresPath = m_core.featuresPath();
            auto *ownerLoop = m_loop;
            const auto alive = m_alive.token();

            muzaiten::native::ThreadPool::global().submitDetached(
                [this, ownerLoop, alive, query, limit, gen, settingsFile, featuresPath, sharedReply]() mutable {
                const std::string queryStd = query;
                std::vector<float> queryVec;
                QueryVectorCache::Identity cacheId;
                cacheId.capability = gen.capability;
                cacheId.model = gen.model;
                cacheId.checkpointSha256 = gen.checkpointSha256;
                cacheId.featureRevision = gen.featureRevision;
                cacheId.vectorDimension = gen.vectorDimension;

                QueryVectorCache cache(QueryVectorCache::defaultPath());
                if (cache.isOpen() && cacheId.valid()) {
                    queryVec = cache.lookup(cacheId, queryStd);
                }

                std::string embedErr;
                if (queryVec.empty()) {
                    const auto emb = QueryEmbedding::viaFeatures(queryStd, settingsFile, featuresPath, 15000);
                    if (!emb.ok()) {
                        embedErr = emb.error.empty()
                            ? "Semantic query embedding provider is unavailable."
                            : emb.error;
                    } else {
                        queryVec = emb.vector;
                        if (cache.isOpen() && cacheId.valid()) {
                            cache.store(cacheId, queryStd, queryVec);
                        }
                    }
                }

                muzaiten::native::postGuarded(
                    *ownerLoop, alive,
                    [this, alive, query, limit, queryVec = std::move(queryVec), embedErr, sharedReply]() mutable {
                        if (!alive.alive() || !*sharedReply) return;
                        if (!embedErr.empty() || queryVec.empty()) {
                            const std::string msg = embedErr.empty()
                                ? "Semantic query embedding provider is unavailable."
                                : embedErr;
                            (*sharedReply)(Json{
                                {"error", msg},
                                {"code", "unavailable"},
                                {"message", msg},
                            });
                            return;
                        }

                        struct RankedTrack {
                            double score = 0.0;
                            std::int64_t groupId = -1;
                            Track track;
                        };
                        auto rankCtx = std::make_shared<muzaiten::native::AliveGuard>();
                        const int rankLimit = limit > 0 ? limit : kMaxCollectionLimit;
                        ensureLibraryReader()->read(
                            rankCtx->token(), 1,
                            [queryVec = std::move(queryVec), rankLimit](LibraryReader::Stores &stores) -> std::vector<RankedTrack> {
                                // The analysis store keeps songs that left the library, so the
                                // limit counts resolved results and not ranked groups.
                                std::vector<FeatureStore::SemanticRankMatch> matches =
                                    stores.features.rankSemantic(queryVec, kMaxCollectionLimit);
                                if (matches.empty()) {
                                    // Fallback brute-force cosine similarity across all embedded groups.
                                    const std::vector<std::int64_t> groupIds = stores.features.contentGroupIds(1);
                                    const auto embs = stores.features.embeddingsForGroups(groupIds);
                                    for (const auto &[gid, vec] : embs) {
                                        const double sim = cosineSimilarity(queryVec, vec);
                                        if (std::isfinite(sim)) {
                                            matches.push_back({gid, sim});
                                        }
                                    }
                                    std::sort(matches.begin(), matches.end(),
                                              [](const auto &a, const auto &b) { return a.score > b.score; });
                                }

                                std::unordered_map<std::string, Track> coreTracksByPath;
                                if (stores.selectedCatalogue != nullptr) {
                                    const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                                    if (core) {
                                        if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                                            for (const auto &[k, f] : *files) {
                                                coreTracksByPath.insert_or_assign(f.track.path, f.track);
                                            }
                                        }
                                    }
                                }

                                const auto roots = LocalCatalogue::configuredLocalRoots(stores.library, {});
                                const auto shown = [&roots](const Track &track) {
                                    return !track.path.empty() && !track.missing
                                        && (!roots || std::ranges::any_of(*roots, [&track](const std::string &root) {
                                            return track.path.starts_with(root == "/" ? root : root + '/');
                                        }));
                                };

                                std::vector<RankedTrack> results;
                                for (const auto &m : matches) {
                                    if (results.size() >= static_cast<std::size_t>(rankLimit)) break;
                                    const std::vector<std::string> paths = stores.features.pathsInGroup(m.groupId);
                                    if (paths.empty()) continue;
                                    Track resolved;
                                    if (stores.selectedCatalogue != nullptr) {
                                        for (const std::string &p : paths) {
                                            auto it = coreTracksByPath.find(p);
                                            if (it != coreTracksByPath.end()) {
                                                resolved = it->second;
                                                break;
                                            }
                                        }
                                    } else {
                                        const std::vector<Track> candidates = stores.library.tracksForPaths(paths);
                                        for (const Track &t : candidates) {
                                            if (shown(t)) {
                                                resolved = t;
                                                break;
                                            }
                                        }
                                    }
                                    if (!resolved.path.empty()) {
                                        results.push_back({m.score, m.groupId, std::move(resolved)});
                                    }
                                }
                                return results;
                            },
                            [this, alive, rankCtx, query, limit, sharedReply](Async::Result<std::vector<RankedTrack>> rankRes) mutable {
                                if (!alive.alive() || !*sharedReply) return;
                                if (!rankRes.ok() || !rankRes.value) {
                                    (*sharedReply)(makeError(rankRes.error.message.empty()
                                                                 ? "Semantic search ranking failed"
                                                                 : rankRes.error.message));
                                    return;
                                }
                                std::vector<Track> tracks;
                                tracks.reserve(rankRes.value->size());
                                for (const RankedTrack &item : *rankRes.value) tracks.push_back(item.track);
                                const auto preferences = m_core.corePreferencesForTracks(tracks);
                                Json arr = Json::array();
                                for (const RankedTrack &item : *rankRes.value) {
                                    arr.push_back(Json{
                                        {"score", std::round(item.score * 10000.0) / 10000.0},
                                        {"group_id", item.groupId},
                                        {"track", serializeTrack(item.track, -1, preferences)},
                                    });
                                }
                                const int totalCount = static_cast<int>(arr.size());
                                (*sharedReply)(Json{
                                    {"query", query},
                                    {"limit", limit},
                                    {"total_count", totalCount},
                                    {"results", std::move(arr)},
                                });
                            });
                    });
            });
        });
    return Json::object();
}

// ============================================================================
// 12. Checkpoints, Recovery Folder, Legacy Adoption
// ============================================================================

void RuntimeIpcV2::replyWithCheckpointsList(const std::string &folderOverride, IpcServer::Reply reply)
{
    Json recoveryStatus = Json::object();
    std::string folder = muzaiten::native::trimUnicode(folderOverride);
    if (m_core.m_recoveryFolder != nullptr) {
        recoveryStatus = m_core.m_recoveryFolder->status();
        if (folder.empty()) {
            folder = nj::getString(recoveryStatus, "folder");
        }
    } else if (!m_core.selectedCorePath()) {
        // The folder can still hold points of another library, so it stays selectable.
        recoveryStatus = Json{
            {"no_copies", true},
            {"error", "This library is on the older storage. Back up your data folder while the player is closed."},
        };
    }
    if (folder.empty() && m_core.m_database != nullptr) {
        folder = muzaiten::native::trimUnicode(m_core.m_database->setting("recovery.folder"));
    }

    if (folder.empty() || !pathIsDir(folder)) {
        if (!folder.empty() && m_core.m_recoveryFolder != nullptr) {
            m_core.m_recoveryFolder->searched(folder, nj::getObjectOrEmpty(recoveryStatus, "last"),
                std::unexpected(muzaiten::domain::CoreError{muzaiten::domain::CoreErrorCode::UnsafePath, {}}));
            recoveryStatus = m_core.m_recoveryFolder->status();
        }
        Json out{
            {"recovery_folder", folder},
            {"checkpoints", Json::array()},
        };
        if (recoveryStatus.is_object() && !recoveryStatus.empty()) out["recovery_status"] = recoveryStatus;
        if (!folder.empty()) {
            out["message"] = "Recovery folder is unavailable or is not a directory.";
        }
        reply(out);
        return;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    muzaiten::native::ThreadPool::global().submitDetached(
        [this, ownerLoop, alive, folder, recoveryStatus, sharedReply]() mutable {
        Json checkpointsArr = Json::array();
        std::string discoveryError;
        const std::filesystem::path fsFolder = toFsPath(folder);
        const std::int64_t dirSize = checkpointDirSizeBytes(folder);
        auto scan = muzaiten::domain::discoverCheckpoints(
            fsFolder, {}, {}, muzaiten::domain::CheckpointDiscovery::IncludeEarlier);
        if (!scan) {
            discoveryError = scan.error().detail;
        } else {
            for (const auto &lineage : scan->lineages) {
                for (const auto &point : lineage.points) {
                    const std::string installation = point.manifest.lineage.installation;
                    const std::string coreOrigin = point.manifest.lineage.coreOrigin;
                    const std::string historyOrigin = point.manifest.lineage.historyOrigin;
                    std::string generation;
                    std::string digestHex;
                    if (!point.manifest.segments.empty()) {
                        const auto &tip = point.manifest.segments.back();
                        generation = tip.generation;
                        digestHex = checkpointDigestHex(tip);
                    }
                    const std::string id = std::format("{}:{}:{}", installation, generation, digestHex.substr(0, 16));
                    const std::int64_t createdAt = static_cast<std::int64_t>(
                        (point.manifest.completedAtMs > 0 ? point.manifest.completedAtMs : point.manifest.capturedAtMs) / 1000);
                    const std::string kind = checkpointKindName(point.kind);
                    const std::string timeLabel = createdAt > 0
                        ? formatEpochUtcYmdHm(createdAt)
                        : "unknown time";
                    const std::string label = std::format("{} checkpoint ({})", kind, timeLabel);

                    checkpointsArr.push_back(Json{
                        {"id", id},
                        {"label", label},
                        {"kind", kind},
                        {"created_at", createdAt},
                        {"path", folder},
                        {"track_count", 0},
                        {"playlist_count", 0},
                        {"size_bytes", dirSize},
                        {"generation", generation},
                        {"digest", digestHex},
                        {"segment_count", static_cast<int>(point.manifest.segments.size())},
                        {"omitted_segments", static_cast<int>(point.unrecoveredSuffix.size())},
                        {"omitted_through", point.unrecoveredSuffix.empty() ? std::string() : point.unrecoveredSuffix.back().generation},
                        {"listener_known", !point.manifest.localListener.empty()},
                        {"lineage", Json{
                            {"installation", installation},
                            {"core_origin", coreOrigin},
                            {"history_origin", historyOrigin},
                        }},
                    });
                }
            }
        }

        muzaiten::native::postGuarded(
            *ownerLoop, alive,
            [this, folder, recoveryStatus, checkpointsArr = std::move(checkpointsArr), discoveryError, sharedReply,
             scan = std::move(scan)]() mutable {
                // The search of the folder takes long. The status may have changed since.
                if (m_core.m_recoveryFolder != nullptr) {
                    m_core.m_recoveryFolder->searched(folder, nj::getObjectOrEmpty(recoveryStatus, "last"), scan);
                    recoveryStatus = m_core.m_recoveryFolder->status();
                }
                if (!*sharedReply) return;
                Json out{
                    {"recovery_folder", folder},
                    {"checkpoints", std::move(checkpointsArr)},
                };
                if (recoveryStatus.is_object() && !recoveryStatus.empty()) out["recovery_status"] = recoveryStatus;
                if (!discoveryError.empty()) out["message"] = discoveryError;
                (*sharedReply)(out);
            });
    });
}

Json RuntimeIpcV2::handleCheckpointsList(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    const std::string overridePath = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    replyWithCheckpointsList(overridePath, std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleCheckpointRestore(const Json &args)
{
    const std::string id = muzaiten::native::trimUnicode(nj::getString(args, "id"));
    std::string folder = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    const std::string destination = muzaiten::native::trimUnicode(nj::getString(args, "destination"));
    const bool acceptPrefix = nj::getBool(args, "accept_prefix", false);
    std::optional<std::string> omittedThrough;
    if (nj::hasField(args, "omitted_through")) omittedThrough = nj::getString(args, "omitted_through");

    if (folder.empty() && m_core.m_recoveryFolder != nullptr) {
        folder = nj::getString(m_core.m_recoveryFolder->status(), "folder");
    }
    if (folder.empty() && m_core.m_database != nullptr) {
        folder = muzaiten::native::trimUnicode(m_core.m_database->setting("recovery.folder"));
    }
    if (id.empty()) {
        return makeError("checkpoint-restore requires \"id\"", "invalid-request");
    }
    if (folder.empty() || !pathIsDir(folder)) {
        return makeError("Recovery checkpoint folder is not configured or does not exist",
                         "not-found");
    }

    const AppPaths::Profile activeProfile = m_core.m_stores.profile();
    if (!destination.empty()) {
        const std::filesystem::path destFs = toFsPath(destination);
        if (pathOverlapsProfile(fromFsPath(destFs), activeProfile)) {
            return makeError("Restore destination cannot overlap the active runtime profile directory",
                             "invalid-request");
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    muzaiten::native::ThreadPool::global().submitDetached(
        [ownerLoop, alive, id, folder, destination, acceptPrefix, omittedThrough, sharedReply]() mutable {
        const std::filesystem::path sourceFs = toFsPath(folder);
        const auto scan = muzaiten::domain::discoverCheckpoints(
            sourceFs, {}, {}, muzaiten::domain::CheckpointDiscovery::IncludeEarlier);
        Json out = Json::object();
        if (!scan) {
            out = makeError(scan.error().detail, "unavailable");
        } else {
            std::optional<muzaiten::domain::CheckpointRecoveryPoint> matched;
            for (const auto &lineage : scan->lineages) {
                for (const auto &point : lineage.points) {
                    if (point.manifest.segments.empty()) continue;
                    const auto &tip = point.manifest.segments.back();
                    const std::string installation = point.manifest.lineage.installation;
                    const std::string generation = tip.generation;
                    const std::string digestHex = checkpointDigestHex(tip);
                    const std::string compositeId = std::format("{}:{}:{}", installation, generation, digestHex.substr(0, 16));
                    if (id == compositeId || id == digestHex || id == generation
                        || (id == "latest" && point.kind == muzaiten::domain::CheckpointPointKind::Current)) {
                        matched = point;
                        break;
                    }
                }
                if (matched) break;
            }
            if (!matched) {
                out = makeError(std::format("Checkpoint \"{}\" was not found in recovery folder", id),
                                "not-found");
            } else {
                const auto &tip = matched->manifest.segments.back();
                const auto inspected = muzaiten::domain::inspectCheckpoint(
                    sourceFs, matched->manifest.lineage, tip);
                if (!inspected) {
                    out = makeError(inspected.error().detail, "corrupt");
                } else if (!destination.empty() && inspected->manifest.localListener.empty()) {
                    // Another listener would turn the ratings of the point into those of someone else.
                    out = makeError("This older point does not say whose library it is. "
                                    "Restore it with \"muzaiten checkpoint restore\" and its option --listener.",
                                    "listener-unknown");
                } else if (!destination.empty()) {
                    muzaiten::domain::RestoreCheckpoint cmd;
                    cmd.source = sourceFs;
                    cmd.destination = toFsPath(destination);
                    cmd.lineage = inspected->manifest.lineage;
                    cmd.point = tip;
                    cmd.operation = muzaiten::musicdata::TypeId::mint("op").format();
                    cmd.listener = inspected->manifest.localListener;
                    cmd.acceptPrefix = acceptPrefix;
                    cmd.omittedThrough = omittedThrough;
                    const auto restored = muzaiten::domain::restoreCheckpoint(cmd);
                    if (!restored) {
                        out = makeError(restored.error().detail);
                    } else {
                        out = Json{
                            {"restored", true},
                            {"verified", true},
                            {"id", id},
                            {"destination", destination},
                            {"operation", restored->operation},
                            {"message", "Checkpoint restored to destination directory."},
                        };
                    }
                } else {
                    out = Json{
                        {"restored", false},
                        {"verified", true},
                        {"requires_offline_restore", true},
                        {"id", id},
                        {"path", folder},
                        {"message",
                         "Checkpoint verified. In-place restore requires stopping the active runtime or supplying a separate \"destination\" directory."},
                    };
                }
            }
        }

        muzaiten::native::postGuarded(
            *ownerLoop, alive,
            [out = std::move(out), sharedReply]() mutable {
                if (*sharedReply) (*sharedReply)(out);
            });
    });
    return Json::object();
}

Json RuntimeIpcV2::handleRecoveryFolderSet(const Json &args)
{
    const std::string path = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    const bool decline = nj::getBool(args, "decline", false);

    if (m_core.m_recoveryFolder != nullptr) {
        const std::string err = (decline || path.empty())
            ? m_core.m_recoveryFolder->decline()
            : m_core.m_recoveryFolder->choose(path);
        if (!err.empty()) {
            return makeError(err, "invalid-request");
        }
        publishDomainEvent("library", {"recovery_folder"});
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return Json{
                {"recovery_folder", nj::getString(m_core.m_recoveryFolder->status(), "folder")},
                {"checkpoints", Json::array()},
            };
        }
        replyWithCheckpointsList({}, std::move(reply));
        return Json::object();
    }

    if (m_core.m_database == nullptr) {
        return makeError("Library database is unavailable");
    }
    if (decline || path.empty()) {
        m_core.m_database->removeSetting("recovery.folder");
    } else {
        std::string cleaned = cleanDirPath(path);
        if (const std::string archive = fromFsPath(RecoveryFolder::archiveAt(toFsPath(cleaned))); pathIsDir(archive))
            cleaned = archive;
        if (!pathIsDir(cleaned)) {
            return makeError("Recovery folder does not exist or is not a directory",
                             "invalid-request");
        }
        const std::filesystem::path fsPath = toFsPath(cleaned);
        if (pathOverlapsProfile(fromFsPath(fsPath), m_core.m_stores.profile())) {
            return makeError("Choose a recovery folder outside application data, cache, state, and configuration.",
                             "invalid-request");
        }
        if (!m_core.m_database->setSetting("recovery.folder", cleaned)) {
            return makeError(m_core.m_database->lastError());
        }
    }
    publishDomainEvent("library", {"recovery_folder"});
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return Json{
            {"recovery_folder", m_core.m_database->setting("recovery.folder")},
            {"checkpoints", Json::array()},
        };
    }
    replyWithCheckpointsList({}, std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleLegacyAdoptionStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const AppPaths::Profile profile = m_core.m_stores.profile();
    const std::string legacyLibPath = joinPath(profile.data, "library.sqlite");
    const bool adopted = bool(m_core.m_selectedHistory);
    const bool legacyBridge = m_core.m_stores.legacyBridge();
    // Without an adoption, Core keeps its own settings under that name.
    const bool legacyDetected = (!adopted || legacyBridge) && pathExists(legacyLibPath);
    const bool interrupted = StoreGeneration::interruptedLegacyAdoption(profile);
    const bool reconcileIdle = m_core.legacyIdentityReconciliationIdle();

    struct AdoptionCounts {
        int trackCount = 0;
        int ratingCount = 0;
        int playlistCount = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> AdoptionCounts {
            AdoptionCounts c;
            const std::vector<Track> tracks = stores.library.allTracks();
            c.trackCount = static_cast<int>(tracks.size());
            // The adoption keeps the ratings of songs that the library does not list, too.
            c.ratingCount = stores.library.userRatingCount();
            c.playlistCount = static_cast<int>(stores.playlists.playlists().size());
            return c;
        },
        [ctx, legacyDetected, legacyLibPath, adopted, legacyBridge, interrupted, reconcileIdle, sharedReply](
            Async::Result<AdoptionCounts> res) mutable {
            if (!*sharedReply) return;
            const int tracks = (res.ok() && res.value) ? res.value->trackCount : 0;
            const int ratings = (res.ok() && res.value) ? res.value->ratingCount : 0;
            const int playlists = (res.ok() && res.value) ? res.value->playlistCount : 0;

            std::string message;
            if (interrupted) {
                message = "An earlier legacy adoption was interrupted and needs offline recovery.";
            } else if (adopted && legacyBridge) {
                message = reconcileIdle
                    ? "Legacy library is adopted into the active Core store."
                    : "Legacy library is adopted; background identity reconciliation is running.";
            } else if (adopted) {
                message = "Core store is active.";
            } else if (legacyDetected) {
                message = std::format("Legacy SQLite library detected ({} tracks, {} playlists).", tracks, playlists);
            } else {
                message = "No legacy SQLite library detected.";
            }

            (*sharedReply)(Json{
                {"legacy_detected", legacyDetected},
                {"legacy_path", legacyDetected ? legacyLibPath : std::string{}},
                {"adopted", adopted},
                {"legacy_bridge", legacyBridge},
                {"interrupted", interrupted},
                {"reconciliation_idle", reconcileIdle},
                {"track_count", tracks},
                {"rating_count", ratings},
                {"playlist_count", playlists},
                {"message", message},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLegacyAdoptionRun(const Json &args)
{
    const std::string requestedPath = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    const bool adoptRatings = nj::getBool(args, "adopt_ratings", true);
    const bool adoptPlaylists = nj::getBool(args, "adopt_playlists", true);

    if (!requestedPath.empty() && !pathExists(requestedPath)) {
        return makeError("Requested legacy library path does not exist", "not-found");
    }

    if (m_core.m_selectedHistory) {
        if (m_core.m_stores.legacyBridge()) {
            m_core.scheduleLegacyIdentityReconciliation();
            return Json{
                {"adopted", true},
                {"reconciliation_scheduled", true},
                {"adopt_ratings", adoptRatings},
                {"adopt_playlists", adoptPlaylists},
                {"message",
                 "Legacy library is already adopted; identity reconciliation has been scheduled."},
            };
        }
        return Json{
            {"adopted", true},
            {"reconciliation_scheduled", false},
            {"adopt_ratings", adoptRatings},
            {"adopt_playlists", adoptPlaylists},
            {"message", "Core store is already active."},
        };
    }

    const std::string legacyLibPath = !requestedPath.empty()
        ? requestedPath
        : joinPath(m_core.m_stores.profile().data, "library.sqlite");
    return Json{
        {"adopted", false},
        {"requires_offline_adoption", true},
        {"legacy_path", pathExists(legacyLibPath) ? legacyLibPath : std::string{}},
        {"adopt_ratings", adoptRatings},
        {"adopt_playlists", adoptPlaylists},
        {"message",
         "Close the player and runtime. Inspect the same profile offline with muzaiten legacy-bridge inspect."},
    };
}

Json RuntimeIpcV2::handleOlderLibraryRemove()
{
    if (m_olderLibraryRemoving) return makeError("The older databases are being removed already", "busy");
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    m_olderLibraryRemoving = true;
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    // Reading every file once takes a while in a large library.
    muzaiten::native::ThreadPool::global().submitDetached(
        [this, ownerLoop, alive, stores = m_core.m_stores, reply = std::move(reply)]() mutable {
            Json out;
            try {
                out = OlderDatabases::remove(stores, [alive] { return !alive.alive(); });
            } catch (const StoreGeneration::Refusal &refusal) {
                out = makeError(refusal.path.empty() ? std::string(refusal.what())
                    : std::string(refusal.what()) + " (" + refusal.path + ")", "refused");
            } catch (const std::exception &error) {
                out = makeError(error.what(), "refused");
            }
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, reply = std::move(reply), out = std::move(out)]() mutable {
                m_olderLibraryRemoving = false;
                reply(std::move(out));
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleUiLegacySettingsExport()
{
    static const std::vector<std::string> kExportKeys{
        // Keybindings & focus order
        "fileExplorer.keyBindingProfile",
        "fileExplorer.keyBindingOverrides",
        "fileExplorer.showKeyHints",
        "mainPanel.keyBindingProfile",
        "mainPanel.keyBindingOverrides",
        "mainPanel.focusOrder",
        "mainPanel.activePanel",
        "mainPanel.scrollPadding",
        "queueScreen.keyBindingProfile",
        "queueScreen.keyBindingOverrides",
        "navigation.keyBindingOverrides",
        // View & explorer preferences
        "artistSidebar.view",
        "albumGrid.view",
        "trackTable.view",
        "rightSidebar.view",
        "queueScreen.view",
        "playlistView.view",
        "playerBar.view",
        "mainWindow.view",
        "fileExplorer.startDirectory",
        "fileExplorer.sortField",
        "fileExplorer.sortDescending",
        "fileExplorer.sortReverseGroups",
        "fileExplorer.rowHeight",
        "fileExplorer.showUnsupported",
        "listeningHistory.rowHeight",
        "ui.showTabBar",
        "ui.tabBarConfig",
        "tray.alwaysVisible",
        "queue.autoplay",
        "queue.autoplay.source",
        "artwork.size",
    };

    Json settings = Json::object();
    if (m_core.m_state != nullptr) {
        for (const std::string &key : kExportKeys) {
            const std::string keyStd = key;
            const std::string val = m_core.m_state->setting(keyStd);
            if (!val.empty()) {
                settings[keyStd] = val;
            }
        }
    }

    const int keyCount = static_cast<int>(settings.size());
    return Json{
        {"read_only", true},
        {"key_count", keyCount},
        {"settings", std::move(settings)},
    };
}
