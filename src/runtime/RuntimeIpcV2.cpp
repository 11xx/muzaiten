#include "runtime/RuntimeIpcV2Internal.h"

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

namespace muzaiten::runtime_ipc_detail {

Json makeError(const QString &message, const QString &code)
{
    Json out{{"error", jsonqt::jstr(message)}};
    if (!code.isEmpty()) out["code"] = jsonqt::jstr(code);
    return out;
}

int parseClampedInt(const Json &args, const QString &key, int fallback, int minVal, int maxVal)
{
    const std::string k = jsonqt::jstr(key);
    if (!jsonqt::hasField(args, k)) return fallback;
    const qint64 raw = jsonqt::int64Field(args, k, fallback);
    return static_cast<int>(std::clamp<qint64>(raw, minVal, maxVal));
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

QString hashHexShort(const QString &input)
{
    return sha256HexQ(input.toUtf8()).left(32);
}

QString subjectKindName(ExtensionCatalogue::SubjectKind kind)
{
    using ExtensionCatalogue::SubjectKind;
    switch (kind) {
    case SubjectKind::Track: return QStringLiteral("track");
    case SubjectKind::Recording: return QStringLiteral("recording");
    case SubjectKind::Release: return QStringLiteral("release");
    case SubjectKind::ReleaseGroup: return QStringLiteral("release_group");
    case SubjectKind::Artist: return QStringLiteral("artist");
    case SubjectKind::Work: return QStringLiteral("work");
    case SubjectKind::Playlist: return QStringLiteral("playlist");
    case SubjectKind::Genre: return QStringLiteral("genre");
    case SubjectKind::Link: return QStringLiteral("link");
    }
    return QStringLiteral("track");
}

Json trackSessionJson(const ExtensionCatalogue::Session &session)
{
    return Json{{"extension_id", jsonqt::jstr(session.extension)},
                {"connection_id", jsonqt::jstr(session.connection.id)},
                {"connection_generation", session.connection.generation},
                {"process_generation", static_cast<qint64>(session.processGeneration)}};
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

using muzaiten::runtime_ipc_detail::absoluteFilePathQ;
using muzaiten::runtime_ipc_detail::absoluteParentDirQ;
using muzaiten::runtime_ipc_detail::cleanAbsolutePathQ;
using muzaiten::runtime_ipc_detail::cleanPathQ;
using muzaiten::runtime_ipc_detail::completeBaseNameQ;
using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::fileNameQ;
using muzaiten::runtime_ipc_detail::formatEpochUtcYmdHm;
using muzaiten::runtime_ipc_detail::fromFsPath;
using muzaiten::runtime_ipc_detail::hashHexShort;
using muzaiten::runtime_ipc_detail::homeDirQ;
using muzaiten::runtime_ipc_detail::joinPathQ;
using muzaiten::runtime_ipc_detail::kDefaultListLimit;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::pathExistsQ;
using muzaiten::runtime_ipc_detail::pathIsDirQ;
using muzaiten::runtime_ipc_detail::pathIsExecutableQ;
using muzaiten::runtime_ipc_detail::sha256HexQ;
using muzaiten::runtime_ipc_detail::subjectKindName;
using muzaiten::runtime_ipc_detail::suffixLowerQ;
using muzaiten::runtime_ipc_detail::toFsPath;
using muzaiten::runtime_ipc_detail::trackSessionJson;

constexpr int kDefaultSearchLimit = 100;

QString inferNoticeSeverity(const QString &message)
{
    const QString lower = message.toLower();
    static const QStringList kErrorTerms{
        QStringLiteral("failed"),       QStringLiteral("fail"),        QStringLiteral("error"),
        QStringLiteral("unable"),       QStringLiteral("could not"),   QStringLiteral("cannot"),
        QStringLiteral("can't"),        QStringLiteral("expired"),     QStringLiteral("unavailable"),
        QStringLiteral("stalled"),      QStringLiteral("refused"),     QStringLiteral("denied"),
        QStringLiteral("rejected"),     QStringLiteral("corrupt"),     QStringLiteral("damaged"),
        QStringLiteral("missing"),      QStringLiteral("timed out"),   QStringLiteral("timeout"),
        QStringLiteral("unreachable"),  QStringLiteral("broken"),      QStringLiteral("invalid"),
        QStringLiteral("unauthorized"), QStringLiteral("forbidden"),
    };
    for (const QString &term : kErrorTerms) {
        if (lower.contains(term)) return QStringLiteral("error");
    }
    static const QStringList kWarningTerms{
        QStringLiteral("warning"),   QStringLiteral("warn"),     QStringLiteral("retry"),
        QStringLiteral("retrying"),  QStringLiteral("slow"),     QStringLiteral("degraded"),
        QStringLiteral("fallback"),  QStringLiteral("offline"),  QStringLiteral("rate limit"),
        QStringLiteral("rate-limit"),
    };
    for (const QString &term : kWarningTerms) {
        if (lower.contains(term)) return QStringLiteral("warning");
    }
    return QStringLiteral("info");
}

bool isPlaybackNoticeMessage(const QString &message)
{
    const QString lower = message.toLower();
    static const QStringList kPlaybackTerms{
        QStringLiteral("play"),     QStringLiteral("audio"),    QStringLiteral("stream"),
        QStringLiteral("decoder"),  QStringLiteral("output"),   QStringLiteral("device"),
        QStringLiteral("alsa"),     QStringLiteral("pipewire"), QStringLiteral("pulse"),
        QStringLiteral("stall"),    QStringLiteral("buffer"),   QStringLiteral("track"),
        QStringLiteral("mpv"),      QStringLiteral("ffmpeg"),   QStringLiteral("gstreamer"),
        QStringLiteral("subsonic"),
    };
    for (const QString &term : kPlaybackTerms) {
        if (lower.contains(term)) return true;
    }
    return false;
}

QString playInstanceStateName(muzaiten::PlayInstanceState state)
{
    using S = muzaiten::PlayInstanceState;
    switch (state) {
    case S::None: return QStringLiteral("none");
    case S::Pending: return QStringLiteral("pending");
    case S::Audible: return QStringLiteral("audible");
    case S::Paused: return QStringLiteral("paused");
    case S::Ended: return QStringLiteral("ended");
    case S::Refused: return QStringLiteral("refused");
    }
    return QStringLiteral("none");
}

QString cleanDirPath(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) return {};
    return cleanAbsolutePathQ(trimmed);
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

QString checkpointDigestHex(const muzaiten::musicdata::BundleRecoveryPoint &point)
{
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char *>(point.digest.data()), static_cast<qsizetype>(point.digest.size())).toHex());
}

QString checkpointKindName(muzaiten::domain::CheckpointPointKind kind)
{
    using muzaiten::domain::CheckpointPointKind;
    switch (kind) {
    case CheckpointPointKind::Current: return QStringLiteral("current");
    case CheckpointPointKind::Retained: return QStringLiteral("retained");
    case CheckpointPointKind::Prefix: return QStringLiteral("prefix");
    }
    return QStringLiteral("current");
}

qint64 checkpointDirSizeBytes(const QString &dirPath)
{
    qint64 total = 0;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(
             toFsPath(dirPath), std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (it->is_regular_file(fec) && !fec) {
            const auto sz = it->file_size(fec);
            if (!fec) total += static_cast<qint64>(sz);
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

Json albumToJson(const Album &album, const QString &representativePath)
{
    const QString selectionKey = QString::fromStdString(album.selectionKey());
    Json obj{
        {"id", album.id},
        {"selection_key", jsonqt::jstr(selectionKey)},
        {"title", album.title},
        {"album_artist", album.albumArtistName},
        {"date", album.date},
        {"original_date", album.originalDate},
        {"track_count", album.trackCount},
        {"representative_dir", album.representativeDir},
        {"representative_path", jsonqt::jstr(representativePath)},
        {"artwork_token",
         jsonqt::jstr(RuntimeIpcV2::artworkTokenForAlbum(
             QString::fromStdString(album.representativeDir), representativePath, selectionKey))},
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
    if (jsonqt::hasField(args, "sort_desc")) {
        return jsonqt::boolField(args, "sort_desc", false);
    }
    return jsonqt::qstr(args, "dir").trimmed().toLower() == QLatin1String("desc");
}

MusicSort::SortField parseAlbumSortField(const QString &sortKey)
{
    if (sortKey == QLatin1String("title") || sortKey == QLatin1String("album")) {
        return MusicSort::SortField::Title;
    }
    if (sortKey == QLatin1String("year")) {
        return MusicSort::SortField::Year;
    }
    if (sortKey == QLatin1String("date") || sortKey == QLatin1String("added")
        || sortKey == QLatin1String("date_added") || sortKey == QLatin1String("dateadded")) {
        return MusicSort::SortField::DateAdded;
    }
    if (sortKey == QLatin1String("artist") || sortKey == QLatin1String("album_artist")
        || sortKey == QLatin1String("albumartist")) {
        return MusicSort::SortField::AlbumArtist;
    }
    if (sortKey == QLatin1String("rating")) {
        return MusicSort::SortField::Rating;
    }
    if (sortKey == QLatin1String("track_count") || sortKey == QLatin1String("tracks")
        || sortKey == QLatin1String("trackcount")) {
        return MusicSort::SortField::TrackCount;
    }
    return MusicSort::SortField::Year;
}

QString extractFourDigitYear(const QString &dateStr)
{
    const QString trimmed = dateStr.trimmed();
    if (trimmed.size() < 4) return {};
    const QString prefix = trimmed.left(4);
    bool ok = false;
    const int year = prefix.toInt(&ok);
    return (ok && year > 0) ? prefix : QString{};
}

QStringList legacyGroupLabelsForTrack(LibraryReader::Stores &stores, const Track &t, BrowseGroupMode mode)
{
    if (mode == BrowseGroupMode::TrackArtist) {
        const QString artistQ = QString::fromStdString(t.artistName).trimmed();
        const QString name = !artistQ.isEmpty()
            ? artistQ
            : QString::fromStdString(t.albumArtistName).trimmed();
        return {name.isEmpty() ? QStringLiteral("Unknown artist") : name};
    }
    if (mode == BrowseGroupMode::Year) {
        QString year = extractFourDigitYear(QString::fromStdString(t.originalDate));
        if (year.isEmpty()) year = extractFourDigitYear(QString::fromStdString(t.date));
        return {year.isEmpty() ? QStringLiteral("Unknown year") : year};
    }
    if (mode == BrowseGroupMode::Genre) {
        QStringList raw = jsonqt::qstrListFromStd(stores.library.genresForTrack(t.path));
        if (raw.isEmpty()) {
            const auto meta = stores.library.fullMetadata(t.path);
            if (const auto it = meta.tags.find("GENRE"); it != meta.tags.end()) {
                for (const auto &v : it->second) raw.push_back(QString::fromStdString(v));
            }
        }
        QStringList out;
        QSet<QString> seen;
        for (const QString &g : raw) {
            const QString trimmed = g.trimmed();
            const QString folded = trimmed.toLower();
            if (folded.isEmpty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown genre"));
        return out;
    }
    if (mode == BrowseGroupMode::Composer) {
        const auto meta = stores.library.fullMetadata(t.path);
        QStringList out;
        QSet<QString> seen;
        if (const auto it = meta.tags.find("COMPOSER"); it != meta.tags.end()) {
            for (const auto &cRaw : it->second) {
                const QString trimmed = QString::fromStdString(cRaw).trimmed();
                const QString folded = trimmed.toLower();
                if (folded.isEmpty() || seen.contains(folded)) continue;
                seen.insert(folded);
                out.push_back(trimmed);
            }
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown composer"));
        return out;
    }
    const QString albumArtistQ = QString::fromStdString(t.albumArtistName).trimmed();
    const QString aa = !albumArtistQ.isEmpty()
        ? albumArtistQ
        : QString::fromStdString(t.artistName).trimmed();
    return {aa.isEmpty() ? QStringLiteral("Unknown artist") : aa};
}

bool legacyLabelsMatchGroup(const QStringList &labels, const QString &target)
{
    for (const QString &label : labels) {
        if (QString::compare(label, target, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

RuntimeIpcV2::RuntimeIpcV2(AppCore &core)
    : m_core(core)
    , m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_libraryChangedTimer(*m_loop)
    , m_idleMemoryTrimTimer(*m_loop)
    , m_artworkSyncDwellTimer(*m_loop)
    , m_artworkReadyCoalesceTimer(*m_loop)
    , m_artworkObservationFlushTimer(*m_loop)
{
    const auto alive = m_alive.token();
    m_libraryChangedTimer.setSingleShot(true);
    m_libraryChangedTimer.setInterval(10000);
    m_libraryChangedTimer.onTimeout([this, alive]() {
        if (alive.alive()) flushLibraryChanged();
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
    m_telemetry.configureFromEnvironment(QString::fromStdString(AppPaths::stateDir(m_core.m_stores.profile(), false)));
}

RuntimeIpcV2::~RuntimeIpcV2()
{
    m_shuttingDown = true;
    m_telemetry.shutdown();
    m_clientTelemetryStates.clear();
    m_libraryChangedTimer.stop();
    m_idleMemoryTrimTimer.stop();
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

QString RuntimeIpcV2::artworkKeyForTrack(const Track &track)
{
    if (track.hasServiceSource() || !track.extensionArtworkRef.empty() || !track.extensionArtworkSha256.empty()) {
        QString extId;
        if (const auto media = MediaRef::fromUri(track.path)) {
            extId = QString::fromStdString(media->extensionId);
        } else if (track.extensionListing) {
            extId = QString::fromStdString(track.extensionListing->ownerExtension);
        }
        if (!track.extensionArtworkSha256.empty() || !track.extensionArtworkRef.empty()) {
            return QStringLiteral("ext:") + hashHexShort(
                extId + QLatin1Char('|') + QString::fromStdString(track.extensionConnectionId) + QLatin1Char('|')
                + QString::fromStdString(track.extensionArtworkRef) + QLatin1Char('|')
                + QString::fromStdString(track.extensionArtworkSha256));
        }
        return {};
    }
    const QString path = QString::fromStdString(TrackJson::publicPath(track.path));
    if (path.isEmpty()) return {};
    const QString parentDir = QString::fromStdString(TrackJson::publicPath(track.parentDir));
    const QString dir = !parentDir.isEmpty() ? parentDir : absoluteParentDirQ(path);
    if (!dir.isEmpty()) {
        return QStringLiteral("local:") + hashHexShort(dir);
    }
    if (!path.isEmpty()) {
        return QStringLiteral("local:") + hashHexShort(path);
    }
    return {};
}

QString RuntimeIpcV2::artworkTokenForAlbum(const QString &representativeDir, const QString &representativePath,
                                           const QString &selectionKey)
{
    if (!representativeDir.isEmpty()) return QStringLiteral("local:") + hashHexShort(representativeDir);
    if (!representativePath.isEmpty()) return QStringLiteral("local:") + hashHexShort(representativePath);
    if (!selectionKey.isEmpty()) return QStringLiteral("album:") + hashHexShort(selectionKey);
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
    json["source_track"] = jsonqt::jstr(sha256HexQ(muzaiten::native::dumpJsonSafe(identity)));
}

Json RuntimeIpcV2::trackToJson(const Track &track, int index, const TrackJsonContext *ctx)
{
    const QString path = QString::fromStdString(TrackJson::publicPath(track.path));
    const QString rawPathQ = QString::fromStdString(track.path);
    const bool isService = track.hasServiceSource() || isExtensionMedia(track.path);
    QString extId;
    if (const auto media = MediaRef::fromUri(track.path)) {
        extId = QString::fromStdString(media->extensionId);
    } else if (track.extensionListing && !track.extensionListing->ownerExtension.empty()) {
        extId = QString::fromStdString(track.extensionListing->ownerExtension);
    }

    QString parentDir;
    if (!path.isEmpty() && !isService) {
        parentDir = QString::fromStdString(TrackJson::publicPath(track.parentDir));
        if (parentDir.isEmpty()) parentDir = absoluteParentDirQ(path);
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
        const auto it = ctx->preferences->constFind(rawPathQ);
        if (it != ctx->preferences->cend()) {
            if (*it == QLatin1String("like") || *it == QLatin1String("dislike")) {
                preference = jsonqt::jstr(*it);
                corePreferenceKnown = true;
            } else if (*it == QLatin1String("clear")) {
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

    QString effectiveArtworkRef = QString::fromStdString(track.extensionArtworkRef);
    QString effectiveArtworkSha256 = QString::fromStdString(track.extensionArtworkSha256);
    QString effectiveListingId = QString::fromStdString(track.extensionListingId);
    if (isService && effectiveArtworkRef.isEmpty() && ctx && ctx->core) {
        if (const auto hint = ctx->core->lookupCachedExtensionArtwork(
                rawPathQ, QString::fromStdString(track.extensionConnectionId))) {
            effectiveArtworkRef = hint->artworkRef;
            if (effectiveArtworkSha256.isEmpty() && !hint->artworkSha256.isEmpty()) {
                effectiveArtworkSha256 = hint->artworkSha256;
            }
            if (effectiveListingId.isEmpty() && !hint->listingId.isEmpty()) {
                effectiveListingId = hint->listingId;
            }
        }
    }

    QString artworkKey;
    const std::string effectiveArtRefStd = effectiveArtworkRef.toStdString();
    const std::string effectiveArtShaStd = effectiveArtworkSha256.toStdString();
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
        {"path", jsonqt::jstr(path)},
        {"title", track.title.empty() && !path.isEmpty() ? track.filename : track.title},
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
            && ctx->generatedOccurrenceIds->contains(QString::fromStdString(track.queueOccurrenceId)));
    if (isGenerated) {
        json["is_generated"] = true;
    }
    if (ctx && ctx->neverRadioPaths && ctx->neverRadioPaths->contains(rawPathQ)) {
        json["never_radio"] = true;
    }
    if (ctx && ctx->noLearnPaths && ctx->noLearnPaths->contains(rawPathQ)) {
        json["no_learn"] = true;
    }
    if (!parentDir.isEmpty()) json["parent_dir"] = jsonqt::jstr(parentDir);
    if (!extId.isEmpty()) json["extension_id"] = jsonqt::jstr(extId);
    if (!track.extensionConnectionId.empty()) {
        json["extension_connection_id"] = track.extensionConnectionId;
    }
    if (!effectiveArtworkRef.isEmpty()) {
        json["extension_artwork_ref"] = jsonqt::jstr(effectiveArtworkRef);
    }
    if (!effectiveArtworkSha256.isEmpty()) {
        json["extension_artwork_sha256"] = jsonqt::jstr(effectiveArtworkSha256);
    }
    if (!effectiveListingId.isEmpty()) {
        json["listing_id"] = jsonqt::jstr(effectiveListingId);
    }
    if (!track.extensionAlbumKey.empty()) {
        json["extension_album_key"] = track.extensionAlbumKey;
    }
    if (!artworkKey.isEmpty()) json["artwork_key"] = jsonqt::jstr(artworkKey);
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
        if (!jsonqt::hasField(json, "source_file")) addLocalTrackSource(json, track);
        if ((track.localFile && !track.localFile->adHoc && track.localCatalogue)
            || (!m_core.m_catalogueOwner && m_core.m_database && !track.path.empty()
                && !m_core.m_database->trackForPath(track.path).path.empty()))
            json["local_library"] = true;
        return;
    }
    if (!m_core.m_extensions || track.queueOccurrenceId.empty()) return;

    if (track.extensionEntities) {
        const auto session = m_core.m_extensions->readyTrackSession(track, ExtensionCatalogue::capability);
        if (session && track.extensionEntities->extension == session->extension.toStdString()) {
            using enum ExtensionCatalogue::SubjectKind;
            const auto targetFor = [&](const EntityReference &ref, ExtensionCatalogue::SubjectKind kind) -> Json {
                const QString dest = m_core.m_extensions->declaredEntityDestination(*session, {ref, kind});
                if (dest.isEmpty()) return Json::object();
                Json target = trackSessionJson(*session);
                target["type"] = "catalogue-detail";
                target["destination"] = jsonqt::jstr(dest);
                target["service"] = ref.service;
                target["item"] = ref.item;
                target["key"] = ref.key;
                target["kind"] = jsonqt::jstr(subjectKindName(kind));
                return target;
            };
            Json links = Json::object();
            Json artistLinks = Json::array();
            const std::size_t artistCount = track.extensionEntities->artists.size();
            const QString trackArtistQ = QString::fromStdString(track.artistName);
            QStringList fallbackNames;
            if (track.extensionEntities->artistNames.empty() && artistCount > 1 && !track.artistName.empty()) {
                static const QStringList kSeps = {
                    QStringLiteral(" & "),
                    QStringLiteral(", "),
                    QStringLiteral(" feat. "),
                    QStringLiteral(" ft. "),
                };
                for (const auto &sep : kSeps) {
                    const QStringList parts = trackArtistQ.split(sep, Qt::SkipEmptyParts);
                    if (static_cast<std::size_t>(parts.size()) == artistCount) {
                        for (const auto &part : parts) fallbackNames.append(part.trimmed());
                        break;
                    }
                }
            }
            for (std::size_t i = 0; i < artistCount; ++i) {
                Json target = targetFor(track.extensionEntities->artists[i], Artist);
                if (target.empty()) continue;
                if (!jsonqt::hasField(links, "artist"))
                    links["artist"] = target;
                QString name;
                if (i < track.extensionEntities->artistNames.size())
                    name = QString::fromStdString(track.extensionEntities->artistNames[i]).trimmed();
                else if (static_cast<qsizetype>(i) < fallbackNames.size())
                    name = fallbackNames[static_cast<qsizetype>(i)];
                else if (artistCount == 1)
                    name = trackArtistQ.trimmed();
                if (!name.isEmpty())
                    target["name"] = jsonqt::jstr(name);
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
    if (const auto radio = m_core.m_extensions->readyTrackSession(track, QStringLiteral("radio")))
        json["extension_radio"] = trackSessionJson(*radio);
}

Json RuntimeIpcV2::serializeTrack(const Track &track, int index) const
{
    const QHash<QString, QString> prefs = m_core.corePreferencesForTracks({track});
    TrackJsonContext ctx;
    ctx.radioPickPaths = &m_core.m_radioPickPaths;
    ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;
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
        const QString wait = QString::fromStdString(routing->playbackWaitReason(track, route));
        QString kind;
        switch (route.status) {
        case ServiceRouteResult::Status::Routed:
            if (!wait.isEmpty()) kind = QStringLiteral("waiting");
            break;
        case ServiceRouteResult::Status::Ambiguous: kind = QStringLiteral("ambiguous"); break;
        case ServiceRouteResult::Status::ExtensionDisabled: kind = QStringLiteral("extension-disabled"); break;
        case ServiceRouteResult::Status::ConnectionsLoading: kind = QStringLiteral("connections-loading"); break;
        case ServiceRouteResult::Status::AccountNotSignedIn: kind = QStringLiteral("sign-in-required"); break;
        case ServiceRouteResult::Status::ChooseAccount: kind = QStringLiteral("choose-account"); break;
        case ServiceRouteResult::Status::NoProvider: kind = QStringLiteral("no-provider"); break;
        }
        if (!kind.isEmpty()) {
            const QString message = !wait.isEmpty() ? wait
                : !route.message.empty() ? QString::fromStdString(route.message) : QStringLiteral("Playback route unavailable");
            issue = Json{{"kind", jsonqt::jstr(kind)},
                         {"message", muzaiten::SecretRedactor::global().redactString(message.toStdString())}};
        }
    }
    json["route_issue"] = std::move(issue);
}

bool RuntimeIpcV2::pathOverlapsProfile(const QString &candidatePath, const AppPaths::Profile &profile)
{
    try {
        const auto resolved = StorePaths::resolvedPath(candidatePath.toStdString());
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
            alive, [this](quint64 clientId) { onClientDisconnected(clientId); });
        m_ipcOutboundDrainedConn = m_core.m_ipc->clientOutboundDrained.connectScoped(
            alive, [this](quint64 clientId) { onClientOutboundDrained(clientId); });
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
                    if (m_searchWorker != nullptr && !m_shuttingDown) {
                        m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
                    }
                }
                maybeFlushSignedArtworkObservations();
                scheduleIdleMemoryTrim();
            }
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, Json{
                {"running", busy},
                {"scan_pending_fill_count", jsonqt::fieldValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", jsonqt::fieldValue(jobs, "scan_fill_paused")},
                {"scan_settling", jsonqt::fieldValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->fillStateChanged.connectScoped(alive, [this] {
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, Json{
                {"running", m_core.m_scanService->running()},
                {"scan_pending_fill_count", jsonqt::fieldValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", jsonqt::fieldValue(jobs, "scan_fill_paused")},
                {"scan_settling", jsonqt::fieldValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->progress.connectScoped(alive, [this](ScanProgress value) {
            m_lastScanProgress = value;
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_progress"), QStringLiteral("active_jobs")}, Json{
                {"scan_progress", Json{
                    {"enumerated", value.enumerated},
                    {"total", value.total},
                    {"processed", value.processed},
                    {"remaining", value.remaining},
                    {"phase", jsonqt::jstr(value.phase)},
                    {"background", value.background},
                }},
                {"scan_pending_fill_count", jsonqt::fieldValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", jsonqt::fieldValue(jobs, "scan_fill_paused")},
                {"scan_settling", jsonqt::fieldValue(jobs, "scan_settling")},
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
                    if (m_searchWorker != nullptr && !m_shuttingDown) {
                        m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
                    }
                }
                scheduleIdleMemoryTrim();
            }
            maybeFlushSignedArtworkObservations();
            const Json jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_finished"), QStringLiteral("active_jobs")}, Json{
                {"scan_outcome", Json{
                    {"enumerated", value.enumerated},
                    {"indexed", value.indexed},
                    {"skipped", value.skipped},
                    {"canceled", value.canceled},
                    {"background", value.background},
                    {"error", jsonqt::jstr(value.error)},
                }},
                {"scan_pending_fill_count", jsonqt::fieldValue(jobs, "scan_pending_fill_count")},
                {"scan_fill_paused", jsonqt::fieldValue(jobs, "scan_fill_paused")},
                {"scan_settling", jsonqt::fieldValue(jobs, "scan_settling")},
                {"active_jobs", jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->libraryChanged.connectScoped(alive, [this] { notifyLibraryChanged(); }));
        m_nativeConns.push_back(m_core.m_scanService->playlistsChanged.connectScoped(alive, [this] { notifyPlaylistsChanged(); }));
    }
    if (m_core.m_analysisService != nullptr) {
        m_nativeConns.push_back(m_core.m_analysisService->statusChanged.connectScoped(alive, [this](const AnalysisStatus &) {
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, Json{
                {"active_jobs", m_core.ipcActiveJobsJson()},
            });
        }));
    }
    if (m_core.m_importService) {
        m_nativeConns.push_back(m_core.m_importService->mpdFinished.connectScoped(
            alive,
            [this](int imported, const QString &error, bool canceled) {
                m_mpdNotice = canceled ? QStringLiteral("MPD import canceled") : error.isEmpty()
                    ? QStringLiteral("Imported %1 tracks from MPD").arg(imported) : error;
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("mpd_import")},
                    Json{{"message", jsonqt::jstr(m_mpdNotice)}, {"imported", imported}});
            }));
    }
    if (m_core.m_analysisService) {
        m_nativeConns.push_back(m_core.m_analysisService->semanticModelFinished.connectScoped(alive, [this](const QString &error) {
            m_semanticModelNotice = error.isEmpty() ? QStringLiteral("Semantic model download complete") : error;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("semantic_model")},
                Json{{"message", jsonqt::jstr(m_semanticModelNotice)}});
        }));
    }
    if (m_core.m_ratingSyncService != nullptr) {
        m_nativeConns.push_back(m_core.m_ratingSyncService->ratingChanged.connectScoped(
            alive,
            [this](const QString &path, int effectiveRating, bool) {
                notifyRatingChanged(path, effectiveRating);
            }));
        m_nativeConns.push_back(m_core.m_ratingSyncService->albumRatingChanged.connectScoped(alive, [this] {
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
        }));
    }
    if (m_core.m_queueSession != nullptr) {
        m_nativeConns.push_back(m_core.m_queueSession->snapshotsChanged.connectScoped(alive, [this] {
            ++m_playlistsRevision;
            publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("queue_snapshots")});
        }));
        m_nativeConns.push_back(m_core.m_queueSession->playlistItemsChanged.connectScoped(alive, [this] { notifyPlaylistsChanged(); }));
        m_nativeConns.push_back(m_core.m_queueSession->sourceChanged.connectScoped(alive, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("queue_source")});
            }
        }));
    }
    if (m_core.m_extensions != nullptr) {
        m_nativeConns.push_back(m_core.m_extensions->catalogueUpdated.connectScoped(
            alive, [this](const ExtensionCatalogue::Update &update) { onCatalogueUpdated(update); }));
        m_nativeConns.push_back(m_core.m_extensions->catalogueArtworkUpdated.connectScoped(
            alive, [this](const ExtensionArtwork::RouteImage &update) { onCatalogueArtworkUpdated(update); }));
        m_nativeConns.push_back(m_core.m_extensions->extensionsChanged.connectScoped(alive, [this] {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("extensions")});
        }));
        m_nativeConns.push_back(m_core.m_extensions->extensionSettingsChanged.connectScoped(
            alive, [this](const QString &extensionId) {
                publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("settings")},
                                   Json{{"extension_id", jsonqt::jstr(extensionId)}});
            }));
        m_nativeConns.push_back(m_core.m_extensions->signInChanged.connectScoped(
            alive, [this](const QString &extensionId) {
                publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("signin")},
                                   Json{{"extension_id", jsonqt::jstr(extensionId)}});
            }));
        m_nativeConns.push_back(m_core.m_extensions->secretVaultChanged.connectScoped(alive, [this] {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("vault")});
        }));
        m_nativeConns.push_back(m_core.m_extensions->serviceRoutingChanged.connectScoped(
            alive, [this](std::shared_ptr<const ServiceRoutingTable> routing) {
                if (m_libraryReader != nullptr) {
                    m_libraryReader->setServiceRouting(std::move(routing));
                }
                publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("service_routing")});
            }));
    }
    if (m_core.m_player != nullptr) {
        m_nativeConns.push_back(m_core.m_player->radioActiveChanged.connectScoped(alive, [this](bool active) {
            publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_active")},
                               Json{{"active", active}});
        }));
        m_nativeConns.push_back(m_core.m_player->stopAfterChanged.connectScoped(alive, [this] {
            if (m_core.m_player != nullptr
                && m_core.m_player->stopAfterStatus().mode == PlayerCore::StopAfterMode::None) {
                m_stopAfterModeLabel = QStringLiteral("off");
            }
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("stop_after")});
            }
        }));
        m_nativeConns.push_back(m_core.m_player->libraryShufflePercentChanged.connectScoped(alive, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("library_shuffle_percent")});
            }
        }));
        m_nativeConns.push_back(m_core.m_player->radioShufflePercentChanged.connectScoped(alive, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("radio_shuffle_percent")});
            }
        }));
        m_nativeConns.push_back(m_core.m_player->timebaseChanged.connectScoped(alive,
                [this](const muzaiten::TimebaseSnapshot &tb) {
                    if (m_lastPublishedTimebase && *m_lastPublishedTimebase == tb) return;
                    m_lastPublishedTimebase = tb;
                    if (!m_core.m_inIpcCommand) {
                        ++m_core.m_ipcEffectWatermark;
                        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("timebase")});
                    }
                }));

        auto publishPlaybackError = [this](const QString &playInstanceId, const QString &stateName,
                                           const QString &code, const QString &rawMessage) {
            QString redacted = QString::fromStdString(
                muzaiten::SecretRedactor::global().redactString(rawMessage.toStdString())).trimmed();
            if (redacted.isEmpty()) {
                redacted = !code.isEmpty() ? code : QStringLiteral("Playback failed");
            }
            if (!playInstanceId.isEmpty() && playInstanceId == m_lastPublishedFailedInstanceId
                && redacted == m_lastPublishedFailedMessage) {
                return;
            }
            m_lastPublishedFailedInstanceId = playInstanceId;
            m_lastPublishedFailedMessage = redacted;
            const quint64 noticeId = ++m_nextNoticeId;
            Json payload{
                {"event", "playback_error"},
                {"notice_id", static_cast<qint64>(noticeId)},
                {"play_instance_id", jsonqt::jstr(playInstanceId)},
                {"state", jsonqt::jstr(stateName)},
                {"severity", "error"},
                {"message", jsonqt::jstr(redacted)},
                {"timeout_ms", 7500},
            };
            if (!code.isEmpty()) payload["code"] = jsonqt::jstr(code);
            publishDomainEvent(QStringLiteral("playback"),
                               {QStringLiteral("play_instance"), QStringLiteral("playback_error")}, payload);
            publishDomainEvent(QStringLiteral("notices"),
                               {QStringLiteral("notice"), QStringLiteral("playback_error")}, payload);
        };

        m_nativeConns.push_back(m_core.m_player->playInstanceFailed.connectScoped(alive,
                [publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                       const std::string &errorCode, const std::string &errorMessage) {
                    publishPlaybackError(QString::fromStdString(playInstanceId), QStringLiteral("refused"),
                                         QString::fromStdString(errorCode), QString::fromStdString(errorMessage));
                }));
        m_nativeConns.push_back(m_core.m_player->playInstanceChanged.connectScoped(alive,
                [this, publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                             muzaiten::PlayInstanceState state,
                                             const std::string &occurrenceId) {
                    Q_UNUSED(occurrenceId);
                    const QString qId = QString::fromStdString(playInstanceId);
                    if (state == muzaiten::PlayInstanceState::Pending
                        || state == muzaiten::PlayInstanceState::Audible) {
                        if (qId != m_lastPublishedFailedInstanceId) {
                            m_lastPublishedFailedInstanceId.clear();
                            m_lastPublishedFailedMessage.clear();
                        }
                        return;
                    }
                    if (state == muzaiten::PlayInstanceState::Refused && m_core.m_player != nullptr) {
                        const QString errMsg = QString::fromStdString(m_core.m_player->playbackErrorMessage());
                        const QString errCode = QString::fromStdString(m_core.m_player->playbackErrorCode());
                        if (!errMsg.isEmpty() || !errCode.isEmpty()) {
                            publishPlaybackError(qId, playInstanceStateName(state), errCode, errMsg);
                        }
                    }
                }));
        m_nativeConns.push_back(m_core.m_player->playbackStallChanged.connectScoped(alive,
                [this, publishPlaybackError] {
                    const QString reason = QString::fromStdString(
                        muzaiten::SecretRedactor::global().redactString(
                            QString::fromStdString(m_core.m_player->playbackStallReason()).trimmed().toStdString()));
                    const QString occurrence = reason.isEmpty()
                        ? QString{}
                        : QString::fromStdString(m_core.m_player->currentOccurrenceId());
                    if (reason == m_lastPublishedStallReason && occurrence == m_lastPublishedStalledOccurrence) return;
                    m_lastPublishedStallReason = reason;
                    m_lastPublishedStalledOccurrence = occurrence;
                    publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("stall")}, Json{
                        {"event", "playback_stall_changed"},
                        {"stalled_occurrence_id", jsonqt::jstr(occurrence)},
                        {"stall_message", jsonqt::jstr(reason)},
                    });
                    if (!reason.isEmpty()) {
                        publishPlaybackError(QString::fromStdString(m_core.m_player->playInstanceId()),
                                             QStringLiteral("stalled"),
                                             QStringLiteral("playback_stalled"), reason);
                    }
                }));
        const auto publishSkippedTrack = [this](const Track &track, const QString &reason, const QString &code) {
            const QString redacted = QString::fromStdString(
                muzaiten::SecretRedactor::global().redactString(reason.toStdString())).trimmed();
            publishDomainEvent(QStringLiteral("notices"), {QStringLiteral("notice")}, Json{
                {"event", "track_skipped"},
                {"notice_id", static_cast<qint64>(++m_nextNoticeId)},
                {"occurrence_id", track.queueOccurrenceId},
                {"severity", "warning"},
                {"code", jsonqt::jstr(code)},
                {"message", jsonqt::jstr(redacted.isEmpty() ? QStringLiteral("Track skipped")
                    : QStringLiteral("Track skipped: %1").arg(redacted))},
                {"timeout_ms", 7500},
            });
        };
        m_nativeConns.push_back(m_core.m_player->trackStartSkipped.connectScoped(
            alive, [publishSkippedTrack](const Track &track, const std::string &reason, std::string code) {
                publishSkippedTrack(track, QString::fromStdString(reason), QString::fromStdString(code));
            }));
        m_nativeConns.push_back(m_core.m_player->trackUnresolvable.connectScoped(alive, [publishSkippedTrack](const Track &track) {
            publishSkippedTrack(track, QStringLiteral("Track path could not be resolved"), QStringLiteral("unresolvable"));
        }));
        m_nativeConns.push_back(m_core.m_player->queueTracksChanged.connectScoped(alive, [this](const std::vector<int> &) {
            if (!m_core.m_inIpcCommand)
                publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("queue_tracks")});
        }));
        m_nativeConns.push_back(m_core.m_player->playNextRangeChanged.connectScoped(alive, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("play_next_insert_index")});
            }
        }));
    }
    if (m_core.m_playback != nullptr) {
        m_nativeConns.push_back(m_core.m_playback->outputStatusChanged.connectScoped(alive, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("output")});
            }
        }));
    }
    m_nativeConns.push_back(m_core.notice.connectScoped(alive, [this](QString message, int timeoutMs) {
        const QString redacted = QString::fromStdString(
            muzaiten::SecretRedactor::global().redactString(message.toStdString())).trimmed();
        if (redacted.isEmpty()) return;
        const QString severity = inferNoticeSeverity(redacted);
        const int effectiveTimeoutMs = timeoutMs > 0
            ? timeoutMs
            : (severity == QLatin1String("error") ? 7000 : 4000);
        const quint64 noticeId = ++m_nextNoticeId;
        const Json payload{
            {"event", "notice"},
            {"notice_id", static_cast<qint64>(noticeId)},
            {"message", jsonqt::jstr(redacted)},
            {"timeout_ms", effectiveTimeoutMs},
            {"severity", jsonqt::jstr(severity)},
        };
        publishDomainEvent(QStringLiteral("notices"), {QStringLiteral("notice")}, payload);
        if (isPlaybackNoticeMessage(redacted)) {
            publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("notice")}, payload);
        }
    }));
    m_nativeConns.push_back(m_core.radioLoadingChanged.connectScoped(alive, [this](bool loading) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_loading")},
                           Json{{"loading", loading}});
    }));
    m_nativeConns.push_back(m_core.dynamicQueueStateChanged.connectScoped(alive, [this]() {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("dynamic_queue")}, Json{
            {"dynamic_queue_has_more", m_core.dynamicQueueHasMore()},
            {"dynamic_queue_loading", m_core.dynamicQueueLoading()},
            {"dynamic_queue_generated", m_core.dynamicQueueIsGenerated()},
            {"queue_continuation_kind", jsonqt::jstr(m_core.queueContinuationKind())},
            {"queue_can_generate", m_core.queueCanGenerate()},
            {"queue_autoplay_source", jsonqt::jstr(m_core.queueAutoplaySource())},
            {"queue_autoplay_source_id", jsonqt::jstr(m_core.queueAutoplaySourceId())},
            {"queue_autoplay_preference", jsonqt::jstr(m_core.queueAutoplayPreference())},
            {"queue_autoplay_label", jsonqt::jstr(m_core.queueAutoplayLabel())},
            {"queue_autoplay_reason", jsonqt::jstr(m_core.queueAutoplayReason())},
            {"queue_autoplay_sources", m_core.queueAutoplaySourcesJson()},
            {"queue_autoplay_run", jsonqt::jstr(m_core.queueAutoplayRun())},
            {"queue_generated_start_index", m_core.queueGeneratedStartIndex()},
            {"status", m_core.ipcStatus()},
        });
    }));
    m_nativeConns.push_back(m_core.featureIndexMaintenanceStarted.connectScoped(alive, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.featureIndexMaintenanceFinished.connectScoped(alive, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.queueAutoplayChanged.connectScoped(alive, [this](bool) {
        if (!m_core.m_inIpcCommand) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("autoplay")});
        }
    }));
    m_nativeConns.push_back(m_core.backfillStatusChanged.connectScoped(alive, [this] {
        publishDomainEvent(QStringLiteral("scrobble"),
                           {QStringLiteral("backfill"), QStringLiteral("active_jobs")}, Json{
            {"active_jobs", m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.scrobbleCredentialsChanged.connectScoped(alive, [this](const QString &id) {
        if (!id.isEmpty()) {
            m_scrobbleLastErrors.remove(id);
            m_scrobbleLastTestStatus.remove(id);
            m_scrobbleHealth.remove(id);
        }
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")},
                           Json{{"destination_id", jsonqt::jstr(id)}});
    }));
    m_nativeConns.push_back(m_core.scrobbleDestinationDisabled.connectScoped(alive, [this](const QString &id, const QString &message) {
        if (!id.isEmpty() && !message.isEmpty()) {
            m_scrobbleLastErrors.insert(id, message);
        }
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_disabled")},
                           Json{{"destination_id", jsonqt::jstr(id)}});
    }));
    if (m_core.m_listenBrainzHub != nullptr) {
        m_nativeConns.push_back(m_core.m_listenBrainzHub->backlogProcessed.connectScoped(
            alive, [this](const std::string &id, int, int, int) {
                publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")},
                                   Json{{"destination_id", id}});
            }));
        m_nativeConns.push_back(m_core.m_listenBrainzHub->submissionFailed.connectScoped(
            alive, [this](const std::string &id, const std::string &message) {
                if (!id.empty()) m_scrobbleLastErrors.insert(QString::fromStdString(id), QString::fromStdString(message));
            }));
        m_nativeConns.push_back(m_core.m_listenBrainzHub->disabledAfterFailures.connectScoped(
            alive, [this](const std::string &id, const std::string &message) {
                if (!id.empty()) m_scrobbleLastErrors.insert(QString::fromStdString(id), QString::fromStdString(message));
            }));
    }
    if (m_core.m_lastFmScrobbler != nullptr) {
        auto *mainLoop = &muzaiten::native::EventLoop::requireCurrent();
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->backlogProcessed.connectScoped(
            [this, mainLoop, alive](int, int, int) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this] {
                    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")},
                                       Json{{"destination_id", ScrobbleDestinationConfig::lastFmId()}});
                });
            }));
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->submissionFailed.connectScoped(
            [this, mainLoop, alive](const std::string &message) {
                const QString qMsg = QString::fromStdString(message);
                muzaiten::native::postGuarded(*mainLoop, alive, [this, qMsg] {
                    m_scrobbleLastErrors.insert(QString::fromStdString(ScrobbleDestinationConfig::lastFmId()), qMsg);
                });
            }));
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->disabledAfterFailures.connectScoped(
            [this, mainLoop, alive](const std::string &message) {
                const QString qMsg = QString::fromStdString(message);
                muzaiten::native::postGuarded(*mainLoop, alive, [this, qMsg] {
                    m_scrobbleLastErrors.insert(QString::fromStdString(ScrobbleDestinationConfig::lastFmId()), qMsg);
                });
            }));
    }
    if (m_core.m_recoveryFolder != nullptr) {
        m_nativeConns.push_back(m_core.m_recoveryFolder->changed.connectScoped(alive, [this] {
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
        }));
    }

    onCoreCatalogueBound();
}

void RuntimeIpcV2::onCoreCatalogueBound()
{
    ++m_artworkGeneration;
    invalidateArtworkSync();
    resetArtworkEvidence();
    resetArtworkSyncCoreReader();
    m_playlistHistory.clear();
    m_playlistImportPreviews.clear();
    // DomainCoordinator holds a single observer slot per change category;
    // RuntimeHost owns those slots and forwards Core notifications to AppCore.
}

void RuntimeIpcV2::notifyCoreRatingsChanged()
{
    ++m_libraryRevision;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("ratings")});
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
    m_libraryChangedTimer.stop();
    m_idleMemoryTrimTimer.stop();
    m_libraryChangedPending = false;
    m_deferredSearchRebuildAfterScan = false;
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    m_pendingSearchQueries.clear();
    m_activeCatalogueArtwork.clear();
    m_queuedCatalogueArtwork.clear();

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
    if (const QByteArray override = qgetenv("MZT_RUNTIME_IDLE_TRIM_MS"); !override.isEmpty()) {
        bool ok = false;
        const int parsed = override.toInt(&ok);
        if (ok) delayMs = std::clamp(parsed, 20, 600000);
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
    m_core.trimMemoryCaches();
    if (m_searchWorker != nullptr) {
        m_searchWorker->post([w = m_searchWorker]() { w->releaseIdleMemory(); });
    }
    if (m_artworkSyncCoreReader) {
        m_artworkSyncCoreReader->shrinkMemory();
    }
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
}

LibraryReader *RuntimeIpcV2::ensureLibraryReader()
{
    scheduleIdleMemoryTrim();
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
    if (m_core.m_scanService != nullptr && m_core.m_scanService->running()) {
        m_libraryReader->setScanRunning(true);
    }
    return m_libraryReader.get();
}

Search::SearchWorker *RuntimeIpcV2::ensureSearchWorker()
{
    scheduleIdleMemoryTrim();
    if (m_searchWorker != nullptr) return m_searchWorker;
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
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_loaded")}, Json{
                {"index_state", jsonqt::jstr(searchIndexStateName())},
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
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_refreshed")}, Json{
                {"index_state", jsonqt::jstr(searchIndexStateName())},
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });
    m_searchWorker->indexError.connect(alive, [this, ownerLoop, alive](const std::string &err) {
        const QString qErr = QString::fromStdString(err);
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, qErr]() {
            m_searchLastError = qErr;
            m_searchState = SearchIndexState::Error;
            flushPendingSearchRequests();
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_error")}, Json{
                {"index_state", jsonqt::jstr(searchIndexStateName())},
                {"last_error", jsonqt::jstr(qErr)},
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });
    m_searchWorker->ratingsUpdated.connect(alive, [this, ownerLoop, alive]() {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this]() {
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ratings_updated")}, Json{
                {"indexed_tracks", m_indexedTracks},
            });
        });
    });

    m_searchState = SearchIndexState::Loading;
    runner->thread = std::jthread([runner]() {
        runner->loop.run();
        runner->worker.reset();
        auto exitCb = std::move(runner->onExit);
        if (exitCb) exitCb();
    });
    refreshSearchRanking();
    m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
    return m_searchWorker;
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
        cfg.fixedBudgetBytes = std::max<qint64>(
            0, QString::fromStdString(m_core.m_state->setting("artwork.cacheBudgetBytes")).toLongLong());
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
    for (const auto id : m_artworkSyncClients.keys()) {
        const auto client = m_artworkSyncClients.constFind(id);
        if (client == m_artworkSyncClients.cend()) continue;
        Json keys = Json::array();
        const auto &dirs = client->localDirectories;
        for (auto it = dirs.cbegin(); it != dirs.cend(); ++it)
            if (changed.contains(it.value().toStdString())) keys.push_back(jsonqt::jstr(it.key()));
        if (!keys.empty()) m_core.m_ipc->sendEventToClient(id, Json{
            {"type", "artwork-sources-changed"},
            {"keys", std::move(keys)},
        });
    }
}

QString RuntimeIpcV2::searchIndexStateName() const
{
    switch (m_searchState) {
    case SearchIndexState::Cold: return QStringLiteral("cold");
    case SearchIndexState::Loading: return QStringLiteral("loading");
    case SearchIndexState::Ready: return QStringLiteral("ready");
    case SearchIndexState::Refreshing: return QStringLiteral("refreshing");
    case SearchIndexState::Error: return QStringLiteral("error");
    }
    return QStringLiteral("cold");
}

void RuntimeIpcV2::flushLibraryChanged()
{
    m_libraryChangedTimer.stop();
    m_idleMemoryTrimTimer.stop();
    m_libraryChangedPending = false;
    if (m_shuttingDown) return;
    ++m_libraryRevision;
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
        if (m_searchWorker != nullptr && !m_shuttingDown) {
            m_searchWorker->post([w = m_searchWorker]() { w->buildIndex(); });
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("library")}, Json{
        {"library_revision", static_cast<qint64>(m_libraryRevision)},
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
    const quint64 clientId = m_core.m_ipc != nullptr ? m_core.m_ipc->currentIpcClientId() : 0;
    const auto key = qMakePair(clientId, static_cast<int>(kind));
    auto &slot = m_libraryReadSlots[key];
    if (!slot.guard) {
        slot.guard = std::make_shared<muzaiten::native::AliveGuard>();
    }
    const Async::Revision rev = ++slot.revision;
    return {slot.guard->token(), rev};
}

void RuntimeIpcV2::notifyCurrentTrackChanged(const Track &track)
{
    const QString id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    m_lastPublishedDurationMs = track.durationMs > 0 ? track.durationMs : -1;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {
            QStringLiteral("current_track"),
            QStringLiteral("artwork"),
            QStringLiteral("duration"),
        });
    }
}

void RuntimeIpcV2::notifyCurrentTrackUpdated(const Track &track)
{
    const QString id = artworkKeyForTrack(track);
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
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {
            QStringLiteral("current_track"),
            QStringLiteral("duration"),
        });
    }
}

void RuntimeIpcV2::notifyDurationChanged(qint64 durationMs)
{
    if (durationMs <= 0) return;
    if (m_lastPublishedDurationMs >= 0 && std::abs(durationMs - m_lastPublishedDurationMs) < 50) {
        return;
    }
    m_lastPublishedDurationMs = durationMs;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("duration")});
    }
}

void RuntimeIpcV2::notifyPlaylistsChanged()
{
    ++m_playlistsRevision;
    publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("playlists")}, Json{
        {"playlists_revision", static_cast<qint64>(m_playlistsRevision)},
    });
}

void RuntimeIpcV2::notifyRatingChanged(const QString &path, int effectiveRating, const QString &recordingSubject,
                                       const QString &extensionConnectionId)
{
    ++m_libraryRevision;
    const std::string pathStd = path.toStdString();
    const std::string recordingStd = recordingSubject.toStdString();
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        m_searchWorker->post([w = m_searchWorker, pathStd, effectiveRating, recordingStd]() {
            w->updateTrackRating(pathStd, effectiveRating, recordingStd, /*persistCache=*/true);
        });
    }
    Json payload{
        {"path", TrackJson::publicPath(pathStd)},
        {"effective_rating",
         effectiveRating < 0 ? Json(nullptr) : Json(effectiveRating)},
    };
    if (!extensionConnectionId.isEmpty()) {
        payload["extension_connection_id"] = jsonqt::jstr(extensionConnectionId);
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("rating")}, payload);
}


QString RuntimeIpcV2::currentArtworkKey() const
{
    if (m_core.m_player != nullptr) {
        const QString liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return liveId;
        }
    }
    if (!m_currentArtworkKey.isEmpty()) return m_currentArtworkKey;
    if (m_core.m_player != nullptr) {
        return artworkKeyForTrack(m_core.m_player->currentTrack());
    }
    return {};
}

QString RuntimeIpcV2::currentArtworkPath() const
{
    if (m_core.m_player != nullptr) {
        const QString liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return {};
        }
    }
    if (!m_currentArtworkPath.isEmpty() && pathExistsQ(m_currentArtworkPath)) {
        return m_currentArtworkPath;
    }
    return {};
}

void RuntimeIpcV2::publishDomainEvent(const QString &domain, const QStringList &changedKeys, const Json &extra)
{
    if (m_shuttingDown || m_core.m_ipc == nullptr) return;
    ++m_core.m_ipcEffectWatermark;
    Json payload = extra.is_object() ? extra : Json::object();
    payload["type"] = "delta";
    payload["domain"] = jsonqt::jstr(domain);
    payload["revision"] = static_cast<qint64>(m_core.m_ipcEffectWatermark);
    payload["effect_watermark"] = static_cast<qint64>(m_core.m_ipcEffectWatermark);
    payload["changed_keys"] = jsonqt::toJsonStringArray(changedKeys);
    m_core.m_ipc->publishEvent(domain.toStdString(), m_core.m_ipcEffectWatermark, payload);
}

std::optional<Json> RuntimeIpcV2::dispatch(const QString &command, const Json &args,
                                           const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);

    bool matched = true;
    Json result = [&]() -> Json {
    // Library
    if (command == QLatin1String("library-artists")) return handleLibraryArtists(args);
    if (command == QLatin1String("library-albums")) return handleLibraryAlbums(args);
    if (command == QLatin1String("library-tracks")) return handleLibraryTracks(args);
    if (command == QLatin1String("library-track-details")) return handleLibraryTrackDetails(args);
    if (command == QLatin1String("library-roots-list")) return handleLibraryRootsList();
    if (command == QLatin1String("library-roots-add")) return handleLibraryRootsAdd(args);
    if (command == QLatin1String("library-roots-remove")) return handleLibraryRootsRemove(args);
    if (command == QLatin1String("library-link-roots-list")) return handleLibraryLinkRootsList();
    if (command == QLatin1String("library-link-roots-apply")) return handleLibraryLinkRootsApply(args);
    if (command == QLatin1String("library-mpd")) return handleMpdSource(args);
    if (command == QLatin1String("library-remove-missing")) return handleRemoveMissing();
    if (command == QLatin1String("library-scan-config")) return handleLibraryScanConfig(args);
    if (command == QLatin1String("library-scan-start")) return handleLibraryScanStart(args);
    if (command == QLatin1String("library-scan-status")) return handleLibraryScanStatus();
    if (command == QLatin1String("library-scan-cancel")) return handleLibraryScanCancel();
    if (command == QLatin1String("library-scan-resume")) return handleLibraryScanResume();
    if (command == QLatin1String("library-scan-discard")) return handleLibraryScanDiscard();

    // Search
    if (command == QLatin1String("search-query")) return handleSearchQuery(args, /*legacyShape=*/false);
    if (command == QLatin1String("search")) return handleSearchQuery(args, /*legacyShape=*/true);
    if (command == QLatin1String("search-status")) return handleSearchStatus();
    if (command == QLatin1String("search-rebuild")) return handleSearchRebuild();

    // Artwork
    if (command == QLatin1String("artwork-resolve")) return handleArtworkResolve(args);
    if (command == QLatin1String("artwork-sync")) return handleArtworkSync(args);
    if (command == QLatin1String("artwork-cache-status")) return handleArtworkCacheStatus();
    if (command == QLatin1String("artwork-cache-set-budget")) return handleArtworkCacheSetBudget(args);
    if (command == QLatin1String("artwork-cache-clear")) return handleArtworkCacheClear();

    // Debug Telemetry & Side-Effect-Free Artwork Explain
    if (command == QLatin1String("debug-telemetry-status")) return handleDebugTelemetryStatus();
    if (command == QLatin1String("debug-telemetry-set")) return handleDebugTelemetrySet(args);
    if (command == QLatin1String("debug-telemetry-client-state")) return handleDebugTelemetryClientState(args);
    if (command == QLatin1String("debug-telemetry-explain-artwork")) return handleDebugTelemetryExplainArtwork(args);

    // Queue & Transport extras
    if (command == QLatin1String("queue-play-next")) return handleQueuePlayNext(args, effectiveActor);
    if (command == QLatin1String("queue-deduplicate")) return handleQueueDeduplicate(effectiveActor);
    if (command == QLatin1String("queue-collapse-play-next")) return handleQueueCollapsePlayNext();
    if (command == QLatin1String("queue-set-autoplay")) return handleQueueSetAutoplay(args);
    if (command == QLatin1String("queue-set-autoplay-source")) return handleQueueSetAutoplaySource(args);
    if (command == QLatin1String("queue-play-config")) return handleQueuePlayConfig(args);
    if (command == QLatin1String("queue-set-live-mirror")) return handleQueueSetLiveMirror(args);
    if (command == QLatin1String("queue-load-more")) return handleQueueLoadMore(args);
    if (command == QLatin1String("queue-playlist-diff")) return handleQueuePlaylistDiff(args);
    if (command == QLatin1String("observed-diff")) return handleObservedDiff(args, effectiveActor);
    if (command == QLatin1String("queue-playlist-remote")) return handleQueuePlaylistRemote(args);
    if (command == QLatin1String("queue-playlist-edit-diff")) return handleQueuePlaylistDiff(args, effectiveActor, true);
    if (command == QLatin1String("queue-playlist-sync")) return handleQueuePlaylistSync(args, effectiveActor);
    if (command == QLatin1String("stop-after-status")) return handleStopAfterStatus();
    if (command == QLatin1String("stop-after-set")) return handleStopAfterSet(args);
    if (command == QLatin1String("shuffle-percent")) return handleShufflePercent(args);

    // Output / Playback Profile & Playback Resume
    if (command == QLatin1String("playback-spectrum")) return handlePlaybackSpectrum(args);
    if (command == QLatin1String("audio-profile-status")) return handleAudioProfileStatus();
    if (command == QLatin1String("audio-profile-set")) return handleAudioProfileSet(args);
    if (command == QLatin1String("audio-device-takeover")) return handleAudioDeviceTakeover(args);
    if (command == QLatin1String("audio-device-release")) return handleAudioDeviceRelease(args);
    if (command == QLatin1String("playback-resume-status")) return handlePlaybackResumeStatus();
    if (command == QLatin1String("playback-resume-apply")) return handlePlaybackResumeApply(args);

    // Playlists & Auto-saved Queue Snapshots
    if (command == QLatin1String("observed-playlists")) return handleObservedPlaylists(args, effectiveActor);
    if (command == QLatin1String("playlists-list")) return handlePlaylistsList(args);
    if (command == QLatin1String("playlist-tracks")) return handlePlaylistTracks(args);
    if (command == QLatin1String("playlist-create")) return handlePlaylistCreate(args);
    if (command == QLatin1String("playlist-rename")) return handlePlaylistRename(args);
    if (command == QLatin1String("playlist-delete")) return handlePlaylistDelete(args);
    if (command == QLatin1String("playlist-add-items")
        || command == QLatin1String("playlist-remove-items")
        || command == QLatin1String("playlist-reorder-items")
        || command == QLatin1String("playlist-move-items")
        || command == QLatin1String("playlist-insert-items")
        || command == QLatin1String("playlist-edit-match")
        || command == QLatin1String("playlist-edit-comment")
        || command == QLatin1String("playlist-resolve-multi-matches")
        || command == QLatin1String("playlist-remove-missing")
        || command == QLatin1String("playlist-remove-duplicates")
        || command == QLatin1String("playlist-undo")
        || command == QLatin1String("playlist-redo")
        || command == QLatin1String("playlist-export"))
        return handlePlaylistEdit(command, args, effectiveActor);
    if (command == QLatin1String("playlist-play")) return handlePlaylistPlayOrEnqueue(args, /*play=*/true, effectiveActor);
    if (command == QLatin1String("playlist-enqueue")) return handlePlaylistPlayOrEnqueue(args, /*play=*/false, effectiveActor);
    if (command == QLatin1String("playlist-import-file")) return handlePlaylistImportFile(args);
    if (command == QLatin1String("queue-snapshots-list")) return handleQueueSnapshotsList();
    if (command == QLatin1String("queue-snapshot-tracks")) return handleQueueSnapshotTracks(args);
    if (command == QLatin1String("queue-snapshot-restore")) return handleQueueSnapshotRestore(args);
    if (command == QLatin1String("queue-snapshot-merge")) {
        const QString key = jsonqt::qstr(args, "key");
        if (key.isEmpty()) return makeError(QStringLiteral("Choose a saved queue"), QStringLiteral("invalid-request"));
        if (!m_core.m_queueSession) return makeError(QStringLiteral("Queue session is unavailable"));
        const auto snapshot = m_core.m_queueSession->queueSnapshotByKey(key);
        if (snapshot.empty()) return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
        const int added = m_core.m_queueSession->mergeSnapshot(snapshot, effectiveActor);
        if (added <= 0) return makeError(QStringLiteral("Saved queue has no tracks to add"), QStringLiteral("empty-queue"));
        return Json{{"added", added}, {"status", m_core.ipcStatus()}};
    }
    if (command == QLatin1String("queue-snapshot-save-as")) return handleQueueSnapshotSaveAs(args);
    if (command == QLatin1String("queue-snapshots-remove")) return handleQueueSnapshotsRemove(args);

    // Files
    if (command == QLatin1String("files-roots")) return handleFilesRoots();
    if (command == QLatin1String("files-list")) return handleFilesList(args);
    if (command == QLatin1String("files-import-directory")) return handleFilesImportDirectory(args);

    // History & Scrobblers
    if (command == QLatin1String("history-list")) return handleHistoryList(args);
    if (command == QLatin1String("history-stats")) return handleHistoryStats();
    if (command == QLatin1String("history-scrobble-selected")) return handleHistoryScrobbleSelected(args);
    if (command == QLatin1String("history-forget-behavior")) return handleHistoryForgetBehavior(args);
    if (command == QLatin1String("scrobblers-status")) return handleScrobblersStatus();
    if (command == QLatin1String("scrobblers-set-offline")) return handleScrobblersSetOffline(args);
    if (command == QLatin1String("scrobblers-set-threshold")) return handleScrobblersSetThreshold(args);
    if (command == QLatin1String("scrobbler-retry-pending")) return handleScrobblerRetryPending(args);
    if (command == QLatin1String("scrobbler-clear-backlog")) return handleScrobblerClearBacklog(args);
    if (command == QLatin1String("scrobbler-set-enabled")) return handleScrobblerSetEnabled(args);
    if (command == QLatin1String("scrobbler-add")) return handleScrobblerAdd(args);
    if (command == QLatin1String("scrobbler-remove")) return handleScrobblerRemove(args);
    if (command == QLatin1String("scrobbler-credentials-set")) return handleScrobblerCredentialsSet(args);
    if (command == QLatin1String("scrobbler-credential-action")) return handleScrobblerCredentialAction(args);
    if (command == QLatin1String("scrobbler-test")) return handleScrobblerTest(args);
    if (command == QLatin1String("scrobbler-lastfm-auth-begin")) return handleScrobblerLastFmAuthBegin(args);
    if (command == QLatin1String("scrobbler-backfill-start")) return handleScrobblerBackfillStart(args);
    if (command == QLatin1String("scrobbler-backfill-cancel")) return handleScrobblerBackfillCancel();
    if (command == QLatin1String("scrobbler-backfill-reset")) return handleScrobblerBackfillReset(args);

    // Rating / Flags
    if (command == QLatin1String("rating-tags-sync")) return handleRatingTagsSync(args);
    if (command == QLatin1String("rating-review-list")) return handleRatingReview(args, false);
    if (command == QLatin1String("rating-review-resolve")) return handleRatingReview(args, true);
    if (command == QLatin1String("personal-annotation-inspect")) return handlePersonalAnnotation(args, false);
    if (command == QLatin1String("personal-annotation-clear-rating"))
        return handlePersonalAnnotation(args, false, true);
    if (command == QLatin1String("personal-annotation-resolve")) return handlePersonalAnnotation(args, true);
    if (command == QLatin1String("duplicate-copies-list")) return handleDuplicateCopies(args, false);
    if (command == QLatin1String("duplicate-copy-pin")) return handleDuplicateCopies(args, true);
    if (command == QLatin1String("rate-album")) return handleRateAlbum(args);
    if (command == QLatin1String("track-flags-get")) return handleTrackFlagsGet(args);
    if (command == QLatin1String("track-flags-set")) return handleTrackFlagsSet(args);

    // Extensions Catalogue
    if (command == QLatin1String("extension-catalogue-open")) return handleExtensionCatalogueOpen(args);
    if (command == QLatin1String("extension-catalogue-browse")) return handleExtensionCatalogueBrowse(args);
    if (command == QLatin1String("extension-catalogue-search")) return handleExtensionCatalogueSearch(args);
    if (command == QLatin1String("extension-catalogue-detail")) return handleExtensionCatalogueDetail(args);
    if (command == QLatin1String("extension-catalogue-close")) return handleExtensionCatalogueClose(args);
    if (command == QLatin1String("extension-catalogue-action")) return handleExtensionCatalogueAction(args);
    if (command == QLatin1String("extension-catalogue-direct-action")) return handleExtensionCatalogueDirectAction(args);
    if (command == QLatin1String("extension-accounts-list")) return handleExtensionAccountsList(args);
    if (command == QLatin1String("extension-account-switch")) return handleExtensionAccountSwitch(args);

    // Extension Sign-In & Secret Vault
    if (command == QLatin1String("extension-management-options")) return handleExtensionManagementOptions(args);
    if (command == QLatin1String("extension-capability-grant")) return handleExtensionCapabilityGrant(args);
    if (command == QLatin1String("extension-settings-get")) return handleExtensionSettingsGet(args);
    if (command == QLatin1String("extension-settings-set")) return handleExtensionSettingsSet(args);
    if (command == QLatin1String("extension-credentials-copy")) return handleExtensionCredentialsCopy(args);
    if (command == QLatin1String("extension-signin-begin")) return handleExtensionSignInBegin(args);
    if (command == QLatin1String("extension-signin-view")) return handleExtensionSignInView(args);
    if (command == QLatin1String("extension-signin-answer")) return handleExtensionSignInAnswer(args);
    if (command == QLatin1String("extension-signin-launch")) return handleExtensionSignInLaunch(args);
    if (command == QLatin1String("extension-signin-cancel")) return handleExtensionSignInCancel(args);
    if (command == QLatin1String("extension-vault-status")) return handleExtensionVaultStatus();
    if (command == QLatin1String("extension-vault-select-backend")) return handleExtensionVaultSelectBackend(args);
    if (command == QLatin1String("extension-vault-open")) return handleExtensionVaultOpen(args);
    if (command == QLatin1String("extension-vault-lock")) return handleExtensionVaultLock();

    // Radio, Taste, Ranking, Genre Curation
    if (command == QLatin1String("extension-radio-start")) return handleExtensionRadioStart(args, effectiveActor);
    if (command == QLatin1String("radio-status")) return handleRadioStatus();
    if (command == QLatin1String("radio-toggle")) return handleRadioToggle(args);
    if (command == QLatin1String("radio-refresh")) return handleRadioRefresh(args);
    if (command == QLatin1String("radio-config-set")) return handleRadioConfigSet(args);
    if (command == QLatin1String("radio-profiles-list")) return handleRadioProfilesList();
    if (command == QLatin1String("radio-profile-edit")) return handleRadioProfileEdit(args);
    if (command == QLatin1String("radio-profile-exchange")) return handleRadioProfileExchange(args);
    if (command == QLatin1String("radio-profile-select")) return handleRadioProfileSelect(args);
    if (command == QLatin1String("radio-profile-undo")) return handleRadioProfileUndo();
    if (command == QLatin1String("radio-profile-redo")) return handleRadioProfileRedo();
    if (command == QLatin1String("taste-profile-status")) return handleTasteProfileStatus();
    if (command == QLatin1String("taste-profile-exclude")) return handleTasteProfileExclude(args);
    if (command == QLatin1String("ranking-config-get")) return handleRankingConfigGet();
    if (command == QLatin1String("ranking-config-set")) return handleRankingConfigSet(args);
    if (command == QLatin1String("genre-curation-status")) return handleGenreCurationStatus();
    if (command == QLatin1String("genre-curation-set")) return handleGenreCurationSet(args);

    // Audio Analysis & Semantic Search
    if (command == QLatin1String("analysis-status")) return handleAnalysisStatus();
    if (command == QLatin1String("semantic-provider-status")) return handleSemanticProvider(args, false);
    if (command == QLatin1String("semantic-model-download")) return handleSemanticProvider(args, true);
    if (command == QLatin1String("analysis-semantic-config")) return handleAnalysisSemanticConfig(args);
    if (command == QLatin1String("analysis-start")) return handleAnalysisStart(args);
    if (command == QLatin1String("analysis-cancel")) return handleAnalysisCancel();
    if (command == QLatin1String("semantic-search-status")) return handleSemanticSearchStatus();
    if (command == QLatin1String("semantic-search-query")) return handleSemanticSearchQuery(args);

    // Checkpoints, Recovery Folder, Legacy Adoption
    if (command == QLatin1String("checkpoints-list")) return handleCheckpointsList(args);
    if (command == QLatin1String("checkpoint-restore")) return handleCheckpointRestore(args);
    if (command == QLatin1String("recovery-folder-set")) return handleRecoveryFolderSet(args);
    if (command == QLatin1String("legacy-adoption-status")) return handleLegacyAdoptionStatus();
    if (command == QLatin1String("legacy-adoption-run")) return handleLegacyAdoptionRun(args);
    if (command == QLatin1String("ui-legacy-settings-export")) return handleUiLegacySettingsExport();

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

Json RuntimeIpcV2::handleLibraryArtists(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(jsonqt::qstr(args, "group_mode").toStdString());
    const QString filter = jsonqt::qstr(args, "filter").trimmed();
    const QString sortKey = jsonqt::qstr(args, "sort").trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, sortKey, descending, offset, limit](QVector<Artist> artists) mutable {
        if (!filter.isEmpty()) {
            QVector<Artist> matched;
            matched.reserve(artists.size());
            for (const Artist &a : artists) {
                if (QString::fromStdString(a.name).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(a.sortName).contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(a);
                }
            }
            artists = std::move(matched);
        }

        const bool sortByCount = sortKey == QLatin1String("album_count");
        std::stable_sort(artists.begin(), artists.end(), [sortByCount, descending](const Artist &a, const Artist &b) {
            if (sortByCount && a.albumCount != b.albumCount) {
                return descending ? (a.albumCount > b.albumCount) : (a.albumCount < b.albumCount);
            }
            const QString ka = QString::fromStdString(a.sortName.empty() ? a.name : a.sortName);
            const QString kb = QString::fromStdString(b.sortName.empty() ? b.name : b.sortName);
            const int cmp = QString::localeAwareCompare(ka, kb);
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
                {"revision", static_cast<qint64>(m_libraryRevision)},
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
        query.showPlaceholders = jsonqt::boolField(args, "show_placeholders",
            m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1");
        reader->localCatalogue(ctx, readRevision, std::move(query),
            [finish = std::move(finish), sharedReply](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Library read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                finish(std::move(res.value->artists));
            });
        return Json::object();
    }

    reader->read(ctx, readRevision,
        [mode](LibraryReader::Stores &stores) -> QVector<Artist> {
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const auto v = stores.library.albumArtists();
                return QVector<Artist>(v.begin(), v.end());
            }
            // Group legacy library tracks by track_artist, genre, year, or composer.
            QHash<QString, QString> displayByFolded;
            QHash<QString, QSet<QString>> albumsByFolded;
            for (const Track &t : stores.library.allTracks()) {
                const QString albumKey = QString::fromStdString(t.albumArtistName) + QLatin1Char('\x1f')
                    + QString::fromStdString(t.albumTitle);
                for (const QString &label : legacyGroupLabelsForTrack(stores, t, mode)) {
                    const QString folded = label.toLower();
                    if (!displayByFolded.contains(folded)) {
                        displayByFolded.insert(folded, label);
                    }
                    albumsByFolded[folded].insert(albumKey);
                }
            }
            QVector<Artist> out;
            out.reserve(albumsByFolded.size());
            for (auto it = albumsByFolded.cbegin(); it != albumsByFolded.cend(); ++it) {
                Artist a;
                a.name = displayByFolded.value(it.key()).toStdString();
                a.albumCount = static_cast<int>(it.value().size());
                out.push_back(std::move(a));
            }
            return out;
        },
        [finish = std::move(finish), sharedReply](Async::Result<QVector<Artist>> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Library read failed") : QString::fromStdString(res.error.message)));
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(jsonqt::qstr(args, "group_mode").toStdString());
    const QString artist = jsonqt::qstr(args, "artist");
    const QString filter = jsonqt::qstr(args, "filter").trimmed();
    const QString sortKey = jsonqt::qstr(args, "sort").trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const bool reverseGroups = jsonqt::boolField(args, "reverse_groups", false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    const MusicSort::SortField field = parseAlbumSortField(sortKey);

    struct AlbumRow {
        Album album;
        QString representativePath;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [revision = m_libraryRevision, sharedReply, filter, field, descending, reverseGroups, offset, limit](
                      QVector<AlbumRow> rows) mutable {
        if (!filter.isEmpty()) {
            QVector<AlbumRow> matched;
            matched.reserve(rows.size());
            for (auto &row : rows) {
                if (QString::fromStdString(row.album.title).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(row.album.albumArtistName).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(row.album.date).contains(filter, Qt::CaseInsensitive)) {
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
                {"revision", static_cast<qint64>(revision)},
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
        query.showPlaceholders = jsonqt::boolField(args, "show_placeholders",
            m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1");
        query.allArtists = artist.isEmpty();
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
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Library read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const auto &albums = res.value->albums;
                    const auto &repPaths = res.value->albumRepresentativePaths;
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(albums.size());
                    Json arr = Json::array();
                    for (qsizetype i = 0; i < albums.size(); ++i) {
                        const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                        arr.push_back(albumToJson(albums.at(i), rep));
                    }
                    if (*sharedReply) {
                        (*sharedReply)(Json{
                            {"revision", static_cast<qint64>(revision)},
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
                QVector<AlbumRow> rows;
                const auto &albums = res.value->albums;
                const auto &repPaths = res.value->albumRepresentativePaths;
                rows.reserve(albums.size());
                for (qsizetype i = 0; i < albums.size(); ++i) {
                    const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                    rows.push_back({albums.at(i), rep});
                }
                finish(std::move(rows));
            });
        return Json::object();
    }

    reader->read(ctx, readRevision,
        [artist, mode](LibraryReader::Stores &stores) -> QVector<AlbumRow> {
            QVector<AlbumRow> rows;
            if (artist.isEmpty()) {
                const std::vector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
                rows.reserve(static_cast<qsizetype>(all.size()));
                for (const Database::AlbumWithPath &entry : all) {
                    rows.push_back({entry.album, QString::fromStdString(entry.representativePath)});
                }
                return rows;
            }
            const std::string artistStd = artist.toStdString();
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const std::vector<Album> albums = stores.library.albumsForArtist(artistStd);
                std::unordered_map<std::string, std::string> firstPathByAlbum;
                for (const Track &t : stores.library.tracksForArtist(artistStd)) {
                    firstPathByAlbum.try_emplace(t.albumTitle, t.path);
                }
                rows.reserve(static_cast<qsizetype>(albums.size()));
                for (const Album &a : albums) {
                    const auto it = firstPathByAlbum.find(a.title);
                    rows.push_back({a, it != firstPathByAlbum.end() ? QString::fromStdString(it->second) : QString{}});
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
            rows.reserve(static_cast<qsizetype>(orderKeys.size()));
            for (const std::string &albumKey : orderKeys) {
                const MatchedAlbum &m = matchedByKey.at(albumKey);
                const auto albIt = albumByKey.find(albumKey);
                if (albIt != albumByKey.end()) {
                    Album alb = albIt->second.album;
                    alb.trackCount = m.trackCount;
                    const std::string &rep = !albIt->second.representativePath.empty()
                        ? albIt->second.representativePath
                        : m.firstTrackPath;
                    rows.push_back({std::move(alb), QString::fromStdString(rep)});
                }
            }
            return rows;
        },
        [finish = std::move(finish), sharedReply](Async::Result<QVector<AlbumRow>> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Library read failed") : QString::fromStdString(res.error.message)));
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(jsonqt::qstr(args, "group_mode").toStdString());
    const QString artist = jsonqt::qstr(args, "artist");
    QStringList albums;
    if (const Json *albumsVal = jsonqt::findField(args, "albums"); albumsVal && albumsVal->is_array()) {
        for (const auto &v : *albumsVal) {
            if (v.is_string()) {
                const QString s = jsonqt::qstrVal(v);
                if (!s.isEmpty()) albums.append(s);
            }
        }
    }
    const QString filter = jsonqt::qstr(args, "filter").trimmed();
    const QString sortKey = jsonqt::qstr(args, "sort").trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    MusicSort::SortField field = MusicSort::SortField::TrackNumber;
    if (sortKey == QLatin1String("title")) field = MusicSort::SortField::Title;
    else if (sortKey == QLatin1String("album")) field = MusicSort::SortField::AlbumTitle;
    else if (sortKey == QLatin1String("artist")) field = MusicSort::SortField::Artist;
    else if (sortKey == QLatin1String("duration")) field = MusicSort::SortField::Duration;
    else if (sortKey == QLatin1String("year")) field = MusicSort::SortField::Year;
    else if (sortKey == QLatin1String("rating")) field = MusicSort::SortField::Rating;
    else if (sortKey == QLatin1String("date")) field = MusicSort::SortField::DateAdded;

    struct TrackPage {
        QVector<Track> tracks;
        QSet<QString> neverRadio;
        QSet<QString> noLearn;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, field, descending, offset, limit](TrackPage page) mutable {
        auto &tracks = page.tracks;
        if (!filter.isEmpty()) {
            QVector<Track> matched;
            matched.reserve(tracks.size());
            for (const Track &t : tracks) {
                if (QString::fromStdString(t.title).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(t.artistName).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(t.albumTitle).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(t.albumArtistName).contains(filter, Qt::CaseInsensitive)
                    || QString::fromStdString(t.filename).contains(filter, Qt::CaseInsensitive)) {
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
                {"revision", static_cast<qint64>(m_libraryRevision)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
                {"has_more", end < total},
                {"tracks", std::move(arr)},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    const QByteArray sourceFile = jsonqt::qstr(args, "source_file").toUtf8();
    auto [reqCtx, readRevision] = acquireLibraryReadSlot(
        sourceFile.isEmpty() ? LibraryReadKind::Tracks : LibraryReadKind::TrackSource);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Tracks;
        query.sourceFile = sourceFile;
        query.artist = artist;
        query.albums = albums;
        query.groupMode = mode;
        query.showPlaceholders = jsonqt::boolField(args, "show_placeholders",
            m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1");
        query.allArtists = artist.isEmpty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        reader->localCatalogue(reqCtx, readRevision, std::move(query),
            [this, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Library read failed") : QString::fromStdString(res.error.message)));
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
                            {"revision", static_cast<qint64>(m_libraryRevision)},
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
        [artist, albums, mode](LibraryReader::Stores &stores) -> TrackPage {
            TrackPage page;
            const std::vector<std::string> albumsStd = jsonqt::stdListFromQStrList(albums);
            if (artist.isEmpty()) {
                const auto v = stores.library.allTracks(albumsStd);
                page.tracks = QVector<Track>(v.begin(), v.end());
            } else if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const auto v = stores.library.tracksForArtist(artist.toStdString(), albumsStd);
                page.tracks = QVector<Track>(v.begin(), v.end());
            } else {
                const std::vector<Track> all = stores.library.allTracks(albumsStd);
                page.tracks.reserve(static_cast<qsizetype>(all.size()));
                for (const Track &t : all) {
                    if (legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                        page.tracks.push_back(t);
                    }
                }
            }
            for (const auto &p : stores.library.flaggedPaths(Database::TrackFlag::NeverRadio)) {
                page.neverRadio.insert(QString::fromStdString(p));
            }
            for (const auto &p : stores.library.flaggedPaths(Database::TrackFlag::NoLearn)) {
                page.noLearn.insert(QString::fromStdString(p));
            }
            return page;
        },
        [finish = std::move(finish), sharedReply](Async::Result<TrackPage> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Library read failed") : QString::fromStdString(res.error.message)));
                return;
            }
            finish(std::move(*res.value));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryTrackDetails(const Json &args)
{
    const QString pathArg = jsonqt::qstr(args, "path");
    const QString connArg = jsonqt::qstr(args, "extension_connection_id").trimmed();
    const QString recordingArg = jsonqt::qstr(args, "recording");
    const QString fileArg = jsonqt::qstr(args, "file");
    if (pathArg.isEmpty() && recordingArg.isEmpty() && fileArg.isEmpty()) {
        return makeError(QStringLiteral("library-track-details requires \"path\", \"recording\", or \"file\""),
                         QStringLiteral("invalid-request"));
    }

    struct DetailBundle {
        Track track;
        MetadataBlob::FullMetadata fullMeta;
        QStringList genres;
        QString origin = QStringLiteral("library");
        Json extensionInfo = Json::object();
        bool neverRadio = false;
        bool noLearn = false;
        int listenCount = 0;
        qint64 lastPlayedSecs = 0;
    };

    const auto buildBundleJson = [this](const DetailBundle &bundle) -> Json {
        QSet<QString> neverSet;
        QSet<QString> noLearnSet;
        const QString bundlePathQ = QString::fromStdString(bundle.track.path);
        if (bundle.neverRadio) neverSet.insert(bundlePathQ);
        if (bundle.noLearn) noLearnSet.insert(bundlePathQ);
        const QHash<QString, QString> prefs = m_core.corePreferencesForTracks({bundle.track});
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &neverSet;
        ctx.noLearnPaths = &noLearnSet;
        ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;

        Json tagsObj = Json::object();
        for (const auto &[k, vals] : bundle.fullMeta.tags) {
            Json arr = Json::array();
            for (const auto &v : vals) arr.push_back(v);
            tagsObj[k] = std::move(arr);
        }
        const QString codec = !bundle.track.codec.empty()
            ? QString::fromStdString(bundle.track.codec)
            : QString::fromStdString(bundle.fullMeta.codec);
        const int sampleRate = bundle.track.sampleRateHz > 0 ? bundle.track.sampleRateHz : bundle.fullMeta.sampleRateHz;
        const int bitrate = bundle.track.bitrateKbps > 0 ? bundle.track.bitrateKbps : bundle.fullMeta.bitrateKbps;
        const int bitDepth = bundle.track.bitDepth > 0 ? bundle.track.bitDepth : bundle.fullMeta.bitDepth;
        const int channels = bundle.track.channels > 0 ? bundle.track.channels : bundle.fullMeta.channels;
        const auto joinTag = [&](const char *key, const QString &sep) -> QString {
            const auto it = bundle.fullMeta.tags.find(key);
            if (it == bundle.fullMeta.tags.end()) return {};
            QStringList list;
            list.reserve(static_cast<qsizetype>(it->second.size()));
            for (const auto &v : it->second) list.push_back(QString::fromStdString(v));
            return list.join(sep);
        };
        const QString composer = joinTag("COMPOSER", QStringLiteral("; "));
        const QString comment = joinTag("COMMENT", QStringLiteral("\n"));
        const QString genreJoined = bundle.genres.join(QStringLiteral(", "));
        const QString dateYear = extractFourDigitYear(QString::fromStdString(bundle.track.date));
        const QString yearStr = !dateYear.isEmpty()
            ? dateYear
            : extractFourDigitYear(QString::fromStdString(bundle.track.originalDate));
        const int yearVal = yearStr.toInt();
        const int playCount = std::max(bundle.track.playCount, bundle.listenCount);
        const double durationSec = static_cast<double>(bundle.track.durationMs) / 1000.0;
        const QString publicPath = QString::fromStdString(TrackJson::publicPath(bundle.track.path));
        const QString titleDisplay = bundle.track.title.empty() && !publicPath.isEmpty()
            ? (!bundle.track.filename.empty() ? QString::fromStdString(bundle.track.filename) : completeBaseNameQ(publicPath))
            : QString::fromStdString(bundle.track.title);

        Json trackObj = trackToJson(bundle.track, -1, &ctx);
        addTrackNavigation(trackObj, bundle.track);
        if (bundle.origin == QLatin1String("library") && !bundle.track.hasServiceSource())
            trackObj["local_library"] = true;
        if (!composer.isEmpty()) trackObj["composer"] = jsonqt::jstr(composer);
        if (!genreJoined.isEmpty()) trackObj["genre"] = jsonqt::jstr(genreJoined);
        if (!comment.isEmpty()) trackObj["comment"] = jsonqt::jstr(comment);
        if (yearVal > 0) trackObj["year"] = yearVal;
        if (channels > 0) trackObj["channels"] = channels;
        if (bundle.track.fileSize > 0) trackObj["file_size"] = bundle.track.fileSize;
        trackObj["duration_sec"] = durationSec;
        trackObj["play_count"] = playCount;
        trackObj["date_added"] = bundle.track.fileMtime;
        trackObj["last_played"] = bundle.lastPlayedSecs;

        Json out{
            {"found", true},
            {"origin", jsonqt::jstr(bundle.origin)},
            {"title", jsonqt::jstr(titleDisplay)},
            {"artist", jsonqt::jstr(bundle.track.artistName)},
            {"album", jsonqt::jstr(bundle.track.albumTitle)},
            {"album_artist", jsonqt::jstr(bundle.track.albumArtistName)},
            {"composer", jsonqt::jstr(composer)},
            {"genre", jsonqt::jstr(genreJoined)},
            {"date", jsonqt::jstr(bundle.track.date)},
            {"year", yearVal},
            {"track_number", bundle.track.trackNumber},
            {"disc_number", bundle.track.discNumber},
            {"comment", jsonqt::jstr(comment)},
            {"path", jsonqt::jstr(publicPath)},
            {"file_size", bundle.track.fileSize},
            {"codec", jsonqt::jstr(codec)},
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
                {"codec", jsonqt::jstr(codec)},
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
            {"genres", jsonqt::toJsonStringArray(bundle.genres)},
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
        if (const Json *pref = jsonqt::findField(trackObj, "preference")) {
            out["preference"] = *pref;
        }
        if (bundle.extensionInfo.is_object() && !bundle.extensionInfo.empty()) {
            out["extension"] = bundle.extensionInfo;
        }
        return out;
    };

    const auto findQueueTrack = [this, &connArg](const QString &needle) -> std::optional<Track> {
        if (needle.isEmpty() || m_core.m_player == nullptr) return std::nullopt;
        const std::string needleStd = needle.toStdString();
        const std::string connStd = connArg.toStdString();
        const bool needleExt = isExtensionMedia(needleStd);
        const QString cleanedNeedle = needleExt ? needle : cleanPathQ(needle);
        const QString absNeedle = needleExt ? needle : absoluteFilePathQ(needle);
        const auto matches = [&](const Track &t) {
            if (t.path.empty()) return false;
            if (!connStd.empty() && t.extensionConnectionId != connStd) return false;
            if (t.path == needleStd) return true;
            if (!needleExt && !isExtensionMedia(t.path)) {
                const QString tc = cleanPathQ(QString::fromStdString(t.path));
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

    const auto buildExtensionReply = [this, &buildBundleJson](const Track &extTrack) -> Json {
        DetailBundle bundle;
        bundle.origin = QStringLiteral("extension");
        bundle.track = extTrack;
        QString extId;
        if (const auto media = MediaRef::fromUri(extTrack.path)) {
            extId = QString::fromStdString(media->extensionId);
        } else if (extTrack.extensionListing && !extTrack.extensionListing->ownerExtension.empty()) {
            extId = QString::fromStdString(extTrack.extensionListing->ownerExtension);
        }
        QString service;
        if (extTrack.extensionListing && !extTrack.extensionListing->service.empty()) {
            service = QString::fromStdString(extTrack.extensionListing->service);
        } else {
            service = extId;
        }
        QString provider;
        if (m_core.m_extensions != nullptr && !extId.isEmpty()) {
            for (const auto &st : m_core.m_extensions->extensions()) {
                if (st.id == extId) {
                    provider = st.name;
                    break;
                }
            }
        }
        if (provider.isEmpty()) {
            provider = !extTrack.sourceAttribution.empty() ? QString::fromStdString(extTrack.sourceAttribution) : extId;
        }
        Json extInfo{
            {"extension_id", jsonqt::jstr(extId)},
            {"provider", jsonqt::jstr(provider)},
            {"service", jsonqt::jstr(service)},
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
        const QString bundlePathQ = QString::fromStdString(bundle.track.path);
        bundle.neverRadio = m_core.trackFlag(bundlePathQ, QStringLiteral("never_radio"));
        bundle.noLearn = m_core.trackFlag(bundlePathQ, QStringLiteral("no_learn"));
        if (m_core.m_listenHistory != nullptr) {
            const auto affinities = m_core.m_listenHistory->trackAffinities();
            if (const auto it = affinities.find(bundle.track.path); it != affinities.end()) {
                bundle.listenCount = std::max(it->second.listenCount, it->second.playEvents);
                bundle.lastPlayedSecs = it->second.lastPlayedAtSecs;
            }
        }
        return buildBundleJson(bundle);
    };

    Track resolved;
    bool fromLibrary = false;
    if (!recordingArg.isEmpty()) {
        const auto tracks = m_core.portableTracks(QStringLiteral("recording"), recordingArg);
        if (!tracks.isEmpty()) {
            resolved = tracks.front();
            fromLibrary = true;
        } else {
            return makeError(QStringLiteral("Track not found"), QStringLiteral("not-found"));
        }
    } else if (!fileArg.isEmpty()) {
        const auto tracks = m_core.portableTracks(QStringLiteral("file"), fileArg);
        if (!tracks.isEmpty()) {
            resolved = tracks.front();
            fromLibrary = true;
        } else {
            return makeError(QStringLiteral("Track not found"), QStringLiteral("not-found"));
        }
    } else {
        if (isExtensionMedia(pathArg.toStdString())) {
            if (const auto queued = findQueueTrack(pathArg)) {
                return buildExtensionReply(*queued);
            }
            Json errObj = makeError(
                QStringLiteral("Extension track is unavailable: %1").arg(pathArg),
                QStringLiteral("track_unavailable"));
            errObj["path"] = jsonqt::jstr(pathArg);
            return errObj;
        }

        const auto queued = findQueueTrack(pathArg);
        if (queued && (isExtensionMedia(queued->path) || queued->hasServiceSource())) {
            return buildExtensionReply(*queued);
        }

        const auto sources = m_core.radioSources();
        const QString cleanedPath = cleanPathQ(pathArg);
        const QString absPath = absoluteFilePathQ(pathArg);
        resolved = sources.trackForPath(absPath.toStdString());
        if (resolved.path.empty() && cleanedPath != absPath) {
            resolved = sources.trackForPath(cleanedPath.toStdString());
        }
        if (resolved.path.empty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(absPath.toStdString());
            if (resolved.path.empty() && cleanedPath != absPath) {
                resolved = m_core.m_database->trackForPath(cleanedPath.toStdString());
            }
        }
        if (!resolved.path.empty()) {
            fromLibrary = true;
        } else {
            // Ad-hoc local file probe outside library scan roots.
            const QString probePath = absPath.isEmpty() ? cleanedPath : absPath;
            const QString probeName = fileNameQ(probePath);
            const QString displayName = probeName.isEmpty() ? probePath : probeName;
            const QString publicProbe = QString::fromStdString(TrackJson::publicPath(probePath.toStdString()));
#ifdef Q_OS_UNIX
            const QByteArray nativePath = probePath.toUtf8();
            struct stat st {};
            if (::stat(nativePath.constData(), &st) != 0) {
                const int err = errno;
                if (err == ENOENT || err == ENOTDIR) {
                    Json errObj = makeError(
                        QStringLiteral("Local file not found on disk: %1").arg(displayName),
                        QStringLiteral("file_missing"));
                    errObj["path"] = jsonqt::jstr(publicProbe);
                    errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                if (err == EACCES || err == EPERM) {
                    Json errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj["path"] = jsonqt::jstr(publicProbe);
                    errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                Json errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            if (S_ISDIR(st.st_mode)) {
                Json errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: path is a directory (%1)").arg(displayName),
                    QStringLiteral("unreadable_audio"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                return errObj;
            }
            const bool rootNoReadBits = (::geteuid() == 0)
                && ((st.st_mode & (S_IRUSR | S_IRGRP | S_IROTH)) == 0);
            if (rootNoReadBits || ::access(nativePath.constData(), R_OK) != 0) {
                const int err = rootNoReadBits ? EACCES : errno;
                if (err == EACCES || err == EPERM) {
                    Json errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj["path"] = jsonqt::jstr(publicProbe);
                    errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                Json errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            const int probeFd = ::open(nativePath.constData(), O_RDONLY | O_CLOEXEC);
            if (probeFd < 0) {
                const int err = errno;
                if (err == EACCES || err == EPERM) {
                    Json errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj["path"] = jsonqt::jstr(publicProbe);
                    errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                if (err == ENOENT || err == ENOTDIR) {
                    Json errObj = makeError(
                        QStringLiteral("Local file not found on disk: %1").arg(displayName),
                        QStringLiteral("file_missing"));
                    errObj["path"] = jsonqt::jstr(publicProbe);
                    errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                Json errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                errObj["os_error"] = jsonqt::jstr(QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            ::close(probeFd);
            const qint64 probedSize = static_cast<qint64>(st.st_size);
#else
            if (!probeInfo.exists()) {
                Json errObj = makeError(
                    QStringLiteral("Local file not found on disk: %1").arg(displayName),
                    QStringLiteral("file_missing"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                return errObj;
            }
            if (probeInfo.isDir()) {
                Json errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: path is a directory (%1)").arg(displayName),
                    QStringLiteral("unreadable_audio"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                return errObj;
            }
            if (!probeInfo.isReadable()) {
                Json errObj = makeError(
                    QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                    QStringLiteral("permission_denied"));
                errObj["path"] = jsonqt::jstr(publicProbe);
                return errObj;
            }
            const qint64 probedSize = probeInfo.size();
#endif
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            struct AdhocOutcome {
                DetailBundle bundle;
                QString scanError;
            };
            ensureLibraryReader()->read(ctx->token(), 1,
                [probePath, probedSize, queued](LibraryReader::Stores &stores) -> AdhocOutcome {
                    AdhocOutcome outcome;
                    TagReader tagReader;
                    MetadataBlob::FullMetadata fullMeta;
                    Track probed = tagReader.read(probePath.toStdString(), &fullMeta);
                    if (!probed.scanError.empty()) {
                        outcome.scanError = QString::fromStdString(probed.scanError);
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
                    outcome.bundle.origin = QStringLiteral("adhoc_local");
                    outcome.bundle.track = std::move(probed);
                    outcome.bundle.fullMeta = std::move(fullMeta);
                    for (const auto &g : GenreTags::fromMetadata(outcome.bundle.fullMeta)) {
                        outcome.bundle.genres.push_back(QString::fromStdString(g));
                    }
                    if (outcome.bundle.genres.isEmpty()) {
                        if (const auto it = outcome.bundle.fullMeta.tags.find("GENRE"); it != outcome.bundle.fullMeta.tags.end()) {
                            for (const auto &v : it->second) outcome.bundle.genres.push_back(QString::fromStdString(v));
                        }
                    }
                    outcome.bundle.neverRadio = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NeverRadio);
                    outcome.bundle.noLearn = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NoLearn);
                    const auto affinities = stores.history.trackAffinities();
                    if (const auto it = affinities.find(outcome.bundle.track.path); it != affinities.end()) {
                        outcome.bundle.listenCount = std::max(it->second.listenCount, it->second.playEvents);
                        outcome.bundle.lastPlayedSecs = it->second.lastPlayedAtSecs;
                    }
                    return outcome;
                },
                [ctx, sharedReply, buildBundleJson, publicProbe](Async::Result<AdhocOutcome> res) mutable {
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(
                            res.error.message.empty() ? QStringLiteral("Track details failed") : QString::fromStdString(res.error.message)));
                        return;
                    }
                    if (!res.value->scanError.isEmpty()) {
                        Json errObj = makeError(
                            QStringLiteral("Cannot read audio metadata: %1").arg(res.value->scanError),
                            QStringLiteral("unreadable_audio"));
                        errObj["path"] = jsonqt::jstr(publicProbe);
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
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
            [this, ctx, resolved, sendBundle = std::move(sendBundle)](Async::Result<LibraryReader::LocalFileDetails> res) mutable {
                DetailBundle bundle;
                bundle.origin = QStringLiteral("library");
                bundle.track = resolved;
                if (res.ok() && res.value && *res.value) {
                    bundle.track = (*res.value)->first;
                    bundle.fullMeta = (*res.value)->second;
                    if (const auto it = bundle.fullMeta.tags.find("GENRE"); it != bundle.fullMeta.tags.end()) {
                        for (const auto &v : it->second) bundle.genres.push_back(QString::fromStdString(v));
                    }
                }
                const QString bundlePathQ = QString::fromStdString(bundle.track.path);
                bundle.neverRadio = m_core.trackFlag(bundlePathQ, QStringLiteral("never_radio"));
                bundle.noLearn = m_core.trackFlag(bundlePathQ, QStringLiteral("no_learn"));
                if (m_core.m_listenHistory != nullptr) {
                    const auto affinities = m_core.m_listenHistory->trackAffinities();
                    if (const auto it = affinities.find(bundle.track.path); it != affinities.end()) {
                        bundle.listenCount = std::max(it->second.listenCount, it->second.playEvents);
                        bundle.lastPlayedSecs = it->second.lastPlayedAtSecs;
                    }
                }
                sendBundle(std::move(bundle));
            });
        return Json::object();
    }

    reader->read(ctx->token(), 1,
        [resolved](LibraryReader::Stores &stores) -> DetailBundle {
            DetailBundle bundle;
            bundle.origin = QStringLiteral("library");
            bundle.track = stores.library.trackForPath(resolved.path);
            if (bundle.track.path.empty()) bundle.track = resolved;
            stores.library.enrichTrackForStatus(bundle.track);
            bundle.fullMeta = stores.library.fullMetadata(bundle.track.path);
            bundle.genres = jsonqt::qstrListFromStd(stores.library.genresForTrack(bundle.track.path));
            if (bundle.genres.isEmpty()) {
                if (const auto it = bundle.fullMeta.tags.find("GENRE"); it != bundle.fullMeta.tags.end()) {
                    for (const auto &v : it->second) bundle.genres.push_back(QString::fromStdString(v));
                }
            }
            bundle.neverRadio = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NeverRadio);
            bundle.noLearn = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NoLearn);
            const auto affinities = stores.history.trackAffinities();
            if (const auto it = affinities.find(bundle.track.path); it != affinities.end()) {
                bundle.listenCount = std::max(it->second.listenCount, it->second.playEvents);
                bundle.lastPlayedSecs = it->second.lastPlayedAtSecs;
            }
            return bundle;
        },
        [ctx, sendBundle = std::move(sendBundle), sharedReply](Async::Result<DetailBundle> res) mutable {
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Track details failed") : QString::fromStdString(res.error.message)));
                return;
            }
            sendBundle(std::move(*res.value));
        });
    return Json::object();
}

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
                    {"exists", pathIsDirQ(QString::fromStdString(r.path))},
                    {"track_count", trackCount},
                    {"scan_enabled", r.scanEnabled},
                    {"library_enabled", r.libraryEnabled},
                    {"last_scanned_at", r.lastScannedAt},
                    {"last_error", r.lastError},
                });
            }
            return roots;
        },
        [ctx, reply = std::move(reply)](Async::Result<Json> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty()
                    ? QStringLiteral("Failed to list source directories") : QString::fromStdString(res.error.message)));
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    replyWithLibraryRoots(std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryRootsAdd(const Json &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const int targetId = jsonqt::intField(args, "id", 0);
    const QString cleaned = cleanDirPath(jsonqt::qstr(args, "path"));
    if (cleaned.isEmpty() && targetId <= 0) {
        return makeError(QStringLiteral("library-roots-add requires a non-empty \"path\""),
                         QStringLiteral("invalid-request"));
    }
    const std::vector<ScanRoot> precheck = m_core.m_database->scanRoots();
    bool matchesExisting = false;
    for (const ScanRoot &r : precheck) {
        if (targetId > 0) {
            if (r.id == targetId) {
                matchesExisting = true;
                break;
            }
        } else if (!cleaned.isEmpty() && cleanDirPath(QString::fromStdString(r.path)) == cleaned) {
            matchesExisting = true;
            break;
        }
    }
    if (!matchesExisting) {
        if (targetId > 0 || cleaned.isEmpty()) {
            return makeError(QStringLiteral("Source directory not found"), QStringLiteral("not-found"));
        }
        if (!pathIsDirQ(cleaned)) {
            return makeError(QStringLiteral("Directory does not exist: %1").arg(cleaned),
                             QStringLiteral("not-found"));
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const QString explicitName = jsonqt::qstr(args, "name").trimmed();
    const bool hasScanEnabled = jsonqt::hasField(args, "scan_enabled");
    const bool hasLibraryEnabled = jsonqt::hasField(args, "library_enabled");
    const bool scanEnabled = jsonqt::boolField(args, "scan_enabled", true);
    const bool libraryEnabled = jsonqt::boolField(args, "library_enabled", true);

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
            } else if (!cleaned.isEmpty() && cleanDirPath(QString::fromStdString(r.path)) == cleaned) {
                target = r;
                found = true;
                break;
            }
        }
        if (!found) {
            if (targetId > 0) {
                m_core.endLibraryRootsUpdate(std::nullopt);
                if (*sharedReply) {
                    (*sharedReply)(makeError(QStringLiteral("Source directory not found"),
                                             QStringLiteral("not-found")));
                }
                return;
            }
            target.name = (!explicitName.isEmpty()
                ? explicitName
                : (fileNameQ(cleaned).isEmpty() ? cleaned : fileNameQ(cleaned))).toStdString();
            target.path = cleaned.toStdString();
            target.scanEnabled = scanEnabled;
            target.libraryEnabled = libraryEnabled;
        } else {
            if (!explicitName.isEmpty()) target.name = explicitName.toStdString();
            if (hasScanEnabled) target.scanEnabled = scanEnabled;
            if (hasLibraryEnabled) target.libraryEnabled = libraryEnabled;
        }
        if (!m_core.m_database->saveScanRoot(target)) {
            const QString err = QString::fromStdString(m_core.m_database->lastError());
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Failed to save source directory") : err));
            return;
        }
        const std::vector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(QVector<ScanRoot>(updated.begin(), updated.end()));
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
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const QString cleaned = cleanDirPath(jsonqt::qstr(args, "path"));
    const int targetId = jsonqt::intField(args, "id", 0);
    if (cleaned.isEmpty() && targetId <= 0) {
        return makeError(QStringLiteral("library-roots-remove requires \"path\" or \"id\""),
                         QStringLiteral("invalid-request"));
    }

    const std::vector<ScanRoot> existing = m_core.m_database->scanRoots();
    int foundId = 0;
    for (const ScanRoot &r : existing) {
        if ((targetId > 0 && r.id == targetId)
            || (!cleaned.isEmpty() && cleanDirPath(QString::fromStdString(r.path)) == cleaned)) {
            foundId = r.id;
            break;
        }
    }
    if (foundId <= 0) {
        return makeError(QStringLiteral("Source directory not found"), QStringLiteral("not-found"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.beginLibraryRootsUpdate([this, alive, foundId, sharedReply]() mutable {
        if (!alive.alive()) return;
        if (!m_core.m_database->removeScanRoot(foundId)) {
            const QString err = QString::fromStdString(m_core.m_database->lastError());
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Failed to remove source directory") : err));
            return;
        }
        const std::vector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(QVector<ScanRoot>(updated.begin(), updated.end()));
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> Json {
            Json rootsArr = Json::array();
            const std::vector<LinkRoot> roots = stores.library.linkRoots();
            for (const LinkRoot &lr : roots) {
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
                    {"target_exists", pathIsDirQ(QString::fromStdString(lr.targetPrefix))},
                });
            }
            QSet<QString> unlinkedSet;
            for (const ScanRoot &sr : stores.library.scanRoots()) {
                const QString srPathQ = QString::fromStdString(sr.path);
                if (!pathIsDirQ(srPathQ)) {
                    bool covered = false;
                    for (const LinkRoot &lr : roots) {
                        const QString src = QString::fromStdString(lr.sourcePrefix);
                        if (lr.enabled && !src.isEmpty()
                            && (srPathQ == src || srPathQ.startsWith(src + QLatin1Char('/')))) {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered) unlinkedSet.insert(srPathQ);
                }
            }
            for (const std::string &missingStd : stores.library.missingTrackPaths()) {
                const QString missingPath = QString::fromStdString(missingStd);
                const QString parent = absoluteParentDirQ(missingPath);
                if (parent.isEmpty() || pathIsDirQ(parent)) continue;
                bool covered = false;
                for (const LinkRoot &lr : roots) {
                    const QString src = QString::fromStdString(lr.sourcePrefix);
                    if (lr.enabled && !src.isEmpty()
                        && (missingPath == src || missingPath.startsWith(src + QLatin1Char('/')))) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) unlinkedSet.insert(parent);
            }
            QStringList unlinkedList = unlinkedSet.values();
            unlinkedList.sort(Qt::CaseInsensitive);
            return Json{
                {"link_roots", std::move(rootsArr)},
                {"unlinked_prefixes", jsonqt::toJsonStringArray(unlinkedList)},
            };
        },
        [ctx, reply = std::move(reply)](Async::Result<Json> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty()
                    ? QStringLiteral("Failed to list link roots") : QString::fromStdString(res.error.message)));
                return;
            }
            reply(*res.value);
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLibraryLinkRootsApply(const Json &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const QString oldRaw = jsonqt::hasField(args, "old_prefix")
        ? jsonqt::qstr(args, "old_prefix")
        : jsonqt::qstr(args, "source_prefix");
    const QString newRaw = jsonqt::hasField(args, "new_prefix")
        ? jsonqt::qstr(args, "new_prefix")
        : jsonqt::qstr(args, "target_prefix");
    const bool remove = jsonqt::boolField(args, "remove", false);

    const QString oldPrefix = cleanDirPath(oldRaw);
    const QString newPrefix = cleanDirPath(newRaw);
    if (oldPrefix.isEmpty()) {
        return makeError(QStringLiteral("library-link-roots-apply requires a non-empty \"old_prefix\""),
                         QStringLiteral("invalid-request"));
    }
    if (!remove) {
        if (newPrefix.isEmpty()) {
            return makeError(QStringLiteral("library-link-roots-apply requires a non-empty \"new_prefix\""),
                             QStringLiteral("invalid-request"));
        }
        if (!pathIsDirQ(newPrefix)) {
            return makeError(QStringLiteral("Target directory does not exist: %1").arg(newPrefix),
                             QStringLiteral("not-found"));
        }
    }

    const std::vector<LinkRoot> existing = m_core.m_database->linkRoots();
    LinkRoot match;
    bool found = false;
    for (const LinkRoot &lr : existing) {
        if (cleanDirPath(QString::fromStdString(lr.sourcePrefix)) == oldPrefix) {
            match = lr;
            found = true;
            break;
        }
    }

    if (remove) {
        if (!found) {
            return makeError(QStringLiteral("Link root not found for prefix: %1").arg(oldPrefix),
                             QStringLiteral("not-found"));
        }
        if (!m_core.m_database->removeLinkRoot(match.id)) {
            return makeError(QString::fromStdString(m_core.m_database->lastError()));
        }
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("link_roots")});
        return Json{
            {"updated_count", 0},
            {"removed", true},
            {"message", jsonqt::jstr(QStringLiteral("Removed link root for %1.").arg(oldPrefix))},
        };
    }

    LinkRoot target = found ? match : LinkRoot{};
    target.name = jsonqt::qstr(args, "name").trimmed().toStdString();
    if (target.name.empty()) {
        target.name = found && !match.name.empty()
            ? match.name
            : (fileNameQ(newPrefix).isEmpty() ? newPrefix : fileNameQ(newPrefix)).toStdString();
    }
    target.sourcePrefix = oldPrefix.toStdString();
    target.targetPrefix = newPrefix.toStdString();
    if (jsonqt::hasField(args, "priority")) {
        target.priority = jsonqt::intField(args, "priority", 100);
    } else if (!found) {
        target.priority = 100 + static_cast<int>(existing.size()) * 10;
    }
    target.readable = jsonqt::boolField(args, "readable", true);
    target.writable = jsonqt::boolField(args, "writable", false);
    target.enabled = jsonqt::boolField(args, "enabled", true);

    if (!m_core.m_database->saveLinkRoot(target)) {
        return makeError(QString::fromStdString(m_core.m_database->lastError()));
    }

    int updatedCount = 0;
    if (const auto fps = m_core.m_database->trackFingerprints(oldPrefix.toStdString()); fps.has_value()) {
        updatedCount = static_cast<int>(fps->size());
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("link_roots")});
    return Json{
        {"updated_count", updatedCount},
        {"old_prefix", jsonqt::jstr(oldPrefix)},
        {"new_prefix", jsonqt::jstr(newPrefix)},
        {"message",
         jsonqt::jstr(QStringLiteral("Linked %1 to %2 (%3 library tracks matched).").arg(oldPrefix, newPrefix).arg(updatedCount))},
    };
}

Json RuntimeIpcV2::handleMpdSource(const Json &args)
{
    if (!m_core.m_state || !m_core.m_importService) return makeError(QStringLiteral("MPD import is unavailable"));
    auto &settings = *m_core.m_state;
    auto &service = *m_core.m_importService;
    const QString action = jsonqt::qstr(args, "action", QStringLiteral("status"));
    MpdImportRequest request;
    request.host = QString::fromStdString(settings.setting("mpd.host", request.host.toStdString()));
    request.port = QString::fromStdString(settings.setting("mpd.port", "6600")).toUShort();
    request.musicDirectory = QString::fromStdString(settings.setting("mpd.musicDirectory"));
    request.configPath = QString::fromStdString(settings.setting("mpd.configPath"));
    if (action == QLatin1String("settings") || action == QLatin1String("import")) {
        const Json *host = jsonqt::findField(args, "host");
        const Json *directory = jsonqt::findField(args, "music_directory");
        const Json *password = jsonqt::findField(args, "password");
        const int port = jsonqt::hasField(args, "port") ? jsonqt::intField(args, "port", -1) : request.port;
        if ((host != nullptr && (!host->is_string() || jsonqt::qstrVal(*host).trimmed().isEmpty()))
            || (directory != nullptr && !directory->is_string()) || port <= 0 || port > 65535
            || (password != nullptr && (!password->is_string() || jsonqt::qstrVal(*password).contains(QChar::Null)
                || jsonqt::qstrVal(*password).contains(QLatin1Char('\n')) || jsonqt::qstrVal(*password).contains(QLatin1Char('\r'))))) {
            return makeError(QStringLiteral("Enter a host, a port from 1 to 65535, and a valid music directory and password"),
                             QStringLiteral("invalid-request"));
        }
        request.host = (host ? jsonqt::qstrVal(*host, request.host) : request.host).trimmed();
        request.port = static_cast<quint16>(port);
        request.musicDirectory = (directory ? jsonqt::qstrVal(*directory, request.musicDirectory) : request.musicDirectory).trimmed();
        request.password = password ? jsonqt::qstrVal(*password) : QString::fromStdString(settings.setting("mpd.password"));
        if (action == QLatin1String("import") && (service.mpdRunning() || request.musicDirectory.isEmpty())) {
            return makeError(service.mpdRunning() ? QStringLiteral("MPD import is already running")
                : QStringLiteral("Set the MPD music directory before importing"), QStringLiteral("mpd-unavailable"));
        }
        if (host != nullptr) settings.setSetting("mpd.host", request.host.toStdString());
        if (jsonqt::hasField(args, "port")) settings.setSetting("mpd.port", std::to_string(port));
        if (directory != nullptr) settings.setSetting("mpd.musicDirectory", request.musicDirectory.toStdString());
        if (password != nullptr) settings.setSetting("mpd.password", request.password.toStdString());
        if (action == QLatin1String("import")) service.importMpd(request);
    } else if (action == QLatin1String("cancel")) {
        service.cancelMpd();
    } else if (action != QLatin1String("status")) {
        return makeError(QStringLiteral("Choose status, settings, import, or cancel"), QStringLiteral("invalid-request"));
    }
    return Json{
        {"host", jsonqt::jstr(request.host)}, {"port", request.port},
        {"music_directory", jsonqt::jstr(request.musicDirectory)},
        {"password_set", !settings.setting("mpd.password").empty()},
        {"running", service.mpdRunning()}, {"message", jsonqt::jstr(m_mpdNotice)},
    };
}

Json RuntimeIpcV2::handleRemoveMissing()
{
    if (m_core.m_selectedHistory) {
        return makeError(QStringLiteral("Rescan Core library sources to refresh missing files"),
                         QStringLiteral("rescan-required"));
    }
    if (!m_core.m_database || !m_core.m_playlistDb) {
        return makeError(QStringLiteral("The library is unavailable"));
    }
    const auto removed = m_core.m_database->removeMissingTracks(m_core.m_database->missingTrackPaths());
    if (!removed) return makeError(QString::fromStdString(m_core.m_database->lastError()));
    if (!removed->empty()) {
        if (m_core.m_playlistDb->markItemsMissing(*removed) < 0) {
            return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
        }
        const std::unordered_set<std::string> paths(removed->cbegin(), removed->cend());
        std::vector<int> rows;
        const auto &queue = m_core.m_player->queue();
        for (std::size_t row = 0; row < queue.size(); ++row) {
            if (paths.contains(queue.at(row).path)) rows.push_back(static_cast<int>(row));
        }
        if (!rows.empty()) m_core.m_player->removeRows(rows);
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("missing_tracks")});
        publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("items")});
    }
    return Json{{"removed", static_cast<int>(removed->size())}};
}

Json RuntimeIpcV2::handleLibraryScanConfig(const Json &args)
{
    if (!m_core.m_state) return makeError(QStringLiteral("Runtime settings are unavailable"));
    const Json *profile = jsonqt::findField(args, "power");
    const Json *placeholders = jsonqt::findField(args, "show_placeholders");
    const Json *excludedDirs = jsonqt::findField(args, "excluded_directories");
    const Json *resetExcluded = jsonqt::findField(args, "reset_excluded_directories");
    if (profile != nullptr && (!profile->is_string()
        || (jsonqt::qstrVal(*profile) != QLatin1String("background")
            && jsonqt::qstrVal(*profile) != QLatin1String("balanced")
            && jsonqt::qstrVal(*profile) != QLatin1String("turbo")))) {
        return makeError(QStringLiteral("Choose Background, Balanced, or Turbo"), QStringLiteral("invalid-request"));
    }
    if (placeholders != nullptr && !placeholders->is_boolean()) {
        return makeError(QStringLiteral("show_placeholders must be a boolean"), QStringLiteral("invalid-request"));
    }
    if (resetExcluded != nullptr && !resetExcluded->is_boolean()) {
        return makeError(QStringLiteral("reset_excluded_directories must be a boolean"), QStringLiteral("invalid-request"));
    }
    std::vector<std::string> parsedExcluded;
    if (excludedDirs != nullptr) {
        if (!excludedDirs->is_array()) {
            return makeError(QStringLiteral("excluded_directories must be an array of strings"), QStringLiteral("invalid-request"));
        }
        parsedExcluded.reserve(excludedDirs->size());
        for (const Json &entry : *excludedDirs) {
            if (!entry.is_string()) {
                return makeError(QStringLiteral("excluded_directories entries must be strings"), QStringLiteral("invalid-request"));
            }
            parsedExcluded.push_back(entry.get<std::string>());
        }
    }
    const std::string profileKey = "scan.profile";
    const std::string guessedKey = "scan.guessedPlaceholders";
    const bool doResetExcluded = resetExcluded != nullptr && resetExcluded->get<bool>();
    const bool exclusionsUpdated = doResetExcluded || excludedDirs != nullptr;
    if (profile != nullptr) m_core.m_state->setSetting(profileKey, jsonqt::qstrVal(*profile).toStdString());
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
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("scan_config")},
                           Json{{"scan_config", config}});
    }
    if (exclusionsUpdated) {
        flushLibraryChanged();
    }
    return config;
}

Json RuntimeIpcV2::handleLibraryScanStart(const Json &args)
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    const QString root = jsonqt::qstr(args, "root").trimmed();
    const int rootId = jsonqt::intField(args, "root_id", 0);
    const bool force = jsonqt::boolField(args, "force", false);
    if (m_core.m_scanService->scanning()) {
        return Json{
            {"started", false},
            {"running", m_core.m_scanService->running()},
            {"scanning", m_core.m_scanService->scanning()},
            {"root", jsonqt::jstr(root.isEmpty() ? QString{} : cleanPathQ(root))},
            {"root_id", rootId},
            {"message", "A scan is already running."},
        };
    }
    QString cleanRoot;
    bool hasEnabledRoots = true;
    if (!root.isEmpty()) {
        cleanRoot = cleanPathQ(root);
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
    const bool started = !cleanRoot.isEmpty()
        ? (running || scanning)
        : (hasEnabledRoots && (running || scanning));
    QString msg;
    if (!cleanRoot.isEmpty()) {
        msg = started
            ? QStringLiteral("Started scan of %1.").arg(cleanRoot)
            : QStringLiteral("Could not start scan of %1.").arg(cleanRoot);
    } else if (!hasEnabledRoots) {
        msg = QStringLiteral("No scan-enabled source directories.");
    } else if (!started) {
        msg = QStringLiteral("No scan started for enabled source directories.");
    } else {
        msg = QStringLiteral("Started scan of enabled source directories.");
    }
    return Json{
        {"started", started},
        {"running", running},
        {"scanning", scanning},
        {"root", jsonqt::jstr(cleanRoot)},
        {"root_id", rootId},
        {"message", jsonqt::jstr(msg)},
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
        {"scan_pending_fill_count", jsonqt::fieldValue(jobs, "scan_pending_fill_count")},
        {"scan_fill_paused", jsonqt::fieldValue(jobs, "scan_fill_paused")},
        {"scan_settling", jsonqt::fieldValue(jobs, "scan_settling")},
        {"active_jobs", jobs},
        {"revision", static_cast<qint64>(m_libraryRevision)},
    };
    if (m_lastScanProgress) {
        out["progress"] = Json{
            {"enumerated", m_lastScanProgress->enumerated},
            {"total", m_lastScanProgress->total},
            {"processed", m_lastScanProgress->processed},
            {"remaining", m_lastScanProgress->remaining},
            {"phase", jsonqt::jstr(m_lastScanProgress->phase)},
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
            {"error", jsonqt::jstr(m_lastScanOutcome->error)},
        };
    } else {
        out["last_outcome"] = nullptr;
    }
    return out;
}

Json RuntimeIpcV2::handleLibraryScanCancel()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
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
        return makeError(QStringLiteral("Scan service is unavailable"));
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
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        // Direct non-IPC call fallback (e.g. unit test calling dispatch directly).
        auto syncResult = std::make_shared<std::optional<Json>>();
        const auto alive = m_alive.token();
        m_core.m_scanService->discardPendingFill([this, alive, syncResult](bool ok, const QString &error) {
            if (!alive.alive()) return;
            *syncResult = ok
                ? Json{{"active_jobs", m_core.ipcActiveJobsJson()}}
                : makeError(error.isEmpty() ? QStringLiteral("Could not discard pending metadata fill") : error);
        });
        return syncResult->value_or(Json{{"active_jobs", m_core.ipcActiveJobsJson()}});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.m_scanService->discardPendingFill([this, alive, sharedReply](bool ok, const QString &error) {
        if (!alive.alive() || !*sharedReply) return;
        if (!ok) {
            (*sharedReply)(makeError(error.isEmpty() ? QStringLiteral("Could not discard pending metadata fill") : error));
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
    const QString query = jsonqt::qstr(args, "query").trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("search needs a non-empty \"query\""), QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    PendingSearchRequest req;
    req.queryId = jsonqt::hasField(args, "query_id")
        ? static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "query_id", 0)))
        : m_nextSearchQueryId++;
    if (req.queryId == 0) req.queryId = m_nextSearchQueryId++;
    req.query = query;
    req.fuzzy = jsonqt::boolField(args, "fuzzy", false);
    req.offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    req.limit = legacyShape
        ? parseClampedInt(args, QStringLiteral("limit"), 50, 1, 500)
        : parseClampedInt(args, QStringLiteral("limit"), kDefaultSearchLimit, 0, kMaxCollectionLimit);
    req.includeSpans = !legacyShape && jsonqt::boolField(args, "include_spans", true);
    req.legacyShape = legacyShape;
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
        if (req.reply) req.reply(makeError(QStringLiteral("Search worker is unavailable")));
        return;
    }
    scheduleIdleMemoryTrim();
    const auto submitStart = std::chrono::steady_clock::now();
    const quint64 queryId = req.queryId;
    const QString query = req.query;
    const bool fuzzy = req.fuzzy;
    m_searchWorker->submitDetailedQuery(
        queryId, query.toStdString(), fuzzy, m_alive.token(),
        [this, req = std::move(req), submitStart](Search::DetailedQueryResult res) mutable {
            if (!req.reply) return;
            const int totalResults = static_cast<int>(res.results.size());
            const auto [start, end] = computeCollectionSlice(totalResults, req.offset, req.limit);

            if (req.legacyShape) {
                Json resultsArr = Json::array();
                for (int i = start; i < end; ++i) {
                    const Track track = Search::trackFromRecord(res.results.at(static_cast<std::size_t>(i)).rec);
                    resultsArr.push_back(serializeTrack(track));
                }
                req.reply(Json{{"results", std::move(resultsArr)}});
                return;
            }

            const auto spansStart = std::chrono::steady_clock::now();
            const Search::SearchQuery parsed = req.includeSpans
                ? Search::SearchQuery::parse(req.query.toStdString())
                : Search::SearchQuery{};
            Json resultsArr = Json::array();
            for (int i = start; i < end; ++i) {
                const auto &scored = res.results.at(static_cast<std::size_t>(i));
                const Track track = Search::trackFromRecord(scored.rec);
                Json entry{
                    {"score", scored.score},
                    {"track", serializeTrack(track)},
                };
                if (req.includeSpans) {
                    entry["spans"] = computeResultSpans(track, parsed, req.fuzzy);
                }
                resultsArr.push_back(std::move(entry));
            }
            const auto spansEnd = std::chrono::steady_clock::now();
            const qint64 spansUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - spansStart).count();
            const qint64 totalUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - submitStart).count();

            req.reply(Json{
                {"query_id", static_cast<qint64>(req.queryId)},
                {"index_state", jsonqt::jstr(searchIndexStateName())},
                {"indexed_tracks", res.indexedTracks},
                {"total_matches", res.totalMatches},
                {"hidden_matches", res.hiddenMatches},
                {"offset", start},
                {"limit", req.limit},
                {"has_more", end < totalResults},
                {"timing_us", Json{
                    {"parse_us", res.parseUs},
                    {"match_us", res.matchUs},
                    {"spans_us", spansUs},
                    {"total_us", totalUs},
                    {"narrowing_cache_hit", res.narrowingCacheHit},
                }},
                {"results", std::move(resultsArr)},
            });
        });
}

Json RuntimeIpcV2::handleSearchStatus()
{
    (void)ensureSearchWorker();
    return Json{
        {"index_state", jsonqt::jstr(searchIndexStateName())},
        {"indexed_tracks", m_indexedTracks},
        {"last_error", jsonqt::jstr(m_searchLastError)},
    };
}

Json RuntimeIpcV2::handleSearchRebuild()
{
    auto *worker = ensureSearchWorker();
    m_searchState = m_indexedTracks > 0 ? SearchIndexState::Refreshing : SearchIndexState::Loading;
    worker->post([worker]() { worker->rebuildIndex(); });
    return Json{
        {"rebuilding", true},
        {"index_state", jsonqt::jstr(searchIndexStateName())},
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
                {"name", jsonqt::jstr(r.name)},
                {"path", jsonqt::jstr(r.path)},
                {"scan_enabled", r.scanEnabled},
                {"library_enabled", r.libraryEnabled},
            });
        }
        for (const LinkRoot &lr : m_core.m_database->linkRoots()) {
            linkRoots.push_back(Json{
                {"id", lr.id},
                {"name", jsonqt::jstr(lr.name)},
                {"source_prefix", jsonqt::jstr(lr.sourcePrefix)},
                {"target_prefix", jsonqt::jstr(lr.targetPrefix)},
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
        {"home_dir", jsonqt::jstr(homeDirQ())},
    };
}

Json RuntimeIpcV2::handleFilesList(const Json &args)
{
    const QString modeRaw = jsonqt::qstr(args, "mode").trimmed().toLower();
    const QString mode = modeRaw.isEmpty() ? QStringLiteral("library") : modeRaw;
    if (mode != QLatin1String("library") && mode != QLatin1String("system")) {
        return makeError(QStringLiteral("files-list \"mode\" must be library or system"), QStringLiteral("invalid-request"));
    }
    QString directory = jsonqt::qstr(args, "directory");
    if (!directory.isEmpty()) directory = cleanPathQ(directory);
    const QString sortKey = jsonqt::qstr(args, "sort").trimmed().toLower();
    const bool descending = jsonqt::qstr(args, "dir").trimmed().toLower() == QLatin1String("desc");
    const bool showUnsupported = jsonqt::boolField(args, "show_unsupported", false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sortTracks = [sortKey, descending](QVector<Track> &tracks) {
        if (sortKey.isEmpty() || sortKey == QLatin1String("name")) {
            std::stable_sort(tracks.begin(), tracks.end(), [descending](const Track &a, const Track &b) {
                const int cmp = QString::localeAwareCompare(
                    QString::fromStdString(a.filename), QString::fromStdString(b.filename));
                if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
                return a.path < b.path;
            });
            return;
        }
        MusicSort::SortField field = MusicSort::SortField::FileName;
        if (sortKey == QLatin1String("title")) field = MusicSort::SortField::Title;
        else if (sortKey == QLatin1String("artist")) field = MusicSort::SortField::Artist;
        else if (sortKey == QLatin1String("album")) field = MusicSort::SortField::AlbumTitle;
        else if (sortKey == QLatin1String("duration")) field = MusicSort::SortField::Duration;
        else if (sortKey == QLatin1String("rating")) field = MusicSort::SortField::Rating;
        else if (sortKey == QLatin1String("size")) field = MusicSort::SortField::FileSize;
        else if (sortKey == QLatin1String("track")) field = MusicSort::SortField::TrackNumber;
        const auto cmp = MusicSort::makeComparator<Track>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
        std::stable_sort(tracks.begin(), tracks.end(), cmp);
    };

    const auto computeParent = [](const QString &dir) -> QString {
        if (dir.isEmpty() || dir == QLatin1String("/")) return {};
        return absoluteParentDirQ(dir);
    };

    // An entry page counts directories, sidecars and tracks against one cursor.
    // The track-only contract returns complete auxiliary arrays on every call.
    const bool pageEntries = jsonqt::boolField(args, "page_entries", false);
    auto entryPage = [this, mode, computeParent, offset, limit](const QString &path, const Json &dirs,
                                                                const Json &other, const QVector<Track> &tracks) {
        const qsizetype dirsCount = dirs.is_array() ? static_cast<qsizetype>(dirs.size()) : 0;
        const qsizetype otherCount = other.is_array() ? static_cast<qsizetype>(other.size()) : 0;
        const qsizetype total = dirsCount + otherCount + tracks.size();
        if (total > kMaxCollectionLimit || offset > total || limit <= 0 || limit > 500)
            return makeError(QStringLiteral("Invalid Files page range"), QStringLiteral("invalid-request"));

        // Bind all pages to the same ordered membership even when the count is unchanged.
        muzaiten::native::Sha256Hasher hash;
        auto include = [&hash](char kind, const QString &name) {
            const QByteArray bytes = QByteArray(1, kind) + name.toUtf8() + '\0';
            hash.update(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
        };
        if (dirs.is_array()) {
            for (const auto &dir : dirs) include('d', jsonqt::qstr(dir, "path"));
        }
        if (other.is_array()) {
            for (const auto &file : other) include('f', jsonqt::qstr(file, "path"));
        }
        for (const auto &track : tracks) include('t', QString::fromStdString(track.path));

        Json directories = Json::array();
        Json unsupported = Json::array();
        Json audio = Json::array();
        qsizetype bytes = 0;
        int cursor = offset;
        for (; cursor < total && cursor - offset < limit; ++cursor) {
            Json *dest;
            Json row;
            if (cursor < dirsCount) {
                dest = &directories;
                row = dirs.at(static_cast<std::size_t>(cursor));
            } else if (cursor < dirsCount + otherCount) {
                dest = &unsupported;
                row = other.at(static_cast<std::size_t>(cursor - dirsCount));
            } else {
                dest = &audio;
                row = serializeTrack(tracks.at(cursor - dirsCount - otherCount));
            }
            bytes += static_cast<qsizetype>(muzaiten::native::dumpJsonSafe(row).size()) + 1;
            if (bytes > 512 * 1024) {
                if (cursor == offset) return makeError(QStringLiteral("File metadata exceeds the page budget"));
                break;
            }
            dest->push_back(std::move(row));
        }
        return Json{
            {"mode", jsonqt::jstr(mode)},
            {"directory", jsonqt::jstr(path)},
            {"parent_directory", jsonqt::jstr(computeParent(path))},
            {"page_entries", true},
            {"listing_key", hash.finalizeHex()},
            {"directories", std::move(directories)},
            {"unsupported_files", std::move(unsupported)},
            {"tracks", std::move(audio)},
            {"total_count", static_cast<int>(total)},
            {"offset", offset},
            {"limit", limit},
            {"has_more", cursor < total},
        };
    };

    if (mode == QLatin1String("system")) {
        if (directory.isEmpty()) directory = homeDirQ();
        if (!pathIsDirQ(directory)) {
            return makeError(QStringLiteral("Directory does not exist"), QStringLiteral("not-found"));
        }
        struct FsEntryInfo {
            QString name;
            QString absPath;
            bool isDir = false;
            qint64 size = 0;
            qint64 mtimeSecs = 0;
        };
        QVector<FsEntryInfo> entries;
        std::error_code dirEc;
        for (std::filesystem::directory_iterator it(toFsPath(directory), dirEc), end;
             !dirEc && it != end; it.increment(dirEc)) {
            const std::string entryUtf8 = it->path().string();
            struct stat lst{};
            if (::lstat(entryUtf8.c_str(), &lst) != 0) continue;
            if (S_ISLNK(lst.st_mode)) continue;
            if (!S_ISDIR(lst.st_mode) && !S_ISREG(lst.st_mode)) continue;
            if (::access(entryUtf8.c_str(), R_OK) != 0) continue;
            const QString rawPath = QString::fromUtf8(entryUtf8.data(), static_cast<qsizetype>(entryUtf8.size()));
            const QString absPath = cleanAbsolutePathQ(rawPath);
            entries.push_back(FsEntryInfo{
                fileNameQ(absPath),
                absPath,
                S_ISDIR(lst.st_mode),
                static_cast<qint64>(lst.st_size),
                static_cast<qint64>(lst.st_mtime),
            });
        }
        std::sort(entries.begin(), entries.end(), [](const FsEntryInfo &a, const FsEntryInfo &b) {
            if (a.isDir != b.isDir) return a.isDir;
            return a.name < b.name;
        });
        Json dirsArr = Json::array();
        Json unsupportedArr = Json::array();
        QStringList audioPaths;
        QHash<QString, FsEntryInfo> audioInfos;
        for (const FsEntryInfo &entry : entries) {
            if (entry.isDir) {
                dirsArr.push_back(Json{
                    {"name", jsonqt::jstr(entry.name)},
                    {"path", jsonqt::jstr(entry.absPath)},
                });
            } else if (LibraryScanner::isSupportedAudioFile(entry.absPath.toStdString())) {
                audioPaths.push_back(entry.absPath);
                audioInfos.insert(entry.absPath, entry);
            } else if (showUnsupported) {
                unsupportedArr.push_back(Json{
                    {"name", jsonqt::jstr(entry.name)},
                    {"path", jsonqt::jstr(entry.absPath)},
                    {"size", entry.size},
                });
            }
        }
        QVector<Track> tracks;
        tracks.reserve(audioPaths.size());
        const std::vector<Track> known = (m_core.m_database != nullptr && !audioPaths.isEmpty())
            ? m_core.m_database->tracksForPaths(jsonqt::stdListFromQStrList(audioPaths))
            : std::vector<Track>{};
        for (qsizetype i = 0; i < audioPaths.size(); ++i) {
            Track t = (static_cast<std::size_t>(i) < known.size()
                       && !known.at(static_cast<std::size_t>(i)).path.empty())
                ? known.at(static_cast<std::size_t>(i))
                : Track{};
            if (t.path.empty()) {
                const FsEntryInfo info = audioInfos.value(audioPaths.at(i));
                t.path = audioPaths.at(i).toStdString();
                t.parentDir = directory.toStdString();
                t.filename = info.name.toStdString();
                t.title = completeBaseNameQ(info.absPath).toStdString();
                t.fileSize = info.size;
                t.fileMtime = info.mtimeSecs;
                t.codec = suffixLowerQ(info.absPath).toStdString();
            }
            tracks.push_back(std::move(t));
        }
        sortTracks(tracks);
        if (pageEntries) return entryPage(directory, dirsArr, unsupportedArr, tracks);
        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        Json tracksArr = Json::array();
        for (int i = start; i < end; ++i) tracksArr.push_back(serializeTrack(tracks.at(i)));
        return Json{
            {"mode", "system"},
            {"directory", jsonqt::jstr(directory)},
            {"parent_directory", jsonqt::jstr(computeParent(directory))},
            {"root_directories", Json::array()},
            {"directories", std::move(dirsArr)},
            {"total_count", total},
            {"offset", start},
            {"limit", limit},
            {"has_more", end < total},
            {"tracks", std::move(tracksArr)},
            {"unsupported_files", std::move(unsupportedArr)},
        };
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finishLibrary = [this, directory, computeParent, sortTracks, offset, limit, sharedReply, pageEntries, entryPage](
                             LibraryReader::DirectoryRows rows) mutable {
        sortTracks(rows.tracks);
        Json dirsArr = Json::array();
        for (const QString &d : rows.directories) {
            dirsArr.push_back(Json{
                {"name", jsonqt::jstr(fileNameQ(d).isEmpty() ? d : fileNameQ(d))},
                {"path", jsonqt::jstr(d)},
            });
        }
        if (pageEntries) {
            if (*sharedReply) (*sharedReply)(entryPage(directory, dirsArr, Json::array(), rows.tracks));
            return;
        }
        const int total = static_cast<int>(rows.tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        Json tracksArr = Json::array();
        for (int i = start; i < end; ++i) tracksArr.push_back(serializeTrack(rows.tracks.at(i)));
        if (*sharedReply) {
            (*sharedReply)(Json{
                {"mode", "library"},
                {"directory", jsonqt::jstr(directory)},
                {"parent_directory", jsonqt::jstr(computeParent(directory))},
                {"root_directories", jsonqt::toJsonStringArray(rows.rootDirectories)},
                {"directories", std::move(dirsArr)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
                {"has_more", end < total},
                {"tracks", std::move(tracksArr)},
                {"unsupported_files", Json::array()},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    if (reader->readsLocalCatalogue()) {
        reader->localDirectory(ctx->token(), 1, directory,
            [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Directory listing failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                finishLibrary(std::move(*res.value));
            });
        return Json::object();
    }

    reader->read(ctx->token(), 1,
        [directory](LibraryReader::Stores &stores) -> LibraryReader::DirectoryRows {
            LibraryReader::DirectoryRows rows;
            const std::string dirStd = directory.toStdString();
            rows.directories = jsonqt::qstrListFromStd(stores.library.localLibraryDirectories(dirStd));
            if (!dirStd.empty()) {
                const auto v = stores.library.tracksForDirectory(dirStd);
                rows.tracks = QVector<Track>(v.begin(), v.end());
                if (rows.directories.isEmpty() && rows.tracks.isEmpty()) {
                    rows.rootDirectories = jsonqt::qstrListFromStd(stores.library.localLibraryDirectories({}));
                }
            }
            return rows;
        },
        [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Directory listing failed") : QString::fromStdString(res.error.message)));
                return;
            }
            finishLibrary(std::move(*res.value));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleFilesImportDirectory(const Json &args)
{
    const QString dir = jsonqt::qstr(args, "directory").trimmed();
    if (dir.isEmpty()) {
        return makeError(QStringLiteral("files-import-directory requires \"directory\""), QStringLiteral("invalid-request"));
    }
    const QString cleaned = cleanPathQ(dir);
    if (!pathIsDirQ(cleaned)) {
        return makeError(QStringLiteral("Directory does not exist"), QStringLiteral("not-found"));
    }
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->startScan(cleaned, 0);
    return Json{
        {"started", true},
        {"directory", jsonqt::jstr(cleaned)},
        {"running", m_core.m_scanService->running()},
    };
}

// ============================================================================
// 7. History & Scrobblers
// ============================================================================


void RuntimeIpcV2::onClientDisconnected(quint64 clientId)
{
    if (clientId == 0) return;
    m_playlistImportPreviews.remove(clientId);
    cleanupClientArtworkSync(clientId);
    m_clientTelemetryStates.remove(clientId);
    for (int kind = 0; kind <= static_cast<int>(LibraryReadKind::TrackSource); ++kind) {
        auto it = m_libraryReadSlots.find(qMakePair(clientId, kind));
        if (it != m_libraryReadSlots.end()) {
            it->guard.reset();
            m_libraryReadSlots.erase(it);
        }
    }
    cancelClientSignIns(clientId);
    QVector<QString> toClose;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it.value().clientId == clientId) toClose.push_back(it.key());
    }
    for (const QString &routeId : toClose) {
        failCatalogueArtworkForRoute(routeId);
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        if (m_core.m_extensions != nullptr) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}


Json RuntimeIpcV2::handleSemanticProvider(const Json &args, bool download)
{
    auto *service = m_core.m_analysisService;
    const QString binary = AppCore::featuresBinary();
    if (!service || binary.isEmpty()) {
        return makeError(QStringLiteral("The audio analysis helper is unavailable"), QStringLiteral("unavailable"));
    }
    if (download) {
        const QString components = jsonqt::qstr(args, "components");
        if ((components != QLatin1String("full") && components != QLatin1String("audio"))
            || !jsonqt::boolField(args, "confirmed", false)) {
            return makeError(QStringLiteral("Confirm which semantic model components to download"), QStringLiteral("invalid-request"));
        }
        if (service->modelRunning()) return makeError(QStringLiteral("A model download is already running"), QStringLiteral("busy"));
        m_semanticModelNotice.clear();
        service->downloadSemanticModel(binary, components);
        return Json{{"started", service->modelRunning()}};
    }
    if (service->semanticStatusRunning()) {
        return makeError(QStringLiteral("The semantic provider is already being checked"), QStringLiteral("busy"));
    }
    const quint64 expected = std::max(m_semanticStatusSerial + 1, service->nextSemanticStatusGeneration());
    m_semanticStatusSerial = expected;
    auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
    const auto serviceAlive = service->aliveToken();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn, service, serviceAlive, expected]() {
        conn->disconnect();
        if (serviceAlive.alive()) service->cancelSemanticStatus(expected);
    }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    *conn = service->semanticStatusFinished.connectScoped(
        alive,
        [this, alive, conn, send, expected](quint64 serial, Json result, const QString &error) {
            if (serial != expected) return;
            conn->disconnect();
            if (!alive.alive() || !*send) return;
            if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("semantic-provider-error")));
            if (!result.is_object()) result = Json::object();
            result["model_running"] = (m_core.m_analysisService != nullptr && m_core.m_analysisService->modelRunning());
            result["model_notice"] = jsonqt::jstr(m_semanticModelNotice);
            (*send)(result);
        });
    if (!service->requestSemanticStatus(binary, expected)) {
        conn->disconnect();
        if (*send) {
            (*send)(makeError(QStringLiteral("The audio analysis helper is shutting down"),
                              QStringLiteral("unavailable")));
        }
    }
    return Json::object();
}

Json RuntimeIpcV2::handleAnalysisSemanticConfig(const Json &args)
{
    if (!m_core.m_analysisService || !m_core.m_state) {
        return makeError(QStringLiteral("Semantic analysis is unavailable"));
    }
    const Json *enabled = jsonqt::findField(args, "enabled");
    const Json *providerPath = jsonqt::findField(args, "provider_path");
    const auto enabledKey = QStringLiteral("analysis.semantic.enabled");
    const auto providerKey = QStringLiteral("analysis.semantic.providerPath");
    if (enabled != nullptr && !enabled->is_boolean()) {
        return makeError(QStringLiteral("enabled must be a boolean"), QStringLiteral("invalid-request"));
    }
    if (providerPath != nullptr && (!providerPath->is_string()
        || (!jsonqt::qstrVal(*providerPath).isEmpty() && !pathIsExecutableQ(jsonqt::qstrVal(*providerPath))))) {
        return makeError(QStringLiteral("Choose an executable semantic provider"), QStringLiteral("invalid-request"));
    }
    const std::string enabledKeyStd = enabledKey.toStdString();
    const std::string providerKeyStd = providerKey.toStdString();
    if (enabled != nullptr) m_core.m_state->setSetting(enabledKeyStd,
        enabled->get<bool>() ? "true" : "false");
    if (providerPath != nullptr) m_core.m_state->setSetting(providerKeyStd, jsonqt::qstrVal(*providerPath).toStdString());
    if (enabled != nullptr || providerPath != nullptr) {
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("semantic_config")});
    }
    return Json{
        {"enabled", m_core.m_state->setting(enabledKeyStd) == "true"},
        {"provider_path", m_core.m_state->setting(providerKeyStd)},
        {"model_running", m_core.m_analysisService->modelRunning()},
        {"model_notice", jsonqt::jstr(m_semanticModelNotice)},
    };
}

Json RuntimeIpcV2::handleAnalysisStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct AnalysisSnapshot {
        FeatureStore::Status fs;
        qint64 totalTracks = 0;
        bool storeOpen = false;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> AnalysisSnapshot {
            AnalysisSnapshot snap;
            snap.storeOpen = stores.features.isOpen();
            if (snap.storeOpen) {
                snap.fs = stores.features.status();
            }
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        snap.totalTracks = static_cast<qint64>(files->size());
                    }
                }
            } else {
                snap.totalTracks = static_cast<qint64>(stores.library.allTracks().size());
            }
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<AnalysisSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Analysis status read failed")
                                                                   : QString::fromStdString(res.error.message)));
                return;
            }
            const AnalysisSnapshot &snap = *res.value;
            const AnalysisStatus svc = m_core.m_analysisService != nullptr
                ? m_core.m_analysisService->status()
                : AnalysisStatus{};
            const QString binary = AppCore::featuresBinary();
            const bool available = m_core.m_analysisService != nullptr && !binary.isEmpty();

            QString provider = m_core.m_state != nullptr
                ? QString::fromStdString(m_core.m_state->setting("analysis.semantic.providerPath")).trimmed()
                : QString{};
            if (provider.isEmpty() && !snap.fs.embeddingModel.empty()) {
                provider = QString::fromStdString(snap.fs.embeddingModel);
            }
            if (provider.isEmpty() && available) {
                provider = QStringLiteral("dsp");
            }

            const qint64 analyzed = std::max<qint64>(0, snap.fs.ok);
            const qint64 failed = std::max<qint64>(0, snap.fs.failed);
            const qint64 total = std::max<qint64>(snap.totalTracks, analyzed + failed);
            const qint64 pending = std::max<qint64>(0, total - analyzed - failed);

            double progress = 0.0;
            if (svc.running && jsonqt::hasField(svc.progress, "done")
                && jsonqt::hasField(svc.progress, "total")) {
                const double pDone = jsonqt::doubleField(svc.progress, "done", 0.0);
                const double pTotal = jsonqt::doubleField(svc.progress, "total", 0.0);
                if (pTotal > 0.0) progress = std::clamp(pDone / pTotal, 0.0, 1.0);
            } else if (total > 0) {
                progress = std::clamp(static_cast<double>(analyzed) / static_cast<double>(total), 0.0, 1.0);
            }

            QString message;
            if (svc.running) {
                message = svc.phase.isEmpty()
                    ? QStringLiteral("Audio analysis is running.")
                    : QStringLiteral("Audio analysis running (%1).").arg(svc.phase);
            } else if (!available) {
                message = QStringLiteral("Audio analysis helper binary (muzaiten) was not found.");
            } else if (total == 0) {
                message = QStringLiteral("No tracks in library to analyze.");
            } else if (pending == 0) {
                message = QStringLiteral("All %1 tracks analyzed.").arg(analyzed);
            } else {
                message = QStringLiteral("%1 of %2 tracks analyzed (%3 pending).")
                    .arg(analyzed).arg(total).arg(pending);
            }

            (*sharedReply)(Json{
                {"running", svc.running},
                {"available", available},
                {"provider", jsonqt::jstr(provider)},
                {"analyzed_tracks", analyzed},
                {"total_tracks", total},
                {"pending_tracks", pending},
                {"failed_tracks", failed},
                {"progress", std::round(progress * 10000.0) / 10000.0},
                {"message", jsonqt::jstr(message)},
                {"phase", jsonqt::jstr(svc.phase)},
                {"elapsed_secs", svc.elapsedSecs},
                {"embedded_groups", snap.fs.embeddedGroups},
                {"embedding_model", jsonqt::jstr(snap.fs.embeddingModel)},
                {"dsp_version", jsonqt::jstr(snap.fs.dspVersion)},
                {"expected_dsp_version", jsonqt::jstr(snap.fs.expectedDspVersion)},
                {"index_maintenance_running", m_core.featureIndexMaintenanceRunning()},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleAnalysisStart(const Json &args)
{
    if (m_core.m_analysisService == nullptr) {
        return makeError(QStringLiteral("Analysis service is unavailable"), QStringLiteral("unavailable"));
    }
    if (m_core.m_analysisService->running()) {
        return Json{
            {"running", true},
            {"started", false},
            {"message", "Audio analysis is already running."},
        };
    }
    const QString binary = AppCore::featuresBinary();
    if (binary.isEmpty()) {
        return makeError(QStringLiteral("Audio analysis helper binary (muzaiten) was not found."),
                         QStringLiteral("unavailable"));
    }
    const int power = std::clamp(jsonqt::intField(args, "power", 0), 0, 2);
    const bool force = jsonqt::boolField(args, "force", false);
    m_core.m_analysisService->start(binary, power);
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("analysis")});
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
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("analysis")});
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct SemanticSnap {
        bool storeOpen = false;
        FeatureStore::Status fs;
        FeatureStore::SemanticGeneration gen;
        qint64 totalTracks = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> SemanticSnap {
            SemanticSnap snap;
            snap.storeOpen = stores.features.isOpen();
            if (snap.storeOpen) {
                snap.fs = stores.features.status();
                snap.gen = stores.features.activeSemanticGeneration();
            }
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        snap.totalTracks = static_cast<qint64>(files->size());
                    }
                }
            } else {
                snap.totalTracks = static_cast<qint64>(stores.library.allTracks().size());
            }
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<SemanticSnap> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Semantic search status read failed")
                                                                   : QString::fromStdString(res.error.message)));
                return;
            }
            const SemanticSnap &snap = *res.value;
            const bool binaryAvailable = !AppCore::featuresBinary().isEmpty();
            const QString providerPath = m_core.m_state != nullptr
                ? QString::fromStdString(m_core.m_state->setting("analysis.semantic.providerPath")).trimmed()
                : QString{};
            const std::string &model = !snap.gen.model.empty() ? snap.gen.model : snap.fs.embeddingModel;
            const bool available = binaryAvailable && (!providerPath.isEmpty() || snap.gen.valid());
            const bool ready = binaryAvailable && snap.storeOpen && snap.fs.embeddedGroups > 0 && snap.gen.valid();

            QString message;
            if (ready) {
                message = QStringLiteral("Semantic search ready (%1 indexed groups).").arg(snap.fs.embeddedGroups);
            } else if (!binaryAvailable) {
                message = QStringLiteral("Semantic search helper binary (muzaiten) was not found.");
            } else if (!snap.storeOpen || snap.fs.embeddedGroups <= 0 || !snap.gen.valid()) {
                message = QStringLiteral("No semantic embeddings are indexed yet. Run audio analysis with a semantic provider first.");
            } else {
                message = QStringLiteral("Semantic search is unavailable.");
            }

            (*sharedReply)(Json{
                {"available", available},
                {"ready", ready},
                {"indexed_tracks", snap.fs.embeddedGroups},
                {"total_tracks", snap.totalTracks},
                {"model", jsonqt::jstr(model)},
                {"message", jsonqt::jstr(message)},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleSemanticSearchQuery(const Json &args)
{
    const QString query = jsonqt::qstr(args, "query").trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("semantic-search-query requires a non-empty \"query\""),
                         QStringLiteral("invalid-request"));
    }
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 0, 0, kMaxCollectionLimit);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct SemanticQueryPrecheck {
        bool ready = false;
        FeatureStore::SemanticGeneration gen;
        QString reason;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> SemanticQueryPrecheck {
            SemanticQueryPrecheck pre;
            if (!stores.features.isOpen()) {
                pre.reason = QStringLiteral("Feature store is not open. Run audio analysis first.");
                return pre;
            }
            const auto st = stores.features.status();
            const auto gen = stores.features.activeSemanticGeneration();
            if (st.embeddedGroups <= 0 || !gen.valid()) {
                pre.reason = QStringLiteral("Semantic search embeddings are not available. Run audio analysis with a semantic provider first.");
                return pre;
            }
            pre.ready = true;
            pre.gen = gen;
            return pre;
        },
        [this, ctx, query, limit, sharedReply](Async::Result<SemanticQueryPrecheck> preRes) mutable {
            if (!*sharedReply) return;
            if (!preRes.ok() || !preRes.value) {
                const QString msg = preRes.error.message.empty()
                    ? QStringLiteral("Semantic search read failed")
                    : QString::fromStdString(preRes.error.message);
                (*sharedReply)(Json{
                    {"error", jsonqt::jstr(msg)},
                    {"code", "unavailable"},
                    {"message", jsonqt::jstr(msg)},
                });
                return;
            }
            if (!preRes.value->ready) {
                const QString msg = preRes.value->reason;
                (*sharedReply)(Json{
                    {"error", jsonqt::jstr(msg)},
                    {"code", "unavailable"},
                    {"message", jsonqt::jstr(msg)},
                });
                return;
            }

            const FeatureStore::SemanticGeneration gen = preRes.value->gen;
            const StoreFile settingsFile = m_core.m_stores.settings(false);
            const QString featuresPath = m_core.featuresPath();
            auto *ownerLoop = m_loop;
            const auto alive = m_alive.token();

            muzaiten::native::ThreadPool::global().submitDetached(
                [this, ownerLoop, alive, query, limit, gen, settingsFile, featuresPath, sharedReply]() mutable {
                const std::string queryStd = query.toStdString();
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

                QString embedErr;
                if (queryVec.empty()) {
                    const auto emb = QueryEmbedding::viaFeatures(queryStd, settingsFile, featuresPath.toStdString(), 15000);
                    if (!emb.ok()) {
                        embedErr = emb.error.empty()
                            ? QStringLiteral("Semantic query embedding provider is unavailable.")
                            : QString::fromStdString(emb.error);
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
                        if (!embedErr.isEmpty() || queryVec.empty()) {
                            const QString msg = embedErr.isEmpty()
                                ? QStringLiteral("Semantic query embedding provider is unavailable.")
                                : embedErr;
                            (*sharedReply)(Json{
                                {"error", jsonqt::jstr(msg)},
                                {"code", "unavailable"},
                                {"message", jsonqt::jstr(msg)},
                            });
                            return;
                        }

                        struct RankedTrack {
                            double score = 0.0;
                            qint64 groupId = -1;
                            Track track;
                        };
                        auto rankCtx = std::make_shared<muzaiten::native::AliveGuard>();
                        const int rankLimit = limit > 0 ? limit : kMaxCollectionLimit;
                        ensureLibraryReader()->read(
                            rankCtx->token(), 1,
                            [queryVec = std::move(queryVec), rankLimit](LibraryReader::Stores &stores) -> QVector<RankedTrack> {
                                std::vector<FeatureStore::SemanticRankMatch> matches =
                                    stores.features.rankSemantic(queryVec, rankLimit);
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
                                    if (static_cast<int>(matches.size()) > rankLimit) {
                                        matches.resize(static_cast<std::size_t>(rankLimit));
                                    }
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

                                QVector<RankedTrack> results;
                                results.reserve(static_cast<qsizetype>(matches.size()));
                                for (const auto &m : matches) {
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
                                            if (!t.path.empty()) {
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
                            [this, alive, rankCtx, query, limit, sharedReply](Async::Result<QVector<RankedTrack>> rankRes) mutable {
                                if (!alive.alive() || !*sharedReply) return;
                                if (!rankRes.ok() || !rankRes.value) {
                                    (*sharedReply)(makeError(rankRes.error.message.empty()
                                                                 ? QStringLiteral("Semantic search ranking failed")
                                                                 : QString::fromStdString(rankRes.error.message)));
                                    return;
                                }
                                Json arr = Json::array();
                                for (const RankedTrack &item : *rankRes.value) {
                                    arr.push_back(Json{
                                        {"score", std::round(item.score * 10000.0) / 10000.0},
                                        {"group_id", item.groupId},
                                        {"track", serializeTrack(item.track)},
                                    });
                                }
                                const int totalCount = static_cast<int>(arr.size());
                                (*sharedReply)(Json{
                                    {"query", jsonqt::jstr(query)},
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

void RuntimeIpcV2::replyWithCheckpointsList(const QString &folderOverride, IpcServer::Reply reply)
{
    Json recoveryStatus = Json::object();
    QString folder = folderOverride.trimmed();
    if (m_core.m_recoveryFolder != nullptr) {
        recoveryStatus = m_core.m_recoveryFolder->status();
        if (folder.isEmpty()) {
            folder = jsonqt::qstr(recoveryStatus, "folder");
        }
    }
    if (folder.isEmpty() && m_core.m_database != nullptr) {
        folder = QString::fromStdString(m_core.m_database->setting("recovery.folder")).trimmed();
    }

    if (folder.isEmpty() || !pathIsDirQ(folder)) {
        Json out{
            {"recovery_folder", jsonqt::jstr(folder)},
            {"checkpoints", Json::array()},
        };
        if (recoveryStatus.is_object() && !recoveryStatus.empty()) out["recovery_status"] = recoveryStatus;
        if (!folder.isEmpty()) {
            out["message"] = "Recovery folder is unavailable or is not a directory.";
        }
        reply(out);
        return;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    muzaiten::native::ThreadPool::global().submitDetached(
        [ownerLoop, alive, folder, recoveryStatus, sharedReply]() mutable {
        Json checkpointsArr = Json::array();
        QString discoveryError;
        const std::filesystem::path fsFolder = toFsPath(folder);
        const qint64 dirSize = checkpointDirSizeBytes(folder);
        const auto scan = muzaiten::domain::discoverCheckpoints(
            fsFolder, {}, {}, muzaiten::domain::CheckpointDiscovery::IncludeEarlier);
        if (!scan) {
            discoveryError = QString::fromStdString(scan.error().detail);
        } else {
            for (const auto &lineage : scan->lineages) {
                for (const auto &point : lineage.points) {
                    const QString installation = QString::fromStdString(point.manifest.lineage.installation);
                    const QString coreOrigin = QString::fromStdString(point.manifest.lineage.coreOrigin);
                    const QString historyOrigin = QString::fromStdString(point.manifest.lineage.historyOrigin);
                    QString generation;
                    QString digestHex;
                    if (!point.manifest.segments.empty()) {
                        const auto &tip = point.manifest.segments.back();
                        generation = QString::fromStdString(tip.generation);
                        digestHex = checkpointDigestHex(tip);
                    }
                    const QString id = QStringLiteral("%1:%2:%3")
                        .arg(installation, generation, digestHex.left(16));
                    const qint64 createdAt = static_cast<qint64>(
                        (point.manifest.completedAtMs > 0 ? point.manifest.completedAtMs : point.manifest.capturedAtMs) / 1000);
                    const QString kind = checkpointKindName(point.kind);
                    const QString timeLabel = createdAt > 0
                        ? formatEpochUtcYmdHm(createdAt)
                        : QStringLiteral("unknown time");
                    const QString label = QStringLiteral("%1 checkpoint (%2)").arg(kind, timeLabel);

                    checkpointsArr.push_back(Json{
                        {"id", jsonqt::jstr(id)},
                        {"label", jsonqt::jstr(label)},
                        {"kind", jsonqt::jstr(kind)},
                        {"created_at", createdAt},
                        {"path", jsonqt::jstr(folder)},
                        {"track_count", 0},
                        {"playlist_count", 0},
                        {"size_bytes", dirSize},
                        {"generation", jsonqt::jstr(generation)},
                        {"digest", jsonqt::jstr(digestHex)},
                        {"segment_count", static_cast<int>(point.manifest.segments.size())},
                        {"lineage", Json{
                            {"installation", jsonqt::jstr(installation)},
                            {"core_origin", jsonqt::jstr(coreOrigin)},
                            {"history_origin", jsonqt::jstr(historyOrigin)},
                        }},
                    });
                }
            }
        }

        muzaiten::native::postGuarded(
            *ownerLoop, alive,
            [folder, recoveryStatus, checkpointsArr = std::move(checkpointsArr), discoveryError, sharedReply]() mutable {
                if (!*sharedReply) return;
                Json out{
                    {"recovery_folder", jsonqt::jstr(folder)},
                    {"checkpoints", std::move(checkpointsArr)},
                };
                if (recoveryStatus.is_object() && !recoveryStatus.empty()) out["recovery_status"] = recoveryStatus;
                if (!discoveryError.isEmpty()) out["message"] = jsonqt::jstr(discoveryError);
                (*sharedReply)(out);
            });
    });
}

Json RuntimeIpcV2::handleCheckpointsList(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const QString overridePath = jsonqt::qstr(args, "path").trimmed();
    replyWithCheckpointsList(overridePath, std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleCheckpointRestore(const Json &args)
{
    const QString id = jsonqt::qstr(args, "id").trimmed();
    QString folder = jsonqt::qstr(args, "path").trimmed();
    const QString destination = jsonqt::qstr(args, "destination").trimmed();
    const bool acceptPrefix = jsonqt::boolField(args, "accept_prefix", false);

    if (folder.isEmpty() && m_core.m_recoveryFolder != nullptr) {
        folder = jsonqt::qstr(m_core.m_recoveryFolder->status(), "folder");
    }
    if (folder.isEmpty() && m_core.m_database != nullptr) {
        folder = QString::fromStdString(m_core.m_database->setting("recovery.folder")).trimmed();
    }
    if (id.isEmpty()) {
        return makeError(QStringLiteral("checkpoint-restore requires \"id\""), QStringLiteral("invalid-request"));
    }
    if (folder.isEmpty() || !pathIsDirQ(folder)) {
        return makeError(QStringLiteral("Recovery checkpoint folder is not configured or does not exist"),
                         QStringLiteral("not-found"));
    }

    const AppPaths::Profile activeProfile = m_core.m_stores.profile();
    if (!destination.isEmpty()) {
        const std::filesystem::path destFs = toFsPath(destination);
        if (pathOverlapsProfile(fromFsPath(destFs), activeProfile)) {
            return makeError(QStringLiteral("Restore destination cannot overlap the active runtime profile directory"),
                             QStringLiteral("invalid-request"));
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    muzaiten::native::ThreadPool::global().submitDetached(
        [ownerLoop, alive, id, folder, destination, acceptPrefix, sharedReply]() mutable {
        const std::filesystem::path sourceFs = toFsPath(folder);
        const auto scan = muzaiten::domain::discoverCheckpoints(
            sourceFs, {}, {}, muzaiten::domain::CheckpointDiscovery::IncludeEarlier);
        Json out = Json::object();
        if (!scan) {
            out = makeError(QString::fromStdString(scan.error().detail), QStringLiteral("unavailable"));
        } else {
            std::optional<muzaiten::domain::CheckpointRecoveryPoint> matched;
            for (const auto &lineage : scan->lineages) {
                for (const auto &point : lineage.points) {
                    if (point.manifest.segments.empty()) continue;
                    const auto &tip = point.manifest.segments.back();
                    const QString installation = QString::fromStdString(point.manifest.lineage.installation);
                    const QString generation = QString::fromStdString(tip.generation);
                    const QString digestHex = checkpointDigestHex(tip);
                    const QString compositeId = QStringLiteral("%1:%2:%3").arg(installation, generation, digestHex.left(16));
                    if (id == compositeId || id == digestHex || id == generation
                        || (id == QLatin1String("latest") && point.kind == muzaiten::domain::CheckpointPointKind::Current)) {
                        matched = point;
                        break;
                    }
                }
                if (matched) break;
            }
            if (!matched) {
                out = makeError(QStringLiteral("Checkpoint \"%1\" was not found in recovery folder").arg(id),
                                QStringLiteral("not-found"));
            } else {
                const auto &tip = matched->manifest.segments.back();
                const auto inspected = muzaiten::domain::inspectCheckpoint(
                    sourceFs, matched->manifest.lineage, tip);
                if (!inspected) {
                    out = makeError(QString::fromStdString(inspected.error().detail), QStringLiteral("corrupt"));
                } else if (!destination.isEmpty()) {
                    muzaiten::domain::RestoreCheckpoint cmd;
                    cmd.source = sourceFs;
                    cmd.destination = toFsPath(destination);
                    cmd.lineage = inspected->manifest.lineage;
                    cmd.point = tip;
                    cmd.operation = muzaiten::musicdata::TypeId::mint("op").format();
                    cmd.listener = !inspected->manifest.localListener.empty()
                        ? inspected->manifest.localListener
                        : muzaiten::musicdata::TypeId::mint("lis").format();
                    cmd.acceptPrefix = acceptPrefix;
                    const auto restored = muzaiten::domain::restoreCheckpoint(cmd);
                    if (!restored) {
                        out = makeError(QString::fromStdString(restored.error().detail));
                    } else {
                        out = Json{
                            {"restored", true},
                            {"verified", true},
                            {"id", jsonqt::jstr(id)},
                            {"destination", jsonqt::jstr(destination)},
                            {"operation", restored->operation},
                            {"message", "Checkpoint restored to destination directory."},
                        };
                    }
                } else {
                    out = Json{
                        {"restored", false},
                        {"verified", true},
                        {"requires_offline_restore", true},
                        {"id", jsonqt::jstr(id)},
                        {"path", jsonqt::jstr(folder)},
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
    const QString path = jsonqt::qstr(args, "path").trimmed();
    const bool decline = jsonqt::boolField(args, "decline", false);

    if (m_core.m_recoveryFolder != nullptr) {
        const QString err = (decline || path.isEmpty())
            ? m_core.m_recoveryFolder->decline()
            : m_core.m_recoveryFolder->choose(path);
        if (!err.isEmpty()) {
            return makeError(err, QStringLiteral("invalid-request"));
        }
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return Json{
                {"recovery_folder", jsonqt::jstr(jsonqt::qstr(m_core.m_recoveryFolder->status(), "folder"))},
                {"checkpoints", Json::array()},
            };
        }
        replyWithCheckpointsList({}, std::move(reply));
        return Json::object();
    }

    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"));
    }
    if (decline || path.isEmpty()) {
        m_core.m_database->removeSetting("recovery.folder");
    } else {
        const QString cleaned = cleanDirPath(path);
        if (!pathIsDirQ(cleaned)) {
            return makeError(QStringLiteral("Recovery folder does not exist or is not a directory"),
                             QStringLiteral("invalid-request"));
        }
        const std::filesystem::path fsPath = toFsPath(cleaned);
        if (pathOverlapsProfile(fromFsPath(fsPath), m_core.m_stores.profile())) {
            return makeError(QStringLiteral("Choose a recovery folder outside application data, cache, state, and configuration."),
                             QStringLiteral("invalid-request"));
        }
        if (!m_core.m_database->setSetting("recovery.folder", cleaned.toStdString())) {
            return makeError(QString::fromStdString(m_core.m_database->lastError()));
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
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
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const AppPaths::Profile profile = m_core.m_stores.profile();
    const QString legacyLibPath = joinPathQ(QString::fromStdString(profile.data), QStringLiteral("library.sqlite"));
    const bool legacyDetected = pathExistsQ(legacyLibPath);
    const bool adopted = bool(m_core.m_selectedHistory);
    const bool legacyBridge = m_core.m_stores.legacyBridge();
    const bool interrupted = StoreGeneration::interruptedLegacyAdoption(profile);
    const bool reconcileIdle = m_core.legacyIdentityReconciliationIdle();

    struct AdoptionCounts {
        int trackCount = 0;
        int playlistCount = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> AdoptionCounts {
            AdoptionCounts c;
            c.trackCount = static_cast<int>(stores.library.allTracks().size());
            c.playlistCount = static_cast<int>(stores.playlists.playlists().size());
            return c;
        },
        [ctx, legacyDetected, legacyLibPath, adopted, legacyBridge, interrupted, reconcileIdle, sharedReply](
            Async::Result<AdoptionCounts> res) mutable {
            if (!*sharedReply) return;
            const int tracks = (res.ok() && res.value) ? res.value->trackCount : 0;
            const int playlists = (res.ok() && res.value) ? res.value->playlistCount : 0;

            QString message;
            if (interrupted) {
                message = QStringLiteral("An earlier legacy adoption was interrupted and needs offline recovery.");
            } else if (adopted && legacyBridge) {
                message = reconcileIdle
                    ? QStringLiteral("Legacy library is adopted into the active Core store.")
                    : QStringLiteral("Legacy library is adopted; background identity reconciliation is running.");
            } else if (adopted) {
                message = QStringLiteral("Core store is active.");
            } else if (legacyDetected) {
                message = QStringLiteral("Legacy SQLite library detected (%1 tracks, %2 playlists).")
                    .arg(tracks).arg(playlists);
            } else {
                message = QStringLiteral("No legacy SQLite library detected.");
            }

            (*sharedReply)(Json{
                {"legacy_detected", legacyDetected},
                {"legacy_path", jsonqt::jstr(legacyDetected ? legacyLibPath : QString{})},
                {"adopted", adopted},
                {"legacy_bridge", legacyBridge},
                {"interrupted", interrupted},
                {"reconciliation_idle", reconcileIdle},
                {"track_count", tracks},
                {"playlist_count", playlists},
                {"message", jsonqt::jstr(message)},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleLegacyAdoptionRun(const Json &args)
{
    const QString requestedPath = jsonqt::qstr(args, "path").trimmed();
    const bool adoptRatings = jsonqt::boolField(args, "adopt_ratings", true);
    const bool adoptPlaylists = jsonqt::boolField(args, "adopt_playlists", true);

    if (!requestedPath.isEmpty() && !pathExistsQ(requestedPath)) {
        return makeError(QStringLiteral("Requested legacy library path does not exist"), QStringLiteral("not-found"));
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

    const QString legacyLibPath = !requestedPath.isEmpty()
        ? requestedPath
        : joinPathQ(QString::fromStdString(m_core.m_stores.profile().data), QStringLiteral("library.sqlite"));
    return Json{
        {"adopted", false},
        {"requires_offline_adoption", true},
        {"legacy_path", jsonqt::jstr(pathExistsQ(legacyLibPath) ? legacyLibPath : QString{})},
        {"adopt_ratings", adoptRatings},
        {"adopt_playlists", adoptPlaylists},
        {"message",
         "Close the player and runtime. Inspect the same profile offline with muzaiten legacy-bridge inspect."},
    };
}

Json RuntimeIpcV2::handleUiLegacySettingsExport()
{
    static const QStringList kExportKeys{
        // Keybindings & focus order
        QStringLiteral("fileExplorer.keyBindingProfile"),
        QStringLiteral("fileExplorer.keyBindingOverrides"),
        QStringLiteral("fileExplorer.showKeyHints"),
        QStringLiteral("mainPanel.keyBindingProfile"),
        QStringLiteral("mainPanel.keyBindingOverrides"),
        QStringLiteral("mainPanel.focusOrder"),
        QStringLiteral("mainPanel.activePanel"),
        QStringLiteral("mainPanel.scrollPadding"),
        QStringLiteral("queueScreen.keyBindingProfile"),
        QStringLiteral("queueScreen.keyBindingOverrides"),
        QStringLiteral("navigation.keyBindingOverrides"),
        // View & explorer preferences
        QStringLiteral("artistSidebar.view"),
        QStringLiteral("albumGrid.view"),
        QStringLiteral("trackTable.view"),
        QStringLiteral("rightSidebar.view"),
        QStringLiteral("queueScreen.view"),
        QStringLiteral("playlistView.view"),
        QStringLiteral("playerBar.view"),
        QStringLiteral("mainWindow.view"),
        QStringLiteral("fileExplorer.startDirectory"),
        QStringLiteral("fileExplorer.sortField"),
        QStringLiteral("fileExplorer.sortDescending"),
        QStringLiteral("fileExplorer.sortReverseGroups"),
        QStringLiteral("fileExplorer.rowHeight"),
        QStringLiteral("fileExplorer.showUnsupported"),
        QStringLiteral("listeningHistory.rowHeight"),
        QStringLiteral("ui.showTabBar"),
        QStringLiteral("ui.tabBarConfig"),
        QStringLiteral("tray.alwaysVisible"),
        QStringLiteral("queue.autoplay"),
        QStringLiteral("queue.autoplay.source"),
        QStringLiteral("artwork.size"),
    };

    Json settings = Json::object();
    if (m_core.m_state != nullptr) {
        for (const QString &key : kExportKeys) {
            const std::string keyStd = key.toStdString();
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
