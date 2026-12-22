#include "runtime/RuntimeIpcV2Internal.h"

namespace muzaiten::runtime_ipc_detail {

QJsonObject makeError(const QString &message, const QString &code)
{
    QJsonObject out{{QStringLiteral("error"), message}};
    if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
    return out;
}

int parseClampedInt(const QJsonObject &args, const QString &key, int fallback, int minVal, int maxVal)
{
    if (!args.contains(key)) return fallback;
    const qint64 raw = args.value(key).toInteger(fallback);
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

QJsonObject trackSessionJson(const ExtensionCatalogue::Session &session)
{
    return {{QStringLiteral("extension_id"), session.extension},
            {QStringLiteral("connection_id"), session.connection.id},
            {QStringLiteral("connection_generation"), session.connection.generation},
            {QStringLiteral("process_generation"), static_cast<qint64>(session.processGeneration)}};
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

double cosineSimilarity(const QVector<float> &left, const QVector<float> &right)
{
    if (left.isEmpty() || left.size() != right.size()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    double dot = 0.0;
    double leftNorm = 0.0;
    double rightNorm = 0.0;
    for (qsizetype i = 0; i < left.size(); ++i) {
        const double a = left.at(i);
        const double b = right.at(i);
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

QJsonArray utf8HighlightSpans(const QString &text, const QVector<int> &utf16Positions)
{
    QJsonArray out;
    if (text.isEmpty() || utf16Positions.isEmpty()) return out;

    const qsizetype len = text.size();
    QVector<int> byteStart(len);
    QVector<int> byteEnd(len);
    int byteOff = 0;
    for (qsizetype i = 0; i < len; ++i) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < len && text.at(i + 1).isLowSurrogate()) {
            byteStart[i] = byteOff;
            byteEnd[i] = byteOff + 4;
            byteStart[i + 1] = byteOff;
            byteEnd[i + 1] = byteOff + 4;
            byteOff += 4;
            ++i;
            continue;
        }
        const ushort u = ch.unicode();
        const int width = u < 0x80 ? 1 : (u < 0x800 ? 2 : 3);
        byteStart[i] = byteOff;
        byteEnd[i] = byteOff + width;
        byteOff += width;
    }

    int curStart = -1;
    int curEnd = -1;
    for (const int pos : utf16Positions) {
        if (pos < 0 || pos >= static_cast<int>(len)) continue;
        const int s = byteStart.at(pos);
        const int e = byteEnd.at(pos);
        if (curStart < 0) {
            curStart = s;
            curEnd = e;
        } else if (s <= curEnd) {
            curEnd = std::max(curEnd, e);
        } else {
            out.append(QJsonArray{curStart, curEnd});
            curStart = s;
            curEnd = e;
        }
    }
    if (curStart >= 0) {
        out.append(QJsonArray{curStart, curEnd});
    }
    return out;
}

QJsonObject computeResultSpans(const Track &track, const Search::SearchQuery &query, bool fuzzy)
{
    const QString title = track.title.isEmpty() && !track.path.isEmpty() ? track.filename : track.title;
    const QString path = TrackJson::publicPath(track.path);
    return {
        {QStringLiteral("title"),
         utf8HighlightSpans(title, Search::highlightPositions(title, query, Search::HighlightField::Title, fuzzy))},
        {QStringLiteral("artist"),
         utf8HighlightSpans(track.artistName,
                            Search::highlightPositions(track.artistName, query, Search::HighlightField::Artist, fuzzy))},
        {QStringLiteral("album"),
         utf8HighlightSpans(track.albumTitle,
                            Search::highlightPositions(track.albumTitle, query, Search::HighlightField::Album, fuzzy))},
        {QStringLiteral("path"),
         utf8HighlightSpans(path, Search::highlightPositions(path, query, Search::HighlightField::Path, fuzzy))},
    };
}

QJsonObject albumToJson(const Album &album, const QString &representativePath)
{
    const QString selectionKey = album.selectionKey();
    QJsonObject obj{
        {QStringLiteral("id"), album.id},
        {QStringLiteral("selection_key"), selectionKey},
        {QStringLiteral("title"), album.title},
        {QStringLiteral("album_artist"), album.albumArtistName},
        {QStringLiteral("date"), album.date},
        {QStringLiteral("original_date"), album.originalDate},
        {QStringLiteral("track_count"), album.trackCount},
        {QStringLiteral("representative_dir"), album.representativeDir},
        {QStringLiteral("representative_path"), representativePath},
        {QStringLiteral("artwork_token"),
         RuntimeIpcV2::artworkTokenForAlbum(album.representativeDir, representativePath, selectionKey)},
        {QStringLiteral("effective_rating"), album.effectiveRating0To100},
        {QStringLiteral("has_user_rating"), album.hasUserRating},
        {QStringLiteral("average_rating"), album.averageRating0To100},
        {QStringLiteral("added_mtime"), album.addedMtime},
    };
    if (album.browseId.startsWith(QLatin1String("release_"))) {
        obj.insert(QStringLiteral("release_id"), album.browseId);
    }
    return obj;
}

bool parseSortDescending(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("sort_desc"))) {
        return args.value(QStringLiteral("sort_desc")).toBool(false);
    }
    return args.value(QStringLiteral("dir")).toString().trimmed().toLower() == QLatin1String("desc");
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
        const QString name = !t.artistName.trimmed().isEmpty()
            ? t.artistName.trimmed()
            : t.albumArtistName.trimmed();
        return {name.isEmpty() ? QStringLiteral("Unknown artist") : name};
    }
    if (mode == BrowseGroupMode::Year) {
        QString year = extractFourDigitYear(t.originalDate);
        if (year.isEmpty()) year = extractFourDigitYear(t.date);
        return {year.isEmpty() ? QStringLiteral("Unknown year") : year};
    }
    if (mode == BrowseGroupMode::Genre) {
        QStringList raw = stores.library.genresForTrack(t.path);
        if (raw.isEmpty()) {
            raw = stores.library.fullMetadata(t.path).tags.value(QStringLiteral("GENRE"));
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
        for (const QString &c : meta.tags.value(QStringLiteral("COMPOSER"))) {
            const QString trimmed = c.trimmed();
            const QString folded = trimmed.toLower();
            if (folded.isEmpty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown composer"));
        return out;
    }
    const QString aa = !t.albumArtistName.trimmed().isEmpty()
        ? t.albumArtistName.trimmed()
        : t.artistName.trimmed();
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
    m_telemetry.configureFromEnvironment(AppPaths::stateDir(m_core.m_stores.profile(), false));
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

QJsonArray RuntimeIpcV2::v2Capabilities()
{
    return {
        QStringLiteral("library"),
        QStringLiteral("search"),
        QStringLiteral("artwork"),
        QStringLiteral("artwork-sync"),
        QStringLiteral("playlists"),
        QStringLiteral("files"),
        QStringLiteral("history"),
        QStringLiteral("history-local-scrobbles"),
        QStringLiteral("scrobble"),
        QStringLiteral("scrobble-threshold"),
        QStringLiteral("ratings"),
        QStringLiteral("extensions-catalogue"),
        QStringLiteral("extensions-signin"),
        QStringLiteral("extensions-vault"),
        QStringLiteral("extensions-settings"),
        QStringLiteral("radio"),
        QStringLiteral("timebase"),
        QStringLiteral("playback-spectrum"),
        QStringLiteral("audio-profile"),
        QStringLiteral("curation"),
        QStringLiteral("analysis"),
        QStringLiteral("semantic-search"),
        QStringLiteral("recovery"),
        QStringLiteral("debug-telemetry"),
    };
}

QString RuntimeIpcV2::artworkKeyForTrack(const Track &track)
{
    if (track.hasServiceSource() || !track.extensionArtworkRef.isEmpty() || !track.extensionArtworkSha256.isEmpty()) {
        QString extId;
        if (const auto media = MediaRef::fromUri(track.path)) {
            extId = media->extensionId;
        } else if (track.extensionListing) {
            extId = track.extensionListing->ownerExtension;
        }
        if (!track.extensionArtworkSha256.isEmpty() || !track.extensionArtworkRef.isEmpty()) {
            return QStringLiteral("ext:") + hashHexShort(
                extId + QLatin1Char('|') + track.extensionConnectionId + QLatin1Char('|')
                + track.extensionArtworkRef + QLatin1Char('|') + track.extensionArtworkSha256);
        }
        return {};
    }
    const QString path = TrackJson::publicPath(track.path);
    if (path.isEmpty()) return {};
    const QString parentDir = TrackJson::publicPath(track.parentDir);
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

static void addLocalTrackSource(QJsonObject &json, const Track &track)
{
    if (!track.localFile || track.localFile->adHoc || track.localFile->id.isEmpty()
        || track.missing || track.hasServiceSource() || !track.extensionListingId.isEmpty()
        || isExtensionMedia(track.path)) return;
    json.insert(QStringLiteral("source_file"), track.localFile->id);
    json.insert(QStringLiteral("source_version"), QString::number(track.localFile->placementVersion));
    if (!track.localCatalogue || track.localCatalogue->albumKey.isEmpty()) return;
    const auto &catalogue = *track.localCatalogue;
    // A file-only queue identity uses the file ID as a grouping key. Its Library
    // release must be resolved by file and placement version before navigation.
    if (catalogue.albumKey == track.localFile->id) return;
    json.insert(QStringLiteral("source_album"), catalogue.albumKey);
    const QJsonArray identity{catalogue.albumKey, catalogue.slot, catalogue.recording, track.localFile->id};
    json.insert(QStringLiteral("source_track"), sha256HexQ(
        QJsonDocument(identity).toJson(QJsonDocument::Compact)));
}

QJsonObject RuntimeIpcV2::trackToJson(const Track &track, int index, const TrackJsonContext *ctx)
{
    const QString path = TrackJson::publicPath(track.path);
    const bool isService = track.hasServiceSource() || isExtensionMedia(path);
    QString extId;
    if (const auto media = MediaRef::fromUri(track.path)) {
        extId = media->extensionId;
    } else if (track.extensionListing && !track.extensionListing->ownerExtension.isEmpty()) {
        extId = track.extensionListing->ownerExtension;
    }

    QString parentDir;
    if (!path.isEmpty() && !isService) {
        parentDir = TrackJson::publicPath(track.parentDir);
        if (parentDir.isEmpty()) parentDir = absoluteParentDirQ(path);
    }

    QJsonValue preference = QJsonValue::Null;
    bool corePreferenceKnown = false;
    if (track.hasCorePreference) {
        corePreferenceKnown = true;
        if (track.corePreference == QLatin1String("like")
            || track.corePreference == QLatin1String("dislike")) {
            preference = track.corePreference;
        }
    } else if (ctx && ctx->preferences) {
        const auto it = ctx->preferences->constFind(track.path);
        if (it != ctx->preferences->cend()) {
            if (*it == QLatin1String("like") || *it == QLatin1String("dislike")) {
                preference = *it;
                corePreferenceKnown = true;
            } else if (*it == QLatin1String("clear")) {
                corePreferenceKnown = true;
            }
        }
    }
    if (!corePreferenceKnown
        && (track.extensionLikeStatus == QLatin1String("like")
            || track.extensionLikeStatus == QLatin1String("dislike"))) {
        preference = track.extensionLikeStatus;
    }

    const int userRating = (track.hasUserRating && track.effectiveRating0To100 >= 0)
        ? track.effectiveRating0To100
        : Rating::unset;

    QString effectiveArtworkRef = track.extensionArtworkRef;
    QString effectiveArtworkSha256 = track.extensionArtworkSha256;
    QString effectiveListingId = track.extensionListingId;
    if (isService && effectiveArtworkRef.isEmpty() && ctx && ctx->core) {
        if (const auto hint = ctx->core->lookupCachedExtensionArtwork(track.path, track.extensionConnectionId)) {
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
    if (effectiveArtworkRef != track.extensionArtworkRef
        || effectiveArtworkSha256 != track.extensionArtworkSha256) {
        Track effectiveTrack = track;
        effectiveTrack.extensionArtworkRef = effectiveArtworkRef;
        effectiveTrack.extensionArtworkSha256 = effectiveArtworkSha256;
        artworkKey = artworkKeyForTrack(effectiveTrack);
    } else {
        artworkKey = artworkKeyForTrack(track);
    }
    QJsonObject json{
        // Backwards-compatible v1 keys.
        {QStringLiteral("path"), path},
        {QStringLiteral("title"), track.title.isEmpty() && !path.isEmpty() ? track.filename : track.title},
        {QStringLiteral("artist"), track.artistName},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("duration"), std::round(static_cast<double>(track.durationMs) / 10.0) / 100.0},
        // Core v2 keys always present.
        {QStringLiteral("duration_ms"), track.durationMs},
    };
    addLocalTrackSource(json, track);
    if (!track.albumArtistName.isEmpty()) json.insert(QStringLiteral("album_artist"), track.albumArtistName);
    if (track.trackNumber > 0) json.insert(QStringLiteral("track_number"), track.trackNumber);
    if (track.discNumber > 0) json.insert(QStringLiteral("disc_number"), track.discNumber);
    if (!track.date.isEmpty()) json.insert(QStringLiteral("date"), track.date);
    if (!track.codec.isEmpty()) json.insert(QStringLiteral("codec"), track.codec);
    if (track.sampleRateHz > 0) json.insert(QStringLiteral("sample_rate_hz"), track.sampleRateHz);
    if (track.bitrateKbps > 0) json.insert(QStringLiteral("bitrate_kbps"), track.bitrateKbps);
    if (track.bitDepth > 0) json.insert(QStringLiteral("bit_depth"), track.bitDepth);
    if (track.hasUserRating) json.insert(QStringLiteral("has_user_rating"), true);
    if (userRating >= 0) json.insert(QStringLiteral("user_rating"), userRating);
    if (track.effectiveRating0To100 >= 0) json.insert(QStringLiteral("effective_rating"), track.effectiveRating0To100);
    if (!preference.isNull()) json.insert(QStringLiteral("preference"), preference);
    const bool isRadioPick = ctx && ctx->radioPickPaths && ctx->radioPickPaths->contains(track.path);
    if (isRadioPick) {
        json.insert(QStringLiteral("is_radio_pick"), true);
    }
    const bool isGenerated = isRadioPick
        || (ctx && ctx->generatedOccurrenceIds && !track.queueOccurrenceId.isEmpty()
            && ctx->generatedOccurrenceIds->contains(track.queueOccurrenceId));
    if (isGenerated) {
        json.insert(QStringLiteral("is_generated"), true);
    }
    if (ctx && ctx->neverRadioPaths && ctx->neverRadioPaths->contains(track.path)) {
        json.insert(QStringLiteral("never_radio"), true);
    }
    if (ctx && ctx->noLearnPaths && ctx->noLearnPaths->contains(track.path)) {
        json.insert(QStringLiteral("no_learn"), true);
    }
    if (!parentDir.isEmpty()) json.insert(QStringLiteral("parent_dir"), parentDir);
    if (!extId.isEmpty()) json.insert(QStringLiteral("extension_id"), extId);
    if (!track.extensionConnectionId.isEmpty()) {
        json.insert(QStringLiteral("extension_connection_id"), track.extensionConnectionId);
    }
    if (!effectiveArtworkRef.isEmpty()) {
        json.insert(QStringLiteral("extension_artwork_ref"), effectiveArtworkRef);
    }
    if (!effectiveArtworkSha256.isEmpty()) {
        json.insert(QStringLiteral("extension_artwork_sha256"), effectiveArtworkSha256);
    }
    if (!effectiveListingId.isEmpty()) {
        json.insert(QStringLiteral("listing_id"), effectiveListingId);
    }
    if (!track.extensionAlbumKey.isEmpty()) {
        json.insert(QStringLiteral("extension_album_key"), track.extensionAlbumKey);
    }
    if (!artworkKey.isEmpty()) json.insert(QStringLiteral("artwork_key"), artworkKey);
    if (track.localCatalogue) {
        const QString recId = !track.localCatalogue->canonicalRecording.isEmpty()
            ? track.localCatalogue->canonicalRecording
            : (!track.localCatalogue->recording.isEmpty()
                   ? track.localCatalogue->recording
                   : track.localCatalogue->observedRecording);
        if (!recId.isEmpty()) json.insert(QStringLiteral("recording_id"), recId);
        if (!track.localCatalogue->release.isEmpty()) {
            json.insert(QStringLiteral("release_id"), track.localCatalogue->release);
        }
    }
    const auto portable = TrackJson::portable(track);
    if (!portable.isEmpty()) json.insert(QStringLiteral("portable"), portable);
    if (!track.queueOccurrenceId.isEmpty()) {
        json.insert(QStringLiteral("occurrence_id"), track.queueOccurrenceId);
    }
    if (index >= 0) {
        json.insert(QStringLiteral("index"), index);
    }
    if (track.effectiveRating0To100 >= 0) {
        json.insert(QStringLiteral("rating"), track.effectiveRating0To100);
    }
    return json;
}


void RuntimeIpcV2::addTrackNavigation(QJsonObject &json, const Track &track) const
{
    const bool service = track.hasServiceSource() || !track.extensionListingId.isEmpty() || isExtensionMedia(track.path);
    if (!service) {
        if (!json.contains(QStringLiteral("source_file"))) addLocalTrackSource(json, track);
        if ((track.localFile && !track.localFile->adHoc && track.localCatalogue)
            || (!m_core.m_catalogueOwner && m_core.m_database && !track.path.isEmpty()
                && !m_core.m_database->trackForPath(track.path).path.isEmpty()))
            json.insert(QStringLiteral("local_library"), true);
        return;
    }
    if (!m_core.m_extensions || track.queueOccurrenceId.isEmpty()) return;

    if (track.extensionEntities) {
        const auto session = m_core.m_extensions->readyTrackSession(track, ExtensionCatalogue::capability);
        if (session && track.extensionEntities->extension == session->extension) {
            using enum ExtensionCatalogue::SubjectKind;
            const auto targetFor = [&](const EntityReference &ref, ExtensionCatalogue::SubjectKind kind) {
                const QString dest = m_core.m_extensions->declaredEntityDestination(*session, {ref, kind});
                if (dest.isEmpty()) return QJsonObject{};
                auto target = trackSessionJson(*session);
                target.insert(QStringLiteral("type"), QStringLiteral("catalogue-detail"));
                target.insert(QStringLiteral("destination"), dest);
                target.insert(QStringLiteral("service"), ref.service);
                target.insert(QStringLiteral("item"), ref.item);
                target.insert(QStringLiteral("key"), ref.key);
                target.insert(QStringLiteral("kind"), subjectKindName(kind));
                return target;
            };
            QJsonObject links;
            QJsonArray artistLinks;
            const qsizetype artistCount = track.extensionEntities->artists.size();
            QStringList fallbackNames;
            if (track.extensionEntities->artistNames.isEmpty() && artistCount > 1 && !track.artistName.isEmpty()) {
                static const QStringList kSeps = {
                    QStringLiteral(" & "),
                    QStringLiteral(", "),
                    QStringLiteral(" feat. "),
                    QStringLiteral(" ft. "),
                };
                for (const auto &sep : kSeps) {
                    const QStringList parts = track.artistName.split(sep, Qt::SkipEmptyParts);
                    if (parts.size() == artistCount) {
                        for (const auto &part : parts) fallbackNames.append(part.trimmed());
                        break;
                    }
                }
            }
            for (qsizetype i = 0; i < artistCount; ++i) {
                auto target = targetFor(track.extensionEntities->artists[i], Artist);
                if (target.isEmpty()) continue;
                if (!links.contains(QStringLiteral("artist")))
                    links.insert(QStringLiteral("artist"), target);
                QString name;
                if (i < track.extensionEntities->artistNames.size())
                    name = track.extensionEntities->artistNames[i].trimmed();
                else if (i < fallbackNames.size())
                    name = fallbackNames[i];
                else if (artistCount == 1)
                    name = track.artistName.trimmed();
                if (!name.isEmpty())
                    target.insert(QStringLiteral("name"), name);
                artistLinks.append(std::move(target));
            }
            if (!artistLinks.isEmpty()) links.insert(QStringLiteral("artists"), std::move(artistLinks));
            if (track.extensionEntities->release) {
                const auto target = targetFor(*track.extensionEntities->release, Release);
                if (!target.isEmpty()) links.insert(QStringLiteral("album"), target);
            }
            if (!links.isEmpty()) json.insert(QStringLiteral("entity_links"), links);
        }
    }
    if (const auto radio = m_core.m_extensions->readyTrackSession(track, QStringLiteral("radio")))
        json.insert(QStringLiteral("extension_radio"), trackSessionJson(*radio));
}

QJsonObject RuntimeIpcV2::serializeTrack(const Track &track, int index) const
{
    const QHash<QString, QString> prefs = m_core.corePreferencesForTracks({track});
    TrackJsonContext ctx;
    ctx.radioPickPaths = &m_core.m_radioPickPaths;
    ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;
    ctx.generatedOccurrenceIds = m_core.m_queueSession ? &m_core.m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = &m_core;
    return trackToJson(track, index, &ctx);
}

void RuntimeIpcV2::addQueueTrackIndicators(QJsonObject &json, const Track &track, int row,
                                             int current, int playNextEnd) const
{
    const bool service = track.hasServiceSource() || isExtensionMedia(track.path);
    json.insert(QStringLiteral("missing"), track.missing && !service);
    json.insert(QStringLiteral("play_next_ordinal"),
                current >= -1 && row > current && row < playNextEnd ? row - current : 0);

    QJsonValue issue(QJsonValue::Null);
    if (service) {
        const auto routing = m_core.serviceRouting();
        const auto route = routing->routeTrack(track);
        const QString wait = routing->playbackWaitReason(track, route);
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
                : !route.message.isEmpty() ? route.message : QStringLiteral("Playback route unavailable");
            issue = QJsonObject{{QStringLiteral("kind"), kind},
                               {QStringLiteral("message"), muzaiten::SecretRedactor::global().redactString(message)}};
        }
    }
    json.insert(QStringLiteral("route_issue"), issue);
}

bool RuntimeIpcV2::pathOverlapsProfile(const QString &candidatePath, const AppPaths::Profile &profile)
{
    try {
        const auto resolved = StorePaths::resolvedPath(candidatePath);
        for (const auto &path : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
            if (path.isEmpty()) continue;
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
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("running"), busy},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->fillStateChanged.connectScoped(alive, [this] {
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("running"), m_core.m_scanService->running()},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->progress.connectScoped(alive, [this](ScanProgress value) {
            m_lastScanProgress = value;
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_progress"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("scan_progress"), QJsonObject{
                    {QStringLiteral("enumerated"), value.enumerated},
                    {QStringLiteral("total"), value.total},
                    {QStringLiteral("processed"), value.processed},
                    {QStringLiteral("remaining"), value.remaining},
                    {QStringLiteral("phase"), value.phase},
                    {QStringLiteral("background"), value.background},
                }},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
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
            const QJsonObject jobs = m_core.ipcActiveJobsJson();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_finished"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("scan_outcome"), QJsonObject{
                    {QStringLiteral("enumerated"), value.enumerated},
                    {QStringLiteral("indexed"), value.indexed},
                    {QStringLiteral("skipped"), value.skipped},
                    {QStringLiteral("canceled"), value.canceled},
                    {QStringLiteral("background"), value.background},
                    {QStringLiteral("error"), value.error},
                }},
                {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
                {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
                {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
                {QStringLiteral("active_jobs"), jobs},
            });
        }));
        m_nativeConns.push_back(m_core.m_scanService->libraryChanged.connectScoped(alive, [this] { notifyLibraryChanged(); }));
        m_nativeConns.push_back(m_core.m_scanService->playlistsChanged.connectScoped(alive, [this] { notifyPlaylistsChanged(); }));
    }
    if (m_core.m_analysisService != nullptr) {
        m_nativeConns.push_back(m_core.m_analysisService->statusChanged.connectScoped(alive, [this](const AnalysisStatus &) {
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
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
                    {{QStringLiteral("message"), m_mpdNotice}, {QStringLiteral("imported"), imported}});
            }));
    }
    if (m_core.m_analysisService) {
        m_nativeConns.push_back(m_core.m_analysisService->semanticModelFinished.connectScoped(alive, [this](const QString &error) {
            m_semanticModelNotice = error.isEmpty() ? QStringLiteral("Semantic model download complete") : error;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("semantic_model")},
                {{QStringLiteral("message"), m_semanticModelNotice}});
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
                                   {{QStringLiteral("extension_id"), extensionId}});
            }));
        m_nativeConns.push_back(m_core.m_extensions->signInChanged.connectScoped(
            alive, [this](const QString &extensionId) {
                publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("signin")},
                                   {{QStringLiteral("extension_id"), extensionId}});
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
                               {{QStringLiteral("active"), active}});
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
            QString redacted = muzaiten::SecretRedactor::global().redactString(rawMessage).trimmed();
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
            QJsonObject payload{
                {QStringLiteral("event"), QStringLiteral("playback_error")},
                {QStringLiteral("notice_id"), static_cast<qint64>(noticeId)},
                {QStringLiteral("play_instance_id"), playInstanceId},
                {QStringLiteral("state"), stateName},
                {QStringLiteral("severity"), QStringLiteral("error")},
                {QStringLiteral("message"), redacted},
                {QStringLiteral("timeout_ms"), 7500},
            };
            if (!code.isEmpty()) payload.insert(QStringLiteral("code"), code);
            publishDomainEvent(QStringLiteral("playback"),
                               {QStringLiteral("play_instance"), QStringLiteral("playback_error")}, payload);
            publishDomainEvent(QStringLiteral("notices"),
                               {QStringLiteral("notice"), QStringLiteral("playback_error")}, payload);
        };

        m_nativeConns.push_back(m_core.m_player->playInstanceFailed.connectScoped(alive,
                [publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                       const QString &errorCode, const QString &errorMessage) {
                    publishPlaybackError(playInstanceId, QStringLiteral("refused"), errorCode, errorMessage);
                }));
        m_nativeConns.push_back(m_core.m_player->playInstanceChanged.connectScoped(alive,
                [this, publishPlaybackError](const muzaiten::PlayInstanceId &playInstanceId,
                                             muzaiten::PlayInstanceState state,
                                             const QString &occurrenceId) {
                    Q_UNUSED(occurrenceId);
                    if (state == muzaiten::PlayInstanceState::Pending
                        || state == muzaiten::PlayInstanceState::Audible) {
                        if (playInstanceId != m_lastPublishedFailedInstanceId) {
                            m_lastPublishedFailedInstanceId.clear();
                            m_lastPublishedFailedMessage.clear();
                        }
                        return;
                    }
                    if (state == muzaiten::PlayInstanceState::Refused && m_core.m_player != nullptr) {
                        const QString errMsg = m_core.m_player->playbackErrorMessage();
                        const QString errCode = m_core.m_player->playbackErrorCode();
                        if (!errMsg.isEmpty() || !errCode.isEmpty()) {
                            publishPlaybackError(playInstanceId, playInstanceStateName(state), errCode, errMsg);
                        }
                    }
                }));
        m_nativeConns.push_back(m_core.m_player->playbackStallChanged.connectScoped(alive,
                [this, publishPlaybackError] {
                    const QString reason = muzaiten::SecretRedactor::global().redactString(
                        m_core.m_player->playbackStallReason().trimmed());
                    const QString occurrence = reason.isEmpty() ? QString{} : m_core.m_player->currentOccurrenceId();
                    if (reason == m_lastPublishedStallReason && occurrence == m_lastPublishedStalledOccurrence) return;
                    m_lastPublishedStallReason = reason;
                    m_lastPublishedStalledOccurrence = occurrence;
                    publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("stall")}, {
                        {QStringLiteral("event"), QStringLiteral("playback_stall_changed")},
                        {QStringLiteral("stalled_occurrence_id"), occurrence},
                        {QStringLiteral("stall_message"), reason},
                    });
                    if (!reason.isEmpty()) {
                        publishPlaybackError(m_core.m_player->playInstanceId(), QStringLiteral("stalled"),
                                             QStringLiteral("playback_stalled"), reason);
                    }
                }));
        const auto publishSkippedTrack = [this](const Track &track, const QString &reason, const QString &code) {
            const QString redacted = muzaiten::SecretRedactor::global().redactString(reason).trimmed();
            publishDomainEvent(QStringLiteral("notices"), {QStringLiteral("notice")}, {
                {QStringLiteral("event"), QStringLiteral("track_skipped")},
                {QStringLiteral("notice_id"), static_cast<qint64>(++m_nextNoticeId)},
                {QStringLiteral("occurrence_id"), track.queueOccurrenceId},
                {QStringLiteral("severity"), QStringLiteral("warning")},
                {QStringLiteral("code"), code},
                {QStringLiteral("message"), redacted.isEmpty() ? QStringLiteral("Track skipped")
                    : QStringLiteral("Track skipped: %1").arg(redacted)},
                {QStringLiteral("timeout_ms"), 7500},
            });
        };
        m_nativeConns.push_back(m_core.m_player->trackStartSkipped.connectScoped(
            alive, [publishSkippedTrack](const Track &track, const QString &reason, QString code) {
                publishSkippedTrack(track, reason, code);
            }));
        m_nativeConns.push_back(m_core.m_player->trackUnresolvable.connectScoped(alive, [publishSkippedTrack](const Track &track) {
            publishSkippedTrack(track, QStringLiteral("Track path could not be resolved"), QStringLiteral("unresolvable"));
        }));
        m_nativeConns.push_back(m_core.m_player->queueTracksChanged.connectScoped(alive, [this](const QVector<int> &) {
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
        const QString redacted = muzaiten::SecretRedactor::global().redactString(std::move(message)).trimmed();
        if (redacted.isEmpty()) return;
        const QString severity = inferNoticeSeverity(redacted);
        const int effectiveTimeoutMs = timeoutMs > 0
            ? timeoutMs
            : (severity == QLatin1String("error") ? 7000 : 4000);
        const quint64 noticeId = ++m_nextNoticeId;
        const QJsonObject payload{
            {QStringLiteral("event"), QStringLiteral("notice")},
            {QStringLiteral("notice_id"), static_cast<qint64>(noticeId)},
            {QStringLiteral("message"), redacted},
            {QStringLiteral("timeout_ms"), effectiveTimeoutMs},
            {QStringLiteral("severity"), severity},
        };
        publishDomainEvent(QStringLiteral("notices"), {QStringLiteral("notice")}, payload);
        if (isPlaybackNoticeMessage(redacted)) {
            publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("notice")}, payload);
        }
    }));
    m_nativeConns.push_back(m_core.radioLoadingChanged.connectScoped(alive, [this](bool loading) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_loading")},
                           {{QStringLiteral("loading"), loading}});
    }));
    m_nativeConns.push_back(m_core.dynamicQueueStateChanged.connectScoped(alive, [this]() {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("dynamic_queue")}, {
            {QStringLiteral("dynamic_queue_has_more"), m_core.dynamicQueueHasMore()},
            {QStringLiteral("dynamic_queue_loading"), m_core.dynamicQueueLoading()},
            {QStringLiteral("dynamic_queue_generated"), m_core.dynamicQueueIsGenerated()},
            {QStringLiteral("queue_continuation_kind"), m_core.queueContinuationKind()},
            {QStringLiteral("queue_can_generate"), m_core.queueCanGenerate()},
            {QStringLiteral("queue_autoplay_source"), m_core.queueAutoplaySource()},
            {QStringLiteral("queue_autoplay_source_id"), m_core.queueAutoplaySourceId()},
            {QStringLiteral("queue_autoplay_preference"), m_core.queueAutoplayPreference()},
            {QStringLiteral("queue_autoplay_label"), m_core.queueAutoplayLabel()},
            {QStringLiteral("queue_autoplay_reason"), m_core.queueAutoplayReason()},
            {QStringLiteral("queue_autoplay_sources"), m_core.queueAutoplaySourcesJson()},
            {QStringLiteral("queue_autoplay_run"), m_core.queueAutoplayRun()},
            {QStringLiteral("queue_generated_start_index"), m_core.queueGeneratedStartIndex()},
            {QStringLiteral("status"), m_core.ipcStatus()},
        });
    }));
    m_nativeConns.push_back(m_core.featureIndexMaintenanceStarted.connectScoped(alive, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.featureIndexMaintenanceFinished.connectScoped(alive, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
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
                           {QStringLiteral("backfill"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    }));
    m_nativeConns.push_back(m_core.scrobbleCredentialsChanged.connectScoped(alive, [this](const QString &id) {
        if (!id.isEmpty()) {
            m_scrobbleLastErrors.remove(id);
            m_scrobbleLastTestStatus.remove(id);
            m_scrobbleHealth.remove(id);
        }
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")},
                           {{QStringLiteral("destination_id"), id}});
    }));
    m_nativeConns.push_back(m_core.scrobbleDestinationDisabled.connectScoped(alive, [this](const QString &id, const QString &message) {
        if (!id.isEmpty() && !message.isEmpty()) {
            m_scrobbleLastErrors.insert(id, message);
        }
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_disabled")},
                           {{QStringLiteral("destination_id"), id}});
    }));
    if (m_core.m_listenBrainzHub != nullptr) {
        m_nativeConns.push_back(m_core.m_listenBrainzHub->backlogProcessed.connectScoped(
            alive, [this](const QString &id, int, int, int) {
                publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")},
                                   {{QStringLiteral("destination_id"), id}});
            }));
        m_nativeConns.push_back(m_core.m_listenBrainzHub->submissionFailed.connectScoped(
            alive, [this](const QString &id, const QString &message) {
                if (!id.isEmpty()) m_scrobbleLastErrors.insert(id, message);
            }));
        m_nativeConns.push_back(m_core.m_listenBrainzHub->disabledAfterFailures.connectScoped(
            alive, [this](const QString &id, const QString &message) {
                if (!id.isEmpty()) m_scrobbleLastErrors.insert(id, message);
            }));
    }
    if (m_core.m_lastFmScrobbler != nullptr) {
        auto *mainLoop = &muzaiten::native::EventLoop::requireCurrent();
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->backlogProcessed.connectScoped(
            [this, mainLoop, alive](int, int, int) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this] {
                    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")},
                                       {{QStringLiteral("destination_id"), ScrobbleDestinationConfig::lastFmId()}});
                });
            }));
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->submissionFailed.connectScoped(
            [this, mainLoop, alive](const QString &message) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, message] {
                    m_scrobbleLastErrors.insert(ScrobbleDestinationConfig::lastFmId(), message);
                });
            }));
        m_nativeConns.push_back(m_core.m_lastFmScrobbler->disabledAfterFailures.connectScoped(
            [this, mainLoop, alive](const QString &message) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, message] {
                    m_scrobbleLastErrors.insert(ScrobbleDestinationConfig::lastFmId(), message);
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
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_loaded")}, {
                {QStringLiteral("index_state"), searchIndexStateName()},
                {QStringLiteral("indexed_tracks"), m_indexedTracks},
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
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_refreshed")}, {
                {QStringLiteral("index_state"), searchIndexStateName()},
                {QStringLiteral("indexed_tracks"), m_indexedTracks},
            });
        });
    });
    m_searchWorker->indexError.connect(alive, [this, ownerLoop, alive](const QString &err) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, err]() {
            m_searchLastError = err;
            m_searchState = SearchIndexState::Error;
            flushPendingSearchRequests();
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_error")}, {
                {QStringLiteral("index_state"), searchIndexStateName()},
                {QStringLiteral("last_error"), err},
                {QStringLiteral("indexed_tracks"), m_indexedTracks},
            });
        });
    });
    m_searchWorker->ratingsUpdated.connect(alive, [this, ownerLoop, alive]() {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this]() {
            publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ratings_updated")}, {
                {QStringLiteral("indexed_tracks"), m_indexedTracks},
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
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting(QStringLiteral("search.ranking")))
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
    const QString cacheDir = AppPaths::cacheDir(m_core.m_stores.profile(), true);
    muzaiten::artwork::StoreConfig cfg;
    cfg.cacheDir = cacheDir.toUtf8().toStdString();
    if (m_core.m_state != nullptr) {
        cfg.fixedBudgetBytes = std::max<qint64>(
            0, m_core.m_state->setting(QStringLiteral("artwork.cacheBudgetBytes")).toLongLong());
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
        QJsonArray keys;
        const auto &dirs = client->localDirectories;
        for (auto it = dirs.cbegin(); it != dirs.cend(); ++it)
            if (changed.contains(it.value().toStdString())) keys.append(it.key());
        if (!keys.isEmpty()) m_core.m_ipc->sendEventToClient(id, {
            {QStringLiteral("type"), QStringLiteral("artwork-sources-changed")},
            {QStringLiteral("keys"), keys},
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
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("library")}, {
        {QStringLiteral("library_revision"), static_cast<qint64>(m_libraryRevision)},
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
    publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("playlists")}, {
        {QStringLiteral("playlists_revision"), static_cast<qint64>(m_playlistsRevision)},
    });
}

void RuntimeIpcV2::notifyRatingChanged(const QString &path, int effectiveRating, const QString &recordingSubject,
                                       const QString &extensionConnectionId)
{
    ++m_libraryRevision;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        m_searchWorker->post([w = m_searchWorker, path, effectiveRating, recordingSubject]() {
            w->updateTrackRating(path, effectiveRating, recordingSubject, /*persistCache=*/true);
        });
    }
    QJsonObject payload{
        {QStringLiteral("path"), TrackJson::publicPath(path)},
        {QStringLiteral("effective_rating"),
         effectiveRating < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(effectiveRating)},
    };
    if (!extensionConnectionId.isEmpty()) {
        payload.insert(QStringLiteral("extension_connection_id"), extensionConnectionId);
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

void RuntimeIpcV2::publishDomainEvent(const QString &domain, const QStringList &changedKeys, const QJsonObject &extra)
{
    if (m_shuttingDown || m_core.m_ipc == nullptr) return;
    ++m_core.m_ipcEffectWatermark;
    QJsonObject payload = extra;
    payload.insert(QStringLiteral("type"), QStringLiteral("delta"));
    payload.insert(QStringLiteral("domain"), domain);
    payload.insert(QStringLiteral("revision"), static_cast<qint64>(m_core.m_ipcEffectWatermark));
    payload.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_core.m_ipcEffectWatermark));
    payload.insert(QStringLiteral("changed_keys"), QJsonArray::fromStringList(changedKeys));
    m_core.m_ipc->publishEvent(domain, m_core.m_ipcEffectWatermark, payload);
}

std::optional<QJsonObject> RuntimeIpcV2::dispatch(const QString &command, const QJsonObject &args,
                                                  const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);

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
        const QString key = args.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) return makeError(QStringLiteral("Choose a saved queue"), QStringLiteral("invalid-request"));
        if (!m_core.m_queueSession) return makeError(QStringLiteral("Queue session is unavailable"));
        const auto snapshot = m_core.m_queueSession->queueSnapshotByKey(key);
        if (snapshot.isEmpty()) return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
        const int added = m_core.m_queueSession->mergeSnapshot(snapshot, effectiveActor);
        if (added <= 0) return makeError(QStringLiteral("Saved queue has no tracks to add"), QStringLiteral("empty-queue"));
        return QJsonObject{{QStringLiteral("added"), added}, {QStringLiteral("status"), m_core.ipcStatus()}};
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

    return std::nullopt;
}

// ============================================================================
// 1. Library
// ============================================================================

QJsonObject RuntimeIpcV2::handleLibraryArtists(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, sortKey, descending, offset, limit](QVector<Artist> artists) mutable {
        if (!filter.isEmpty()) {
            QVector<Artist> matched;
            matched.reserve(artists.size());
            for (const Artist &a : artists) {
                if (a.name.contains(filter, Qt::CaseInsensitive)
                    || a.sortName.contains(filter, Qt::CaseInsensitive)) {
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
            const QString &ka = a.sortName.isEmpty() ? a.name : a.sortName;
            const QString &kb = b.sortName.isEmpty() ? b.name : b.sortName;
            const int cmp = QString::localeAwareCompare(ka, kb);
            if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
            return a.selectionKey() < b.selectionKey();
        });

        const int total = static_cast<int>(artists.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            const Artist &a = artists.at(i);
            arr.append(QJsonObject{
                {QStringLiteral("id"), a.id},
                {QStringLiteral("selection_key"), a.selectionKey()},
                {QStringLiteral("name"), a.name},
                {QStringLiteral("sort_name"), a.sortName},
                {QStringLiteral("album_count"), a.albumCount},
            });
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("artists"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto [ctx, readRevision] = acquireLibraryReadSlot(LibraryReadKind::Artists);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Artists;
        query.groupMode = mode;
        query.showPlaceholders = args.value(QStringLiteral("show_placeholders")).toBool(
            m_core.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1"));
        reader->localCatalogue(ctx, readRevision, std::move(query),
            [finish = std::move(finish), sharedReply](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                if (res.status == Async::Status::Superseded) {
                    if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                    return;
                }
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                finish(std::move(res.value->artists));
            });
        return {};
    }

    reader->read(ctx, readRevision,
        [mode](LibraryReader::Stores &stores) -> QVector<Artist> {
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                return stores.library.albumArtists();
            }
            // Group legacy library tracks by track_artist, genre, year, or composer.
            QHash<QString, QString> displayByFolded;
            QHash<QString, QSet<QString>> albumsByFolded;
            for (const Track &t : stores.library.allTracks()) {
                const QString albumKey = t.albumArtistName + QLatin1Char('\x1f') + t.albumTitle;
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
                a.name = displayByFolded.value(it.key());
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
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryAlbums(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString artist = args.value(QStringLiteral("artist")).toString();
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const bool reverseGroups = args.value(QStringLiteral("reverse_groups")).toBool(false);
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
                if (row.album.title.contains(filter, Qt::CaseInsensitive)
                    || row.album.albumArtistName.contains(filter, Qt::CaseInsensitive)
                    || row.album.date.contains(filter, Qt::CaseInsensitive)) {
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
        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            arr.append(albumToJson(rows.at(i).album, rows.at(i).representativePath));
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(revision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("playlist_editions"), true},
                {QStringLiteral("albums"), arr},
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
        query.showPlaceholders = args.value(QStringLiteral("show_placeholders")).toBool(
            m_core.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1"));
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
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const auto &albums = res.value->albums;
                    const auto &repPaths = res.value->albumRepresentativePaths;
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(albums.size());
                    QJsonArray arr;
                    for (qsizetype i = 0; i < albums.size(); ++i) {
                        const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                        arr.append(albumToJson(albums.at(i), rep));
                    }
                    if (*sharedReply) {
                        (*sharedReply)({
                            {QStringLiteral("revision"), static_cast<qint64>(revision)},
                            {QStringLiteral("total_count"), total},
                            {QStringLiteral("offset"), start},
                            {QStringLiteral("limit"), limit},
                            {QStringLiteral("has_more"), end < total},
                            {QStringLiteral("playlist_editions"), true},
                            {QStringLiteral("albums"), arr},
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
        return {};
    }

    reader->read(ctx, readRevision,
        [artist, mode](LibraryReader::Stores &stores) -> QVector<AlbumRow> {
            QVector<AlbumRow> rows;
            if (artist.isEmpty()) {
                const QVector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
                rows.reserve(all.size());
                for (const Database::AlbumWithPath &entry : all) {
                    rows.push_back({entry.album, entry.representativePath});
                }
                return rows;
            }
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const QVector<Album> albums = stores.library.albumsForArtist(artist);
                QHash<QString, QString> firstPathByAlbum;
                for (const Track &t : stores.library.tracksForArtist(artist)) {
                    if (!firstPathByAlbum.contains(t.albumTitle)) {
                        firstPathByAlbum.insert(t.albumTitle, t.path);
                    }
                }
                rows.reserve(albums.size());
                for (const Album &a : albums) {
                    rows.push_back({a, firstPathByAlbum.value(a.title)});
                }
                return rows;
            }
            const QVector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
            QHash<QString, Database::AlbumWithPath> albumByKey;
            albumByKey.reserve(all.size());
            for (const Database::AlbumWithPath &entry : all) {
                albumByKey.insert(entry.album.albumArtistName + QLatin1Char('\x1f') + entry.album.title, entry);
            }
            struct MatchedAlbum {
                int trackCount = 0;
                QString firstTrackPath;
            };
            QHash<QString, MatchedAlbum> matchedByKey;
            QStringList orderKeys;
            for (const Track &t : stores.library.allTracks()) {
                if (!legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                    continue;
                }
                const QString albumKey = t.albumArtistName + QLatin1Char('\x1f') + t.albumTitle;
                auto it = matchedByKey.find(albumKey);
                if (it == matchedByKey.end()) {
                    orderKeys.push_back(albumKey);
                    matchedByKey.insert(albumKey, {1, t.path});
                } else {
                    ++it->trackCount;
                }
            }
            rows.reserve(orderKeys.size());
            for (const QString &albumKey : orderKeys) {
                const MatchedAlbum m = matchedByKey.value(albumKey);
                const auto albIt = albumByKey.constFind(albumKey);
                if (albIt != albumByKey.cend()) {
                    Album alb = albIt->album;
                    alb.trackCount = m.trackCount;
                    const QString rep = !albIt->representativePath.isEmpty() ? albIt->representativePath : m.firstTrackPath;
                    rows.push_back({std::move(alb), rep});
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
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryTracks(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString artist = args.value(QStringLiteral("artist")).toString();
    QStringList albums;
    if (args.contains(QStringLiteral("albums")) && args.value(QStringLiteral("albums")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("albums")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) albums.append(v.toString());
        }
    }
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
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
                if (t.title.contains(filter, Qt::CaseInsensitive)
                    || t.artistName.contains(filter, Qt::CaseInsensitive)
                    || t.albumTitle.contains(filter, Qt::CaseInsensitive)
                    || t.albumArtistName.contains(filter, Qt::CaseInsensitive)
                    || t.filename.contains(filter, Qt::CaseInsensitive)) {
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

        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            arr.append(trackToJson(tracks.at(i), -1, &ctx));
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("tracks"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    const QByteArray sourceFile = args.value(QStringLiteral("source_file")).toString().toUtf8();
    auto [reqCtx, readRevision] = acquireLibraryReadSlot(
        sourceFile.isEmpty() ? LibraryReadKind::Tracks : LibraryReadKind::TrackSource);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Tracks;
        query.sourceFile = sourceFile;
        query.artist = artist;
        query.albums = albums;
        query.groupMode = mode;
        query.showPlaceholders = args.value(QStringLiteral("show_placeholders")).toBool(
            m_core.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1"));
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
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(res.value->tracks.size());
                    TrackJsonContext jsonCtx;
                    jsonCtx.radioPickPaths = &m_core.m_radioPickPaths;
                    QJsonArray arr;
                    for (const Track &t : res.value->tracks) {
                        arr.append(trackToJson(t, -1, &jsonCtx));
                    }
                    if (*sharedReply) {
                        (*sharedReply)({
                            {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                            {QStringLiteral("total_count"), total},
                            {QStringLiteral("offset"), start},
                            {QStringLiteral("limit"), limit},
                            {QStringLiteral("has_more"), end < total},
                            {QStringLiteral("tracks"), arr},
                        });
                    }
                    return;
                }
                TrackPage page;
                page.tracks = std::move(res.value->tracks);
                finish(std::move(page));
            });
        return {};
    }

    reader->read(reqCtx, readRevision,
        [artist, albums, mode](LibraryReader::Stores &stores) -> TrackPage {
            TrackPage page;
            if (artist.isEmpty()) {
                page.tracks = stores.library.allTracks(albums);
            } else if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                page.tracks = stores.library.tracksForArtist(artist, albums);
            } else {
                const QVector<Track> all = stores.library.allTracks(albums);
                page.tracks.reserve(all.size());
                for (const Track &t : all) {
                    if (legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                        page.tracks.push_back(t);
                    }
                }
            }
            page.neverRadio = stores.library.flaggedPaths(Database::TrackFlag::NeverRadio);
            page.noLearn = stores.library.flaggedPaths(Database::TrackFlag::NoLearn);
            return page;
        },
        [finish = std::move(finish), sharedReply](Async::Result<TrackPage> res) mutable {
            if (res.status == Async::Status::Superseded) {
                if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("Request superseded by a newer library query"), QStringLiteral("superseded")));
                return;
            }
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryTrackDetails(const QJsonObject &args)
{
    const QString pathArg = args.value(QStringLiteral("path")).toString();
    const QString connArg = args.value(QStringLiteral("extension_connection_id")).toString().trimmed();
    const QString recordingArg = args.value(QStringLiteral("recording")).toString();
    const QString fileArg = args.value(QStringLiteral("file")).toString();
    if (pathArg.isEmpty() && recordingArg.isEmpty() && fileArg.isEmpty()) {
        return makeError(QStringLiteral("library-track-details requires \"path\", \"recording\", or \"file\""),
                         QStringLiteral("invalid-request"));
    }

    struct DetailBundle {
        Track track;
        MetadataBlob::FullMetadata fullMeta;
        QStringList genres;
        QString origin = QStringLiteral("library");
        QJsonObject extensionInfo;
        bool neverRadio = false;
        bool noLearn = false;
        int listenCount = 0;
        qint64 lastPlayedSecs = 0;
    };

    const auto buildBundleJson = [this](const DetailBundle &bundle) -> QJsonObject {
        QSet<QString> neverSet;
        QSet<QString> noLearnSet;
        if (bundle.neverRadio) neverSet.insert(bundle.track.path);
        if (bundle.noLearn) noLearnSet.insert(bundle.track.path);
        const QHash<QString, QString> prefs = m_core.corePreferencesForTracks({bundle.track});
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &neverSet;
        ctx.noLearnPaths = &noLearnSet;
        ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;

        QJsonObject tagsObj;
        for (auto it = bundle.fullMeta.tags.cbegin(); it != bundle.fullMeta.tags.cend(); ++it) {
            tagsObj.insert(it.key(), QJsonArray::fromStringList(it.value()));
        }
        const QString codec = !bundle.track.codec.isEmpty() ? bundle.track.codec : bundle.fullMeta.codec;
        const int sampleRate = bundle.track.sampleRateHz > 0 ? bundle.track.sampleRateHz : bundle.fullMeta.sampleRateHz;
        const int bitrate = bundle.track.bitrateKbps > 0 ? bundle.track.bitrateKbps : bundle.fullMeta.bitrateKbps;
        const int bitDepth = bundle.track.bitDepth > 0 ? bundle.track.bitDepth : bundle.fullMeta.bitDepth;
        const int channels = bundle.track.channels > 0 ? bundle.track.channels : bundle.fullMeta.channels;
        const QString composer = bundle.fullMeta.tags.value(QStringLiteral("COMPOSER")).join(QStringLiteral("; "));
        const QString comment = bundle.fullMeta.tags.value(QStringLiteral("COMMENT")).join(QStringLiteral("\n"));
        const QString genreJoined = bundle.genres.join(QStringLiteral(", "));
        const QString yearStr = !extractFourDigitYear(bundle.track.date).isEmpty()
            ? extractFourDigitYear(bundle.track.date)
            : extractFourDigitYear(bundle.track.originalDate);
        const int yearVal = yearStr.toInt();
        const int playCount = std::max(bundle.track.playCount, bundle.listenCount);
        const double durationSec = static_cast<double>(bundle.track.durationMs) / 1000.0;
        const QString publicPath = TrackJson::publicPath(bundle.track.path);
        const QString titleDisplay = bundle.track.title.isEmpty() && !publicPath.isEmpty()
            ? (!bundle.track.filename.isEmpty() ? bundle.track.filename : completeBaseNameQ(publicPath))
            : bundle.track.title;

        QJsonObject trackObj = trackToJson(bundle.track, -1, &ctx);
        addTrackNavigation(trackObj, bundle.track);
        if (bundle.origin == QLatin1String("library") && !bundle.track.hasServiceSource())
            trackObj.insert(QStringLiteral("local_library"), true);
        if (!composer.isEmpty()) trackObj.insert(QStringLiteral("composer"), composer);
        if (!genreJoined.isEmpty()) trackObj.insert(QStringLiteral("genre"), genreJoined);
        if (!comment.isEmpty()) trackObj.insert(QStringLiteral("comment"), comment);
        if (yearVal > 0) trackObj.insert(QStringLiteral("year"), yearVal);
        if (channels > 0) trackObj.insert(QStringLiteral("channels"), channels);
        if (bundle.track.fileSize > 0) trackObj.insert(QStringLiteral("file_size"), bundle.track.fileSize);
        trackObj.insert(QStringLiteral("duration_sec"), durationSec);
        trackObj.insert(QStringLiteral("play_count"), playCount);
        trackObj.insert(QStringLiteral("date_added"), bundle.track.fileMtime);
        trackObj.insert(QStringLiteral("last_played"), bundle.lastPlayedSecs);

        QJsonObject out{
            {QStringLiteral("found"), true},
            {QStringLiteral("origin"), bundle.origin},
            {QStringLiteral("title"), titleDisplay},
            {QStringLiteral("artist"), bundle.track.artistName},
            {QStringLiteral("album"), bundle.track.albumTitle},
            {QStringLiteral("album_artist"), bundle.track.albumArtistName},
            {QStringLiteral("composer"), composer},
            {QStringLiteral("genre"), genreJoined},
            {QStringLiteral("date"), bundle.track.date},
            {QStringLiteral("year"), yearVal},
            {QStringLiteral("track_number"), bundle.track.trackNumber},
            {QStringLiteral("disc_number"), bundle.track.discNumber},
            {QStringLiteral("comment"), comment},
            {QStringLiteral("path"), publicPath},
            {QStringLiteral("file_size"), bundle.track.fileSize},
            {QStringLiteral("codec"), codec},
            {QStringLiteral("bitrate_kbps"), bitrate},
            {QStringLiteral("sample_rate_hz"), sampleRate},
            {QStringLiteral("bit_depth"), bitDepth},
            {QStringLiteral("channels"), channels},
            {QStringLiteral("duration_sec"), durationSec},
            {QStringLiteral("duration_ms"), bundle.track.durationMs},
            {QStringLiteral("play_count"), playCount},
            {QStringLiteral("date_added"), bundle.track.fileMtime},
            {QStringLiteral("last_played"), bundle.lastPlayedSecs},
            {QStringLiteral("track"), trackObj},
            {QStringLiteral("audio"), QJsonObject{
                {QStringLiteral("codec"), codec},
                {QStringLiteral("sample_rate_hz"), sampleRate},
                {QStringLiteral("bitrate_kbps"), bitrate},
                {QStringLiteral("bit_depth"), bitDepth},
                {QStringLiteral("channels"), channels},
                {QStringLiteral("duration_ms"), bundle.track.durationMs},
                {QStringLiteral("duration_sec"), durationSec},
                {QStringLiteral("file_size"), bundle.track.fileSize},
                {QStringLiteral("file_mtime"), bundle.track.fileMtime},
            }},
            {QStringLiteral("metadata"), QJsonObject{
                {QStringLiteral("tags"), tagsObj},
            }},
            {QStringLiteral("genres"), QJsonArray::fromStringList(bundle.genres)},
            {QStringLiteral("rating"), QJsonObject{
                {QStringLiteral("file_rating"), bundle.track.rating0To100},
                {QStringLiteral("effective_rating"), bundle.track.effectiveRating0To100},
                {QStringLiteral("has_user_rating"), bundle.track.hasUserRating},
                {QStringLiteral("user_rating"),
                 (bundle.track.hasUserRating && bundle.track.effectiveRating0To100 >= 0)
                     ? bundle.track.effectiveRating0To100 : Rating::unset},
            }},
            {QStringLiteral("preference"), trackObj.value(QStringLiteral("preference"))},
            {QStringLiteral("flags"), QJsonObject{
                {QStringLiteral("never_radio"), bundle.neverRadio},
                {QStringLiteral("no_learn"), bundle.noLearn},
            }},
        };
        if (!bundle.extensionInfo.isEmpty()) {
            out.insert(QStringLiteral("extension"), bundle.extensionInfo);
        }
        return out;
    };

    const auto findQueueTrack = [this, &connArg](const QString &needle) -> std::optional<Track> {
        if (needle.isEmpty() || m_core.m_player == nullptr) return std::nullopt;
        const bool needleExt = isExtensionMedia(needle);
        const QString cleanedNeedle = needleExt ? needle : cleanPathQ(needle);
        const QString absNeedle = needleExt ? needle : absoluteFilePathQ(needle);
        const auto matches = [&](const Track &t) {
            if (t.path.isEmpty()) return false;
            if (!connArg.isEmpty() && t.extensionConnectionId != connArg) return false;
            if (t.path == needle) return true;
            if (!needleExt && !isExtensionMedia(t.path)) {
                const QString tc = cleanPathQ(t.path);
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

    const auto buildExtensionReply = [this, &buildBundleJson](const Track &extTrack) -> QJsonObject {
        DetailBundle bundle;
        bundle.origin = QStringLiteral("extension");
        bundle.track = extTrack;
        QString extId;
        if (const auto media = MediaRef::fromUri(extTrack.path)) {
            extId = media->extensionId;
        } else if (extTrack.extensionListing && !extTrack.extensionListing->ownerExtension.isEmpty()) {
            extId = extTrack.extensionListing->ownerExtension;
        }
        QString service;
        if (extTrack.extensionListing && !extTrack.extensionListing->service.isEmpty()) {
            service = extTrack.extensionListing->service;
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
            provider = !extTrack.sourceAttribution.isEmpty() ? extTrack.sourceAttribution : extId;
        }
        QJsonObject extInfo{
            {QStringLiteral("extension_id"), extId},
            {QStringLiteral("provider"), provider},
            {QStringLiteral("service"), service},
        };
        if (!extTrack.extensionConnectionId.isEmpty()) {
            extInfo.insert(QStringLiteral("connection_id"), extTrack.extensionConnectionId);
        }
        if (!extTrack.extensionListingId.isEmpty()) {
            extInfo.insert(QStringLiteral("listing_id"), extTrack.extensionListingId);
        }
        if (!extTrack.sourceAttribution.isEmpty()) {
            extInfo.insert(QStringLiteral("source_attribution"), extTrack.sourceAttribution);
        }
        if (!extTrack.isrc.isEmpty()) {
            extInfo.insert(QStringLiteral("isrc"), extTrack.isrc);
        }
        bundle.extensionInfo = std::move(extInfo);
        bundle.neverRadio = m_core.trackFlag(bundle.track.path, QStringLiteral("never_radio"));
        bundle.noLearn = m_core.trackFlag(bundle.track.path, QStringLiteral("no_learn"));
        if (m_core.m_listenHistory != nullptr) {
            const auto aff = m_core.m_listenHistory->trackAffinities().value(bundle.track.path);
            bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
            bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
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
        if (isExtensionMedia(pathArg)) {
            if (const auto queued = findQueueTrack(pathArg)) {
                return buildExtensionReply(*queued);
            }
            QJsonObject errObj = makeError(
                QStringLiteral("Extension track is unavailable: %1").arg(pathArg),
                QStringLiteral("track_unavailable"));
            errObj.insert(QStringLiteral("path"), pathArg);
            return errObj;
        }

        const auto queued = findQueueTrack(pathArg);
        if (queued && (isExtensionMedia(queued->path) || queued->hasServiceSource())) {
            return buildExtensionReply(*queued);
        }

        const auto sources = m_core.radioSources();
        const QString cleanedPath = cleanPathQ(pathArg);
        const QString absPath = absoluteFilePathQ(pathArg);
        resolved = sources.trackForPath(absPath);
        if (resolved.path.isEmpty() && cleanedPath != absPath) {
            resolved = sources.trackForPath(cleanedPath);
        }
        if (resolved.path.isEmpty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(absPath);
            if (resolved.path.isEmpty() && cleanedPath != absPath) {
                resolved = m_core.m_database->trackForPath(cleanedPath);
            }
        }
        if (!resolved.path.isEmpty()) {
            fromLibrary = true;
        } else {
            // Ad-hoc local file probe outside library scan roots.
            const QString probePath = absPath.isEmpty() ? cleanedPath : absPath;
            const QString probeName = fileNameQ(probePath);
            const QString displayName = probeName.isEmpty() ? probePath : probeName;
            const QString publicProbe = TrackJson::publicPath(probePath);
#ifdef Q_OS_UNIX
            const QByteArray nativePath = probePath.toUtf8();
            struct stat st {};
            if (::stat(nativePath.constData(), &st) != 0) {
                const int err = errno;
                if (err == ENOENT || err == ENOTDIR) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Local file not found on disk: %1").arg(displayName),
                        QStringLiteral("file_missing"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                if (err == EACCES || err == EPERM) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            if (S_ISDIR(st.st_mode)) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: path is a directory (%1)").arg(displayName),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            const bool rootNoReadBits = (::geteuid() == 0)
                && ((st.st_mode & (S_IRUSR | S_IRGRP | S_IROTH)) == 0);
            if (rootNoReadBits || ::access(nativePath.constData(), R_OK) != 0) {
                const int err = rootNoReadBits ? EACCES : errno;
                if (err == EACCES || err == EPERM) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            const int probeFd = ::open(nativePath.constData(), O_RDONLY | O_CLOEXEC);
            if (probeFd < 0) {
                const int err = errno;
                if (err == EACCES || err == EPERM) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                        QStringLiteral("permission_denied"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                if (err == ENOENT || err == ENOTDIR) {
                    QJsonObject errObj = makeError(
                        QStringLiteral("Local file not found on disk: %1").arg(displayName),
                        QStringLiteral("file_missing"));
                    errObj.insert(QStringLiteral("path"), publicProbe);
                    errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                    return errObj;
                }
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: %1").arg(QString::fromLocal8Bit(std::strerror(err))),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                errObj.insert(QStringLiteral("os_error"), QString::fromLocal8Bit(std::strerror(err)));
                return errObj;
            }
            ::close(probeFd);
            const qint64 probedSize = static_cast<qint64>(st.st_size);
#else
            if (!probeInfo.exists()) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Local file not found on disk: %1").arg(displayName),
                    QStringLiteral("file_missing"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            if (probeInfo.isDir()) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read audio metadata: path is a directory (%1)").arg(displayName),
                    QStringLiteral("unreadable_audio"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            if (!probeInfo.isReadable()) {
                QJsonObject errObj = makeError(
                    QStringLiteral("Cannot read local file (permission denied): %1").arg(displayName),
                    QStringLiteral("permission_denied"));
                errObj.insert(QStringLiteral("path"), publicProbe);
                return errObj;
            }
            const qint64 probedSize = probeInfo.size();
#endif
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                    Track probed = tagReader.read(probePath, &fullMeta);
                    if (!probed.scanError.isEmpty()) {
                        outcome.scanError = probed.scanError;
                        return outcome;
                    }
                    if (probed.fileSize <= 0 && probedSize > 0) probed.fileSize = probedSize;
                    if (queued) {
                        if (probed.title.isEmpty()) probed.title = queued->title;
                        if (probed.artistName.isEmpty()) probed.artistName = queued->artistName;
                        if (probed.albumTitle.isEmpty()) probed.albumTitle = queued->albumTitle;
                        if (probed.albumArtistName.isEmpty()) probed.albumArtistName = queued->albumArtistName;
                        if (probed.date.isEmpty()) probed.date = queued->date;
                        if (probed.durationMs <= 0 && queued->durationMs > 0) probed.durationMs = queued->durationMs;
                        if (probed.effectiveRating0To100 < 0 && queued->effectiveRating0To100 >= 0) {
                            probed.effectiveRating0To100 = queued->effectiveRating0To100;
                            probed.hasUserRating = queued->hasUserRating;
                        }
                    }
                    outcome.bundle.origin = QStringLiteral("adhoc_local");
                    outcome.bundle.track = std::move(probed);
                    outcome.bundle.fullMeta = std::move(fullMeta);
                    outcome.bundle.genres = GenreTags::fromMetadata(outcome.bundle.fullMeta);
                    if (outcome.bundle.genres.isEmpty()) {
                        outcome.bundle.genres = outcome.bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
                    }
                    outcome.bundle.neverRadio = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NeverRadio);
                    outcome.bundle.noLearn = stores.library.trackFlag(
                        outcome.bundle.track.path, Database::TrackFlag::NoLearn);
                    const auto aff = stores.history.trackAffinities().value(outcome.bundle.track.path);
                    outcome.bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
                    outcome.bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
                    return outcome;
                },
                [ctx, sharedReply, buildBundleJson, publicProbe](Async::Result<AdhocOutcome> res) mutable {
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(
                            res.error.message.isEmpty() ? QStringLiteral("Track details failed") : res.error.message));
                        return;
                    }
                    if (!res.value->scanError.isEmpty()) {
                        QJsonObject errObj = makeError(
                            QStringLiteral("Cannot read audio metadata: %1").arg(res.value->scanError),
                            QStringLiteral("unreadable_audio"));
                        errObj.insert(QStringLiteral("path"), publicProbe);
                        (*sharedReply)(std::move(errObj));
                        return;
                    }
                    (*sharedReply)(buildBundleJson(res.value->bundle));
                });
            return {};
        }
    }

    if (fromLibrary && (isExtensionMedia(resolved.path) || resolved.hasServiceSource())) {
        return buildExtensionReply(resolved);
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                    bundle.genres = bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
                }
                bundle.neverRadio = m_core.trackFlag(bundle.track.path, QStringLiteral("never_radio"));
                bundle.noLearn = m_core.trackFlag(bundle.track.path, QStringLiteral("no_learn"));
                if (m_core.m_listenHistory != nullptr) {
                    const auto aff = m_core.m_listenHistory->trackAffinities().value(bundle.track.path);
                    bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
                    bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
                }
                sendBundle(std::move(bundle));
            });
        return {};
    }

    reader->read(ctx->token(), 1,
        [resolved](LibraryReader::Stores &stores) -> DetailBundle {
            DetailBundle bundle;
            bundle.origin = QStringLiteral("library");
            bundle.track = stores.library.trackForPath(resolved.path);
            if (bundle.track.path.isEmpty()) bundle.track = resolved;
            stores.library.enrichTrackForStatus(bundle.track);
            bundle.fullMeta = stores.library.fullMetadata(bundle.track.path);
            bundle.genres = stores.library.genresForTrack(bundle.track.path);
            if (bundle.genres.isEmpty()) {
                bundle.genres = bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
            }
            bundle.neverRadio = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NeverRadio);
            bundle.noLearn = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NoLearn);
            const auto aff = stores.history.trackAffinities().value(bundle.track.path);
            bundle.listenCount = std::max(aff.listenCount, aff.playEvents);
            bundle.lastPlayedSecs = aff.lastPlayedAtSecs;
            return bundle;
        },
        [ctx, sendBundle = std::move(sendBundle), sharedReply](Async::Result<DetailBundle> res) mutable {
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Track details failed") : res.error.message));
                return;
            }
            sendBundle(std::move(*res.value));
        });
    return {};
}

void RuntimeIpcV2::replyWithLibraryRoots(IpcServer::Reply reply)
{
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> QJsonArray {
            QJsonArray roots;
            for (const ScanRoot &r : stores.library.scanRoots()) {
                int trackCount = 0;
                if (const auto fps = stores.library.trackFingerprints(r.path); fps.has_value()) {
                    for (auto it = fps->cbegin(); it != fps->cend(); ++it) {
                        if (!it.value().missing) ++trackCount;
                    }
                }
                roots.append(QJsonObject{
                    {QStringLiteral("id"), r.id},
                    {QStringLiteral("name"), r.name},
                    {QStringLiteral("path"), r.path},
                    {QStringLiteral("exists"), pathIsDirQ(r.path)},
                    {QStringLiteral("track_count"), trackCount},
                    {QStringLiteral("scan_enabled"), r.scanEnabled},
                    {QStringLiteral("library_enabled"), r.libraryEnabled},
                    {QStringLiteral("last_scanned_at"), r.lastScannedAt},
                    {QStringLiteral("last_error"), r.lastError},
                });
            }
            return roots;
        },
        [ctx, reply = std::move(reply)](Async::Result<QJsonArray> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty()
                    ? QStringLiteral("Failed to list source directories") : res.error.message));
                return;
            }
            reply({{QStringLiteral("roots"), *res.value}});
        });
}

QJsonObject RuntimeIpcV2::handleLibraryRootsList()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    replyWithLibraryRoots(std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryRootsAdd(const QJsonObject &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const int targetId = args.value(QStringLiteral("id")).toInt(0);
    const QString cleaned = cleanDirPath(args.value(QStringLiteral("path")).toString());
    if (cleaned.isEmpty() && targetId <= 0) {
        return makeError(QStringLiteral("library-roots-add requires a non-empty \"path\""),
                         QStringLiteral("invalid-request"));
    }
    const QVector<ScanRoot> precheck = m_core.m_database->scanRoots();
    bool matchesExisting = false;
    for (const ScanRoot &r : precheck) {
        if (targetId > 0) {
            if (r.id == targetId) {
                matchesExisting = true;
                break;
            }
        } else if (!cleaned.isEmpty() && cleanDirPath(r.path) == cleaned) {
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
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const QString explicitName = args.value(QStringLiteral("name")).toString().trimmed();
    const bool hasScanEnabled = args.contains(QStringLiteral("scan_enabled"));
    const bool hasLibraryEnabled = args.contains(QStringLiteral("library_enabled"));
    const bool scanEnabled = args.value(QStringLiteral("scan_enabled")).toBool(true);
    const bool libraryEnabled = args.value(QStringLiteral("library_enabled")).toBool(true);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.beginLibraryRootsUpdate([this, alive, targetId, cleaned, explicitName, hasScanEnabled, hasLibraryEnabled,
                                    scanEnabled, libraryEnabled, sharedReply]() mutable {
        if (!alive.alive()) return;
        const QVector<ScanRoot> existing = m_core.m_database->scanRoots();
        ScanRoot target;
        bool found = false;
        for (const ScanRoot &r : existing) {
            if (targetId > 0) {
                if (r.id == targetId) {
                    target = r;
                    found = true;
                    break;
                }
            } else if (!cleaned.isEmpty() && cleanDirPath(r.path) == cleaned) {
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
            target.name = !explicitName.isEmpty()
                ? explicitName
                : (fileNameQ(cleaned).isEmpty() ? cleaned : fileNameQ(cleaned));
            target.path = cleaned;
            target.scanEnabled = scanEnabled;
            target.libraryEnabled = libraryEnabled;
        } else {
            if (!explicitName.isEmpty()) target.name = explicitName;
            if (hasScanEnabled) target.scanEnabled = scanEnabled;
            if (hasLibraryEnabled) target.libraryEnabled = libraryEnabled;
        }
        if (!m_core.m_database->saveScanRoot(target)) {
            const QString err = m_core.m_database->lastError();
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Failed to save source directory") : err));
            return;
        }
        const QVector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(updated);
        notifyLibraryChanged();
        if (*sharedReply) {
            replyWithLibraryRoots(std::move(*sharedReply));
        }
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryRootsRemove(const QJsonObject &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const QString cleaned = cleanDirPath(args.value(QStringLiteral("path")).toString());
    const int targetId = args.value(QStringLiteral("id")).toInt(0);
    if (cleaned.isEmpty() && targetId <= 0) {
        return makeError(QStringLiteral("library-roots-remove requires \"path\" or \"id\""),
                         QStringLiteral("invalid-request"));
    }

    const QVector<ScanRoot> existing = m_core.m_database->scanRoots();
    int foundId = 0;
    for (const ScanRoot &r : existing) {
        if ((targetId > 0 && r.id == targetId)
            || (!cleaned.isEmpty() && cleanDirPath(r.path) == cleaned)) {
            foundId = r.id;
            break;
        }
    }
    if (foundId <= 0) {
        return makeError(QStringLiteral("Source directory not found"), QStringLiteral("not-found"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.beginLibraryRootsUpdate([this, alive, foundId, sharedReply]() mutable {
        if (!alive.alive()) return;
        if (!m_core.m_database->removeScanRoot(foundId)) {
            const QString err = m_core.m_database->lastError();
            m_core.endLibraryRootsUpdate(std::nullopt);
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Failed to remove source directory") : err));
            return;
        }
        const QVector<ScanRoot> updated = m_core.m_database->scanRoots();
        m_core.endLibraryRootsUpdate(updated);
        notifyLibraryChanged();
        if (*sharedReply) {
            replyWithLibraryRoots(std::move(*sharedReply));
        }
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryLinkRootsList()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> QJsonObject {
            QJsonArray rootsArr;
            const QVector<LinkRoot> roots = stores.library.linkRoots();
            for (const LinkRoot &lr : roots) {
                rootsArr.append(QJsonObject{
                    {QStringLiteral("id"), lr.id},
                    {QStringLiteral("name"), lr.name},
                    {QStringLiteral("source_prefix"), lr.sourcePrefix},
                    {QStringLiteral("target_prefix"), lr.targetPrefix},
                    {QStringLiteral("old_prefix"), lr.sourcePrefix},
                    {QStringLiteral("new_prefix"), lr.targetPrefix},
                    {QStringLiteral("priority"), lr.priority},
                    {QStringLiteral("readable"), lr.readable},
                    {QStringLiteral("writable"), lr.writable},
                    {QStringLiteral("enabled"), lr.enabled},
                    {QStringLiteral("target_exists"), pathIsDirQ(lr.targetPrefix)},
                });
            }
            QSet<QString> unlinkedSet;
            for (const ScanRoot &sr : stores.library.scanRoots()) {
                if (!pathIsDirQ(sr.path)) {
                    bool covered = false;
                    for (const LinkRoot &lr : roots) {
                        if (lr.enabled && !lr.sourcePrefix.isEmpty()
                            && (sr.path == lr.sourcePrefix || sr.path.startsWith(lr.sourcePrefix + QLatin1Char('/')))) {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered) unlinkedSet.insert(sr.path);
                }
            }
            for (const QString &missingPath : stores.library.missingTrackPaths()) {
                const QString parent = absoluteParentDirQ(missingPath);
                if (parent.isEmpty() || pathIsDirQ(parent)) continue;
                bool covered = false;
                for (const LinkRoot &lr : roots) {
                    if (lr.enabled && !lr.sourcePrefix.isEmpty()
                        && (missingPath == lr.sourcePrefix || missingPath.startsWith(lr.sourcePrefix + QLatin1Char('/')))) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) unlinkedSet.insert(parent);
            }
            QStringList unlinkedList = unlinkedSet.values();
            unlinkedList.sort(Qt::CaseInsensitive);
            return {
                {QStringLiteral("link_roots"), rootsArr},
                {QStringLiteral("unlinked_prefixes"), QJsonArray::fromStringList(unlinkedList)},
            };
        },
        [ctx, reply = std::move(reply)](Async::Result<QJsonObject> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty()
                    ? QStringLiteral("Failed to list link roots") : res.error.message));
                return;
            }
            reply(*res.value);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryLinkRootsApply(const QJsonObject &args)
{
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"), QStringLiteral("unavailable"));
    }
    const QString oldRaw = args.contains(QStringLiteral("old_prefix"))
        ? args.value(QStringLiteral("old_prefix")).toString()
        : args.value(QStringLiteral("source_prefix")).toString();
    const QString newRaw = args.contains(QStringLiteral("new_prefix"))
        ? args.value(QStringLiteral("new_prefix")).toString()
        : args.value(QStringLiteral("target_prefix")).toString();
    const bool remove = args.value(QStringLiteral("remove")).toBool(false);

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

    const QVector<LinkRoot> existing = m_core.m_database->linkRoots();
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
            return makeError(QStringLiteral("Link root not found for prefix: %1").arg(oldPrefix),
                             QStringLiteral("not-found"));
        }
        if (!m_core.m_database->removeLinkRoot(match.id)) {
            return makeError(m_core.m_database->lastError());
        }
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("link_roots")});
        return {
            {QStringLiteral("updated_count"), 0},
            {QStringLiteral("removed"), true},
            {QStringLiteral("message"), QStringLiteral("Removed link root for %1.").arg(oldPrefix)},
        };
    }

    LinkRoot target = found ? match : LinkRoot{};
    target.name = args.value(QStringLiteral("name")).toString().trimmed();
    if (target.name.isEmpty()) {
        target.name = found && !match.name.isEmpty()
            ? match.name
            : (fileNameQ(newPrefix).isEmpty() ? newPrefix : fileNameQ(newPrefix));
    }
    target.sourcePrefix = oldPrefix;
    target.targetPrefix = newPrefix;
    if (args.contains(QStringLiteral("priority"))) {
        target.priority = args.value(QStringLiteral("priority")).toInt(100);
    } else if (!found) {
        target.priority = 100 + static_cast<int>(existing.size()) * 10;
    }
    target.readable = args.value(QStringLiteral("readable")).toBool(true);
    target.writable = args.value(QStringLiteral("writable")).toBool(false);
    target.enabled = args.value(QStringLiteral("enabled")).toBool(true);

    if (!m_core.m_database->saveLinkRoot(target)) {
        return makeError(m_core.m_database->lastError());
    }

    int updatedCount = 0;
    if (const auto fps = m_core.m_database->trackFingerprints(oldPrefix); fps.has_value()) {
        updatedCount = static_cast<int>(fps->size());
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("link_roots")});
    return {
        {QStringLiteral("updated_count"), updatedCount},
        {QStringLiteral("old_prefix"), oldPrefix},
        {QStringLiteral("new_prefix"), newPrefix},
        {QStringLiteral("message"),
         QStringLiteral("Linked %1 to %2 (%3 library tracks matched).").arg(oldPrefix, newPrefix).arg(updatedCount)},
    };
}

QJsonObject RuntimeIpcV2::handleMpdSource(const QJsonObject &args)
{
    if (!m_core.m_state || !m_core.m_importService) return makeError(QStringLiteral("MPD import is unavailable"));
    auto &settings = *m_core.m_state;
    auto &service = *m_core.m_importService;
    const auto action = args.value(QStringLiteral("action")).toString(QStringLiteral("status"));
    MpdImportRequest request;
    request.host = settings.setting(QStringLiteral("mpd.host"), request.host);
    request.port = settings.setting(QStringLiteral("mpd.port"), QStringLiteral("6600")).toUShort();
    request.musicDirectory = settings.setting(QStringLiteral("mpd.musicDirectory"));
    request.configPath = settings.setting(QStringLiteral("mpd.configPath"));
    if (action == QLatin1String("settings") || action == QLatin1String("import")) {
        const auto host = args.value(QStringLiteral("host"));
        const auto directory = args.value(QStringLiteral("music_directory"));
        const auto password = args.value(QStringLiteral("password"));
        const int port = args.value(QStringLiteral("port")).toInt(args.contains(QStringLiteral("port")) ? -1 : request.port);
        if ((!host.isUndefined() && (!host.isString() || host.toString().trimmed().isEmpty()))
            || (!directory.isUndefined() && !directory.isString()) || port <= 0 || port > 65535
            || (!password.isUndefined() && (!password.isString() || password.toString().contains(QChar::Null)
                || password.toString().contains(QLatin1Char('\n')) || password.toString().contains(QLatin1Char('\r'))))) {
            return makeError(QStringLiteral("Enter a host, a port from 1 to 65535, and a valid music directory and password"),
                             QStringLiteral("invalid-request"));
        }
        request.host = host.toString(request.host).trimmed();
        request.port = static_cast<quint16>(port);
        request.musicDirectory = directory.toString(request.musicDirectory).trimmed();
        request.password = password.toString(settings.setting(QStringLiteral("mpd.password")));
        if (action == QLatin1String("import") && (service.mpdRunning() || request.musicDirectory.isEmpty())) {
            return makeError(service.mpdRunning() ? QStringLiteral("MPD import is already running")
                : QStringLiteral("Set the MPD music directory before importing"), QStringLiteral("mpd-unavailable"));
        }
        if (!host.isUndefined()) settings.setSetting(QStringLiteral("mpd.host"), request.host);
        if (args.contains(QStringLiteral("port"))) settings.setSetting(QStringLiteral("mpd.port"), QString::number(port));
        if (!directory.isUndefined()) settings.setSetting(QStringLiteral("mpd.musicDirectory"), request.musicDirectory);
        if (!password.isUndefined()) settings.setSetting(QStringLiteral("mpd.password"), request.password);
        if (action == QLatin1String("import")) service.importMpd(request);
    } else if (action == QLatin1String("cancel")) {
        service.cancelMpd();
    } else if (action != QLatin1String("status")) {
        return makeError(QStringLiteral("Choose status, settings, import, or cancel"), QStringLiteral("invalid-request"));
    }
    return {
        {QStringLiteral("host"), request.host}, {QStringLiteral("port"), request.port},
        {QStringLiteral("music_directory"), request.musicDirectory},
        {QStringLiteral("password_set"), !settings.setting(QStringLiteral("mpd.password")).isEmpty()},
        {QStringLiteral("running"), service.mpdRunning()}, {QStringLiteral("message"), m_mpdNotice},
    };
}

QJsonObject RuntimeIpcV2::handleRemoveMissing()
{
    if (m_core.m_selectedHistory) {
        return makeError(QStringLiteral("Rescan Core library sources to refresh missing files"),
                         QStringLiteral("rescan-required"));
    }
    if (!m_core.m_database || !m_core.m_playlistDb) {
        return makeError(QStringLiteral("The library is unavailable"));
    }
    const auto removed = m_core.m_database->removeMissingTracks(m_core.m_database->missingTrackPaths());
    if (!removed) return makeError(m_core.m_database->lastError());
    if (!removed->isEmpty()) {
        if (m_core.m_playlistDb->markItemsMissing(*removed) < 0) return makeError(m_core.m_playlistDb->lastError());
        const QSet<QString> paths(removed->cbegin(), removed->cend());
        QVector<int> rows;
        const auto &queue = m_core.m_player->queue();
        for (int row = 0; row < queue.size(); ++row) {
            if (paths.contains(queue.at(row).path)) rows.append(row);
        }
        if (!rows.isEmpty()) m_core.m_player->removeRows(rows);
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("missing_tracks")});
        publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("items")});
    }
    return {{QStringLiteral("removed"), static_cast<int>(removed->size())}};
}

QJsonObject RuntimeIpcV2::handleLibraryScanConfig(const QJsonObject &args)
{
    if (!m_core.m_state) return makeError(QStringLiteral("Runtime settings are unavailable"));
    const auto profile = args.value(QStringLiteral("power"));
    const auto placeholders = args.value(QStringLiteral("show_placeholders"));
    const auto excludedDirs = args.value(QStringLiteral("excluded_directories"));
    const auto resetExcluded = args.value(QStringLiteral("reset_excluded_directories"));
    if (!profile.isUndefined() && profile != QLatin1String("background")
        && profile != QLatin1String("balanced") && profile != QLatin1String("turbo")) {
        return makeError(QStringLiteral("Choose Background, Balanced, or Turbo"), QStringLiteral("invalid-request"));
    }
    if (!placeholders.isUndefined() && !placeholders.isBool()) {
        return makeError(QStringLiteral("show_placeholders must be a boolean"), QStringLiteral("invalid-request"));
    }
    if (!resetExcluded.isUndefined() && !resetExcluded.isBool()) {
        return makeError(QStringLiteral("reset_excluded_directories must be a boolean"), QStringLiteral("invalid-request"));
    }
    std::vector<std::string> parsedExcluded;
    if (!excludedDirs.isUndefined()) {
        if (!excludedDirs.isArray()) {
            return makeError(QStringLiteral("excluded_directories must be an array of strings"), QStringLiteral("invalid-request"));
        }
        const QJsonArray arr = excludedDirs.toArray();
        parsedExcluded.reserve(static_cast<std::size_t>(arr.size()));
        for (const QJsonValue &entry : arr) {
            if (!entry.isString()) {
                return makeError(QStringLiteral("excluded_directories entries must be strings"), QStringLiteral("invalid-request"));
            }
            parsedExcluded.push_back(entry.toString().toUtf8().toStdString());
        }
    }
    const auto profileKey = QStringLiteral("scan.profile");
    const auto guessedKey = QStringLiteral("scan.guessedPlaceholders");
    const bool doResetExcluded = resetExcluded.toBool(false);
    const bool exclusionsUpdated = doResetExcluded || !excludedDirs.isUndefined();
    if (!profile.isUndefined()) m_core.m_state->setSetting(profileKey, profile.toString());
    if (!placeholders.isUndefined()) m_core.m_state->setSetting(guessedKey, placeholders.toBool() ? QStringLiteral("1") : QStringLiteral("0"));
    if (doResetExcluded) {
        ScanService::resetExcludedDirectories(*m_core.m_state, m_core.m_database.get());
    } else if (!excludedDirs.isUndefined()) {
        ScanService::saveExcludedDirectories(*m_core.m_state, parsedExcluded, m_core.m_database.get());
    }
    const QJsonObject config{
        {QStringLiteral("power"), m_core.m_state->setting(profileKey, QStringLiteral("balanced"))},
        {QStringLiteral("show_placeholders"), m_core.m_state->setting(guessedKey, QStringLiteral("0")) == QLatin1String("1")},
        {QStringLiteral("excluded_directories"), ScanService::excludedDirectoriesJson(*m_core.m_state)},
    };
    if (!profile.isUndefined() || !placeholders.isUndefined() || exclusionsUpdated) {
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("scan_config")},
                           {{QStringLiteral("scan_config"), config}});
    }
    if (exclusionsUpdated) {
        flushLibraryChanged();
    }
    return config;
}

QJsonObject RuntimeIpcV2::handleLibraryScanStart(const QJsonObject &args)
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    const QString root = args.value(QStringLiteral("root")).toString().trimmed();
    const int rootId = args.value(QStringLiteral("root_id")).toInt(0);
    const bool force = args.value(QStringLiteral("force")).toBool(false);
    if (m_core.m_scanService->scanning()) {
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("running"), m_core.m_scanService->running()},
            {QStringLiteral("scanning"), m_core.m_scanService->scanning()},
            {QStringLiteral("root"), root.isEmpty() ? QString{} : cleanPathQ(root)},
            {QStringLiteral("root_id"), rootId},
            {QStringLiteral("message"), QStringLiteral("A scan is already running.")},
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
            const QVector<ScanRoot> roots = m_core.m_database->scanRoots();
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
    return {
        {QStringLiteral("started"), started},
        {QStringLiteral("running"), running},
        {QStringLiteral("scanning"), scanning},
        {QStringLiteral("root"), cleanRoot},
        {QStringLiteral("root_id"), rootId},
        {QStringLiteral("message"), msg},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanStatus()
{
    const bool running = m_core.m_scanService != nullptr && m_core.m_scanService->running();
    const bool scanning = m_core.m_scanService != nullptr && m_core.m_scanService->scanning();
    const bool idle = m_core.m_scanService == nullptr || m_core.m_scanService->idle();
    const QJsonObject jobs = m_core.ipcActiveJobsJson();
    QJsonObject out{
        {QStringLiteral("running"), running},
        {QStringLiteral("scanning"), scanning},
        {QStringLiteral("idle"), idle},
        {QStringLiteral("scan_pending_fill_count"), jobs.value(QStringLiteral("scan_pending_fill_count"))},
        {QStringLiteral("scan_fill_paused"), jobs.value(QStringLiteral("scan_fill_paused"))},
        {QStringLiteral("scan_settling"), jobs.value(QStringLiteral("scan_settling"))},
        {QStringLiteral("active_jobs"), jobs},
        {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
    };
    if (m_lastScanProgress) {
        out.insert(QStringLiteral("progress"), QJsonObject{
            {QStringLiteral("enumerated"), m_lastScanProgress->enumerated},
            {QStringLiteral("total"), m_lastScanProgress->total},
            {QStringLiteral("processed"), m_lastScanProgress->processed},
            {QStringLiteral("remaining"), m_lastScanProgress->remaining},
            {QStringLiteral("phase"), m_lastScanProgress->phase},
            {QStringLiteral("background"), m_lastScanProgress->background},
        });
    } else {
        out.insert(QStringLiteral("progress"), QJsonValue::Null);
    }
    if (m_lastScanOutcome) {
        out.insert(QStringLiteral("last_outcome"), QJsonObject{
            {QStringLiteral("enumerated"), m_lastScanOutcome->enumerated},
            {QStringLiteral("indexed"), m_lastScanOutcome->indexed},
            {QStringLiteral("skipped"), m_lastScanOutcome->skipped},
            {QStringLiteral("canceled"), m_lastScanOutcome->canceled},
            {QStringLiteral("background"), m_lastScanOutcome->background},
            {QStringLiteral("error"), m_lastScanOutcome->error},
        });
    } else {
        out.insert(QStringLiteral("last_outcome"), QJsonValue::Null);
    }
    return out;
}

QJsonObject RuntimeIpcV2::handleLibraryScanCancel()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->cancel();
    return {
        {QStringLiteral("canceled"), true},
        {QStringLiteral("running"), m_core.m_scanService->running()},
        {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanResume()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->resumeFill();
    return {
        {QStringLiteral("running"), m_core.m_scanService->running()},
        {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanDiscard()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        // Direct non-IPC call fallback (e.g. unit test calling dispatch directly).
        auto syncResult = std::make_shared<std::optional<QJsonObject>>();
        const auto alive = m_alive.token();
        m_core.m_scanService->discardPendingFill([this, alive, syncResult](bool ok, const QString &error) {
            if (!alive.alive()) return;
            *syncResult = ok
                ? QJsonObject{{QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()}}
                : makeError(error.isEmpty() ? QStringLiteral("Could not discard pending metadata fill") : error);
        });
        return syncResult->value_or(QJsonObject{{QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()}});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    m_core.m_scanService->discardPendingFill([this, alive, sharedReply](bool ok, const QString &error) {
        if (!alive.alive() || !*sharedReply) return;
        if (!ok) {
            (*sharedReply)(makeError(error.isEmpty() ? QStringLiteral("Could not discard pending metadata fill") : error));
            return;
        }
        (*sharedReply)({
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    return {};
}

// ============================================================================
// 2. 98k Search
// ============================================================================

QJsonObject RuntimeIpcV2::handleSearchQuery(const QJsonObject &args, bool legacyShape)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("search needs a non-empty \"query\""), QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    PendingSearchRequest req;
    req.queryId = args.contains(QStringLiteral("query_id"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("query_id")).toInteger(0)))
        : m_nextSearchQueryId++;
    if (req.queryId == 0) req.queryId = m_nextSearchQueryId++;
    req.query = query;
    req.fuzzy = args.value(QStringLiteral("fuzzy")).toBool(false);
    req.offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    req.limit = legacyShape
        ? parseClampedInt(args, QStringLiteral("limit"), 50, 1, 500)
        : parseClampedInt(args, QStringLiteral("limit"), kDefaultSearchLimit, 0, kMaxCollectionLimit);
    req.includeSpans = !legacyShape && args.value(QStringLiteral("include_spans")).toBool(true);
    req.legacyShape = legacyShape;
    req.reply = std::move(reply);

    dispatchOrQueueSearch(std::move(req));
    return {};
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
        queryId, query, fuzzy, m_alive.token(),
        [this, req = std::move(req), submitStart](Search::DetailedQueryResult res) mutable {
            if (!req.reply) return;
            const int totalResults = static_cast<int>(res.results.size());
            const auto [start, end] = computeCollectionSlice(totalResults, req.offset, req.limit);

            if (req.legacyShape) {
                QJsonArray resultsArr;
                for (int i = start; i < end; ++i) {
                    const Track track = Search::trackFromRecord(res.results.at(i).rec);
                    resultsArr.append(serializeTrack(track));
                }
                req.reply({{QStringLiteral("results"), resultsArr}});
                return;
            }

            const auto spansStart = std::chrono::steady_clock::now();
            const Search::SearchQuery parsed = req.includeSpans ? Search::SearchQuery::parse(req.query) : Search::SearchQuery{};
            QJsonArray resultsArr;
            for (int i = start; i < end; ++i) {
                const auto &scored = res.results.at(i);
                const Track track = Search::trackFromRecord(scored.rec);
                QJsonObject entry{
                    {QStringLiteral("score"), scored.score},
                    {QStringLiteral("track"), serializeTrack(track)},
                };
                if (req.includeSpans) {
                    entry.insert(QStringLiteral("spans"), computeResultSpans(track, parsed, req.fuzzy));
                }
                resultsArr.append(std::move(entry));
            }
            const auto spansEnd = std::chrono::steady_clock::now();
            const qint64 spansUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - spansStart).count();
            const qint64 totalUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - submitStart).count();

            req.reply({
                {QStringLiteral("query_id"), static_cast<qint64>(req.queryId)},
                {QStringLiteral("index_state"), searchIndexStateName()},
                {QStringLiteral("indexed_tracks"), res.indexedTracks},
                {QStringLiteral("total_matches"), res.totalMatches},
                {QStringLiteral("hidden_matches"), res.hiddenMatches},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), req.limit},
                {QStringLiteral("has_more"), end < totalResults},
                {QStringLiteral("timing_us"), QJsonObject{
                    {QStringLiteral("parse_us"), res.parseUs},
                    {QStringLiteral("match_us"), res.matchUs},
                    {QStringLiteral("spans_us"), spansUs},
                    {QStringLiteral("total_us"), totalUs},
                    {QStringLiteral("narrowing_cache_hit"), res.narrowingCacheHit},
                }},
                {QStringLiteral("results"), resultsArr},
            });
        });
}

QJsonObject RuntimeIpcV2::handleSearchStatus()
{
    (void)ensureSearchWorker();
    return {
        {QStringLiteral("index_state"), searchIndexStateName()},
        {QStringLiteral("indexed_tracks"), m_indexedTracks},
        {QStringLiteral("last_error"), m_searchLastError},
    };
}

QJsonObject RuntimeIpcV2::handleSearchRebuild()
{
    auto *worker = ensureSearchWorker();
    m_searchState = m_indexedTracks > 0 ? SearchIndexState::Refreshing : SearchIndexState::Loading;
    worker->post([worker]() { worker->rebuildIndex(); });
    return {
        {QStringLiteral("rebuilding"), true},
        {QStringLiteral("index_state"), searchIndexStateName()},
        {QStringLiteral("indexed_tracks"), m_indexedTracks},
    };
}

// ============================================================================
// 3. Artwork
// ============================================================================


QJsonObject RuntimeIpcV2::handleFilesRoots()
{
    QJsonArray libraryRoots;
    QJsonArray linkRoots;
    if (m_core.m_database != nullptr) {
        for (const ScanRoot &r : m_core.m_database->scanRoots()) {
            libraryRoots.append(QJsonObject{
                {QStringLiteral("id"), r.id},
                {QStringLiteral("name"), r.name},
                {QStringLiteral("path"), r.path},
                {QStringLiteral("scan_enabled"), r.scanEnabled},
                {QStringLiteral("library_enabled"), r.libraryEnabled},
            });
        }
        for (const LinkRoot &lr : m_core.m_database->linkRoots()) {
            linkRoots.append(QJsonObject{
                {QStringLiteral("id"), lr.id},
                {QStringLiteral("name"), lr.name},
                {QStringLiteral("source_prefix"), lr.sourcePrefix},
                {QStringLiteral("target_prefix"), lr.targetPrefix},
                {QStringLiteral("priority"), lr.priority},
                {QStringLiteral("readable"), lr.readable},
                {QStringLiteral("writable"), lr.writable},
                {QStringLiteral("enabled"), lr.enabled},
            });
        }
    }
    return {
        {QStringLiteral("library_roots"), libraryRoots},
        {QStringLiteral("link_roots"), linkRoots},
        {QStringLiteral("home_dir"), homeDirQ()},
    };
}

QJsonObject RuntimeIpcV2::handleFilesList(const QJsonObject &args)
{
    const QString modeRaw = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
    const QString mode = modeRaw.isEmpty() ? QStringLiteral("library") : modeRaw;
    if (mode != QLatin1String("library") && mode != QLatin1String("system")) {
        return makeError(QStringLiteral("files-list \"mode\" must be library or system"), QStringLiteral("invalid-request"));
    }
    QString directory = args.value(QStringLiteral("directory")).toString();
    if (!directory.isEmpty()) directory = cleanPathQ(directory);
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = args.value(QStringLiteral("dir")).toString().trimmed().toLower() == QLatin1String("desc");
    const bool showUnsupported = args.value(QStringLiteral("show_unsupported")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sortTracks = [sortKey, descending](QVector<Track> &tracks) {
        if (sortKey.isEmpty() || sortKey == QLatin1String("name")) {
            std::stable_sort(tracks.begin(), tracks.end(), [descending](const Track &a, const Track &b) {
                const int cmp = QString::localeAwareCompare(a.filename, b.filename);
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
    const bool pageEntries = args.value(QStringLiteral("page_entries")).toBool();
    auto entryPage = [this, mode, computeParent, offset, limit](const QString &path, const QJsonArray &dirs,
                                                                const QJsonArray &other, const QVector<Track> &tracks) {
        const qsizetype total = dirs.size() + other.size() + tracks.size();
        if (total > kMaxCollectionLimit || offset > total || limit <= 0 || limit > 500)
            return makeError(QStringLiteral("Invalid Files page range"), QStringLiteral("invalid-request"));

        // Bind all pages to the same ordered membership even when the count is unchanged.
        muzaiten::native::Sha256Hasher hash;
        auto include = [&hash](char kind, const QString &name) {
            const QByteArray bytes = QByteArray(1, kind) + name.toUtf8() + '\0';
            hash.update(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
        };
        for (const auto &dir : dirs) include('d', dir.toObject().value(QStringLiteral("path")).toString());
        for (const auto &file : other) include('f', file.toObject().value(QStringLiteral("path")).toString());
        for (const auto &track : tracks) include('t', track.path);

        QJsonArray directories, unsupported, audio;
        qsizetype bytes = 0;
        int cursor = offset;
        for (; cursor < total && cursor - offset < limit; ++cursor) {
            QJsonArray *dest;
            QJsonObject row;
            if (cursor < dirs.size()) {
                dest = &directories;
                row = dirs.at(cursor).toObject();
            } else if (cursor < dirs.size() + other.size()) {
                dest = &unsupported;
                row = other.at(cursor - dirs.size()).toObject();
            } else {
                dest = &audio;
                row = serializeTrack(tracks.at(cursor - dirs.size() - other.size()));
            }
            bytes += QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 1;
            if (bytes > 512 * 1024) {
                if (cursor == offset) return makeError(QStringLiteral("File metadata exceeds the page budget"));
                break;
            }
            dest->append(row);
        }
        return QJsonObject{
            {QStringLiteral("mode"), mode},
            {QStringLiteral("directory"), path},
            {QStringLiteral("parent_directory"), computeParent(path)},
            {QStringLiteral("page_entries"), true},
            {QStringLiteral("listing_key"), QString::fromStdString(hash.finalizeHex())},
            {QStringLiteral("directories"), directories},
            {QStringLiteral("unsupported_files"), unsupported},
            {QStringLiteral("tracks"), audio},
            {QStringLiteral("total_count"), static_cast<int>(total)},
            {QStringLiteral("offset"), offset},
            {QStringLiteral("limit"), limit},
            {QStringLiteral("has_more"), cursor < total},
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
        QJsonArray dirsArr;
        QJsonArray unsupportedArr;
        QStringList audioPaths;
        QHash<QString, FsEntryInfo> audioInfos;
        for (const FsEntryInfo &entry : entries) {
            if (entry.isDir) {
                dirsArr.append(QJsonObject{
                    {QStringLiteral("name"), entry.name},
                    {QStringLiteral("path"), entry.absPath},
                });
            } else if (LibraryScanner::isSupportedAudioFile(entry.absPath)) {
                audioPaths.push_back(entry.absPath);
                audioInfos.insert(entry.absPath, entry);
            } else if (showUnsupported) {
                unsupportedArr.append(QJsonObject{
                    {QStringLiteral("name"), entry.name},
                    {QStringLiteral("path"), entry.absPath},
                    {QStringLiteral("size"), entry.size},
                });
            }
        }
        QVector<Track> tracks;
        tracks.reserve(audioPaths.size());
        const QVector<Track> known = (m_core.m_database != nullptr && !audioPaths.isEmpty())
            ? m_core.m_database->tracksForPaths(audioPaths)
            : QVector<Track>{};
        for (qsizetype i = 0; i < audioPaths.size(); ++i) {
            Track t = (i < known.size() && !known.at(i).path.isEmpty()) ? known.at(i) : Track{};
            if (t.path.isEmpty()) {
                const FsEntryInfo info = audioInfos.value(audioPaths.at(i));
                t.path = audioPaths.at(i);
                t.parentDir = directory;
                t.filename = info.name;
                t.title = completeBaseNameQ(info.absPath);
                t.fileSize = info.size;
                t.fileMtime = info.mtimeSecs;
                t.codec = suffixLowerQ(info.absPath);
            }
            tracks.push_back(std::move(t));
        }
        sortTracks(tracks);
        if (pageEntries) return entryPage(directory, dirsArr, unsupportedArr, tracks);
        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray tracksArr;
        for (int i = start; i < end; ++i) tracksArr.append(serializeTrack(tracks.at(i)));
        return {
            {QStringLiteral("mode"), QStringLiteral("system")},
            {QStringLiteral("directory"), directory},
            {QStringLiteral("parent_directory"), computeParent(directory)},
            {QStringLiteral("root_directories"), QJsonArray{}},
            {QStringLiteral("directories"), dirsArr},
            {QStringLiteral("total_count"), total},
            {QStringLiteral("offset"), start},
            {QStringLiteral("limit"), limit},
            {QStringLiteral("has_more"), end < total},
            {QStringLiteral("tracks"), tracksArr},
            {QStringLiteral("unsupported_files"), unsupportedArr},
        };
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finishLibrary = [this, directory, computeParent, sortTracks, offset, limit, sharedReply, pageEntries, entryPage](
                             LibraryReader::DirectoryRows rows) mutable {
        sortTracks(rows.tracks);
        QJsonArray dirsArr;
        for (const QString &d : rows.directories) {
            dirsArr.append(QJsonObject{
                {QStringLiteral("name"), fileNameQ(d).isEmpty() ? d : fileNameQ(d)},
                {QStringLiteral("path"), d},
            });
        }
        if (pageEntries) {
            if (*sharedReply) (*sharedReply)(entryPage(directory, dirsArr, {}, rows.tracks));
            return;
        }
        const int total = static_cast<int>(rows.tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray tracksArr;
        for (int i = start; i < end; ++i) tracksArr.append(serializeTrack(rows.tracks.at(i)));
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("mode"), QStringLiteral("library")},
                {QStringLiteral("directory"), directory},
                {QStringLiteral("parent_directory"), computeParent(directory)},
                {QStringLiteral("root_directories"), QJsonArray::fromStringList(rows.rootDirectories)},
                {QStringLiteral("directories"), dirsArr},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("tracks"), tracksArr},
                {QStringLiteral("unsupported_files"), QJsonArray{}},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    if (reader->readsLocalCatalogue()) {
        reader->localDirectory(ctx->token(), 1, directory,
            [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Directory listing failed") : res.error.message));
                    return;
                }
                finishLibrary(std::move(*res.value));
            });
        return {};
    }

    reader->read(ctx->token(), 1,
        [directory](LibraryReader::Stores &stores) -> LibraryReader::DirectoryRows {
            LibraryReader::DirectoryRows rows;
            rows.directories = stores.library.localLibraryDirectories(directory);
            if (!directory.isEmpty()) {
                rows.tracks = stores.library.tracksForDirectory(directory);
                if (rows.directories.isEmpty() && rows.tracks.isEmpty()) {
                    rows.rootDirectories = stores.library.localLibraryDirectories({});
                }
            }
            return rows;
        },
        [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Directory listing failed") : res.error.message));
                return;
            }
            finishLibrary(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleFilesImportDirectory(const QJsonObject &args)
{
    const QString dir = args.value(QStringLiteral("directory")).toString().trimmed();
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
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("directory"), cleaned},
        {QStringLiteral("running"), m_core.m_scanService->running()},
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


QJsonObject RuntimeIpcV2::handleSemanticProvider(const QJsonObject &args, bool download)
{
    auto *service = m_core.m_analysisService;
    const QString binary = AppCore::featuresBinary();
    if (!service || binary.isEmpty()) {
        return makeError(QStringLiteral("The audio analysis helper is unavailable"), QStringLiteral("unavailable"));
    }
    if (download) {
        const auto components = args.value(QStringLiteral("components")).toString();
        if ((components != QLatin1String("full") && components != QLatin1String("audio"))
            || !args.value(QStringLiteral("confirmed")).toBool()) {
            return makeError(QStringLiteral("Confirm which semantic model components to download"), QStringLiteral("invalid-request"));
        }
        if (service->modelRunning()) return makeError(QStringLiteral("A model download is already running"), QStringLiteral("busy"));
        m_semanticModelNotice.clear();
        service->downloadSemanticModel(binary, components);
        return {{QStringLiteral("started"), service->modelRunning()}};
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
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    *conn = service->semanticStatusFinished.connectScoped(
        alive,
        [this, alive, conn, send, expected](quint64 serial, QJsonObject result, const QString &error) {
            if (serial != expected) return;
            conn->disconnect();
            if (!alive.alive() || !*send) return;
            if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("semantic-provider-error")));
            result.insert(QStringLiteral("model_running"),
                          m_core.m_analysisService != nullptr && m_core.m_analysisService->modelRunning());
            result.insert(QStringLiteral("model_notice"), m_semanticModelNotice);
            (*send)(result);
        });
    if (!service->requestSemanticStatus(binary, expected)) {
        conn->disconnect();
        if (*send) {
            (*send)(makeError(QStringLiteral("The audio analysis helper is shutting down"),
                              QStringLiteral("unavailable")));
        }
    }
    return {};
}

QJsonObject RuntimeIpcV2::handleAnalysisSemanticConfig(const QJsonObject &args)
{
    if (!m_core.m_analysisService || !m_core.m_state) {
        return makeError(QStringLiteral("Semantic analysis is unavailable"));
    }
    const auto enabled = args.value(QStringLiteral("enabled"));
    const auto providerPath = args.value(QStringLiteral("provider_path"));
    const auto enabledKey = QStringLiteral("analysis.semantic.enabled");
    const auto providerKey = QStringLiteral("analysis.semantic.providerPath");
    if (!enabled.isUndefined() && !enabled.isBool()) {
        return makeError(QStringLiteral("enabled must be a boolean"), QStringLiteral("invalid-request"));
    }
    if (!providerPath.isUndefined() && (!providerPath.isString()
        || (!providerPath.toString().isEmpty() && !pathIsExecutableQ(providerPath.toString())))) {
        return makeError(QStringLiteral("Choose an executable semantic provider"), QStringLiteral("invalid-request"));
    }
    if (!enabled.isUndefined()) m_core.m_state->setSetting(enabledKey,
        enabled.toBool() ? QStringLiteral("true") : QStringLiteral("false"));
    if (!providerPath.isUndefined()) m_core.m_state->setSetting(providerKey, providerPath.toString());
    if (!enabled.isUndefined() || !providerPath.isUndefined()) {
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("semantic_config")});
    }
    return {
        {QStringLiteral("enabled"), m_core.m_state->setting(enabledKey) == QLatin1String("true")},
        {QStringLiteral("provider_path"), m_core.m_state->setting(providerKey)},
        {QStringLiteral("model_running"), m_core.m_analysisService->modelRunning()},
        {QStringLiteral("model_notice"), m_semanticModelNotice},
    };
}

QJsonObject RuntimeIpcV2::handleAnalysisStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Analysis status read failed")
                                                                     : res.error.message));
                return;
            }
            const AnalysisSnapshot &snap = *res.value;
            const AnalysisStatus svc = m_core.m_analysisService != nullptr
                ? m_core.m_analysisService->status()
                : AnalysisStatus{};
            const QString binary = AppCore::featuresBinary();
            const bool available = m_core.m_analysisService != nullptr && !binary.isEmpty();

            QString provider = m_core.m_state != nullptr
                ? m_core.m_state->setting(QStringLiteral("analysis.semantic.providerPath")).trimmed()
                : QString{};
            if (provider.isEmpty() && !snap.fs.embeddingModel.isEmpty()) {
                provider = snap.fs.embeddingModel;
            }
            if (provider.isEmpty() && available) {
                provider = QStringLiteral("dsp");
            }

            const qint64 analyzed = std::max<qint64>(0, snap.fs.ok);
            const qint64 failed = std::max<qint64>(0, snap.fs.failed);
            const qint64 total = std::max<qint64>(snap.totalTracks, analyzed + failed);
            const qint64 pending = std::max<qint64>(0, total - analyzed - failed);

            double progress = 0.0;
            if (svc.running && svc.progress.contains(QStringLiteral("done"))
                && svc.progress.contains(QStringLiteral("total"))) {
                const double pDone = svc.progress.value(QStringLiteral("done")).toDouble(0.0);
                const double pTotal = svc.progress.value(QStringLiteral("total")).toDouble(0.0);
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

            (*sharedReply)({
                {QStringLiteral("running"), svc.running},
                {QStringLiteral("available"), available},
                {QStringLiteral("provider"), provider},
                {QStringLiteral("analyzed_tracks"), analyzed},
                {QStringLiteral("total_tracks"), total},
                {QStringLiteral("pending_tracks"), pending},
                {QStringLiteral("failed_tracks"), failed},
                {QStringLiteral("progress"), std::round(progress * 10000.0) / 10000.0},
                {QStringLiteral("message"), message},
                {QStringLiteral("phase"), svc.phase},
                {QStringLiteral("elapsed_secs"), svc.elapsedSecs},
                {QStringLiteral("embedded_groups"), snap.fs.embeddedGroups},
                {QStringLiteral("embedding_model"), snap.fs.embeddingModel},
                {QStringLiteral("dsp_version"), snap.fs.dspVersion},
                {QStringLiteral("expected_dsp_version"), snap.fs.expectedDspVersion},
                {QStringLiteral("index_maintenance_running"), m_core.featureIndexMaintenanceRunning()},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleAnalysisStart(const QJsonObject &args)
{
    if (m_core.m_analysisService == nullptr) {
        return makeError(QStringLiteral("Analysis service is unavailable"), QStringLiteral("unavailable"));
    }
    if (m_core.m_analysisService->running()) {
        return {
            {QStringLiteral("running"), true},
            {QStringLiteral("started"), false},
            {QStringLiteral("message"), QStringLiteral("Audio analysis is already running.")},
        };
    }
    const QString binary = AppCore::featuresBinary();
    if (binary.isEmpty()) {
        return makeError(QStringLiteral("Audio analysis helper binary (muzaiten) was not found."),
                         QStringLiteral("unavailable"));
    }
    const int power = std::clamp(args.value(QStringLiteral("power")).toInt(0), 0, 2);
    const bool force = args.value(QStringLiteral("force")).toBool(false);
    m_core.m_analysisService->start(binary, power);
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("analysis")});
    return {
        {QStringLiteral("running"), m_core.m_analysisService->running()},
        {QStringLiteral("started"), true},
        {QStringLiteral("force"), force},
        {QStringLiteral("message"), QStringLiteral("Audio analysis started.")},
    };
}

QJsonObject RuntimeIpcV2::handleAnalysisCancel()
{
    if (m_core.m_analysisService == nullptr) {
        return {
            {QStringLiteral("running"), false},
            {QStringLiteral("cancelled"), false},
        };
    }
    const bool wasRunning = m_core.m_analysisService->running();
    if (wasRunning) {
        m_core.m_analysisService->cancel();
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("analysis")});
    }
    return {
        {QStringLiteral("running"), m_core.m_analysisService->running()},
        {QStringLiteral("cancelled"), wasRunning},
    };
}

QJsonObject RuntimeIpcV2::handleSemanticSearchStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Semantic search status read failed")
                                                                     : res.error.message));
                return;
            }
            const SemanticSnap &snap = *res.value;
            const bool binaryAvailable = !AppCore::featuresBinary().isEmpty();
            const QString providerPath = m_core.m_state != nullptr
                ? m_core.m_state->setting(QStringLiteral("analysis.semantic.providerPath")).trimmed()
                : QString{};
            const QString model = !snap.gen.model.isEmpty() ? snap.gen.model : snap.fs.embeddingModel;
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

            (*sharedReply)({
                {QStringLiteral("available"), available},
                {QStringLiteral("ready"), ready},
                {QStringLiteral("indexed_tracks"), snap.fs.embeddedGroups},
                {QStringLiteral("total_tracks"), snap.totalTracks},
                {QStringLiteral("model"), model},
                {QStringLiteral("message"), message},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleSemanticSearchQuery(const QJsonObject &args)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("semantic-search-query requires a non-empty \"query\""),
                         QStringLiteral("invalid-request"));
    }
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 0, 0, kMaxCollectionLimit);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                const QString msg = preRes.error.message.isEmpty()
                    ? QStringLiteral("Semantic search read failed")
                    : preRes.error.message;
                (*sharedReply)({
                    {QStringLiteral("error"), msg},
                    {QStringLiteral("code"), QStringLiteral("unavailable")},
                    {QStringLiteral("message"), msg},
                });
                return;
            }
            if (!preRes.value->ready) {
                const QString msg = preRes.value->reason;
                (*sharedReply)({
                    {QStringLiteral("error"), msg},
                    {QStringLiteral("code"), QStringLiteral("unavailable")},
                    {QStringLiteral("message"), msg},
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
                QVector<float> queryVec;
                QueryVectorCache::Identity cacheId;
                cacheId.capability = gen.capability;
                cacheId.model = gen.model;
                cacheId.checkpointSha256 = gen.checkpointSha256;
                cacheId.featureRevision = gen.featureRevision;
                cacheId.vectorDimension = gen.vectorDimension;

                QueryVectorCache cache(QueryVectorCache::defaultPath());
                if (cache.isOpen() && cacheId.valid()) {
                    queryVec = cache.lookup(cacheId, query);
                }

                QString embedErr;
                if (queryVec.isEmpty()) {
                    const auto emb = QueryEmbedding::viaFeatures(query, settingsFile, featuresPath, 15000);
                    if (!emb.ok()) {
                        embedErr = emb.error.isEmpty()
                            ? QStringLiteral("Semantic query embedding provider is unavailable.")
                            : emb.error;
                    } else {
                        queryVec = emb.vector;
                        if (cache.isOpen() && cacheId.valid()) {
                            cache.store(cacheId, query, queryVec);
                        }
                    }
                }

                muzaiten::native::postGuarded(
                    *ownerLoop, alive,
                    [this, alive, query, limit, queryVec = std::move(queryVec), embedErr, sharedReply]() mutable {
                        if (!alive.alive() || !*sharedReply) return;
                        if (!embedErr.isEmpty() || queryVec.isEmpty()) {
                            const QString msg = embedErr.isEmpty()
                                ? QStringLiteral("Semantic query embedding provider is unavailable.")
                                : embedErr;
                            (*sharedReply)({
                                {QStringLiteral("error"), msg},
                                {QStringLiteral("code"), QStringLiteral("unavailable")},
                                {QStringLiteral("message"), msg},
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
                                QVector<FeatureStore::SemanticRankMatch> matches =
                                    stores.features.rankSemantic(queryVec, rankLimit);
                                if (matches.isEmpty()) {
                                    // Fallback brute-force cosine similarity across all embedded groups.
                                    const QVector<qint64> groupIds = stores.features.contentGroupIds(1);
                                    QList<qint64> groupList(groupIds.cbegin(), groupIds.cend());
                                    const QHash<qint64, QVector<float>> embs = stores.features.embeddingsForGroups(groupList);
                                    for (auto it = embs.cbegin(); it != embs.cend(); ++it) {
                                        const double sim = cosineSimilarity(queryVec, it.value());
                                        if (std::isfinite(sim)) {
                                            matches.push_back({it.key(), sim});
                                        }
                                    }
                                    std::sort(matches.begin(), matches.end(),
                                              [](const auto &a, const auto &b) { return a.score > b.score; });
                                    if (matches.size() > rankLimit) matches.resize(rankLimit);
                                }

                                QHash<QString, Track> coreTracksByPath;
                                if (stores.selectedCatalogue != nullptr) {
                                    const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                                    if (core) {
                                        if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                                            for (const auto &f : *files) {
                                                coreTracksByPath.insert(f.track.path, f.track);
                                            }
                                        }
                                    }
                                }

                                QVector<RankedTrack> results;
                                results.reserve(matches.size());
                                for (const auto &m : matches) {
                                    const QStringList paths = stores.features.pathsInGroup(m.groupId);
                                    if (paths.isEmpty()) continue;
                                    Track resolved;
                                    if (stores.selectedCatalogue != nullptr) {
                                        for (const QString &p : paths) {
                                            auto it = coreTracksByPath.constFind(p);
                                            if (it != coreTracksByPath.cend()) {
                                                resolved = it.value();
                                                break;
                                            }
                                        }
                                    } else {
                                        const QVector<Track> candidates = stores.library.tracksForPaths(paths);
                                        for (const Track &t : candidates) {
                                            if (!t.path.isEmpty()) {
                                                resolved = t;
                                                break;
                                            }
                                        }
                                    }
                                    if (!resolved.path.isEmpty()) {
                                        results.push_back({m.score, m.groupId, std::move(resolved)});
                                    }
                                }
                                return results;
                            },
                            [this, alive, rankCtx, query, limit, sharedReply](Async::Result<QVector<RankedTrack>> rankRes) mutable {
                                if (!alive.alive() || !*sharedReply) return;
                                if (!rankRes.ok() || !rankRes.value) {
                                    (*sharedReply)(makeError(rankRes.error.message.isEmpty()
                                                                 ? QStringLiteral("Semantic search ranking failed")
                                                                 : rankRes.error.message));
                                    return;
                                }
                                QJsonArray arr;
                                for (const RankedTrack &item : *rankRes.value) {
                                    arr.append(QJsonObject{
                                        {QStringLiteral("score"), std::round(item.score * 10000.0) / 10000.0},
                                        {QStringLiteral("group_id"), item.groupId},
                                        {QStringLiteral("track"), serializeTrack(item.track)},
                                    });
                                }
                                (*sharedReply)({
                                    {QStringLiteral("query"), query},
                                    {QStringLiteral("limit"), limit},
                                    {QStringLiteral("total_count"), static_cast<int>(arr.size())},
                                    {QStringLiteral("results"), arr},
                                });
                            });
                    });
            });
        });
    return {};
}

// ============================================================================
// 12. Checkpoints, Recovery Folder, Legacy Adoption
// ============================================================================

void RuntimeIpcV2::replyWithCheckpointsList(const QString &folderOverride, IpcServer::Reply reply)
{
    QJsonObject recoveryStatus;
    QString folder = folderOverride.trimmed();
    if (m_core.m_recoveryFolder != nullptr) {
        recoveryStatus = m_core.m_recoveryFolder->status();
        if (folder.isEmpty()) {
            folder = recoveryStatus.value(QStringLiteral("folder")).toString();
        }
    }
    if (folder.isEmpty() && m_core.m_database != nullptr) {
        folder = m_core.m_database->setting(QStringLiteral("recovery.folder")).trimmed();
    }

    if (folder.isEmpty() || !pathIsDirQ(folder)) {
        QJsonObject out{
            {QStringLiteral("recovery_folder"), folder},
            {QStringLiteral("checkpoints"), QJsonArray{}},
        };
        if (!recoveryStatus.isEmpty()) out.insert(QStringLiteral("recovery_status"), recoveryStatus);
        if (!folder.isEmpty()) {
            out.insert(QStringLiteral("message"), QStringLiteral("Recovery folder is unavailable or is not a directory."));
        }
        reply(out);
        return;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    muzaiten::native::ThreadPool::global().submitDetached(
        [ownerLoop, alive, folder, recoveryStatus, sharedReply]() mutable {
        QJsonArray checkpointsArr;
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

                    checkpointsArr.append(QJsonObject{
                        {QStringLiteral("id"), id},
                        {QStringLiteral("label"), label},
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("created_at"), createdAt},
                        {QStringLiteral("path"), folder},
                        {QStringLiteral("track_count"), 0},
                        {QStringLiteral("playlist_count"), 0},
                        {QStringLiteral("size_bytes"), dirSize},
                        {QStringLiteral("generation"), generation},
                        {QStringLiteral("digest"), digestHex},
                        {QStringLiteral("segment_count"), static_cast<int>(point.manifest.segments.size())},
                        {QStringLiteral("lineage"), QJsonObject{
                            {QStringLiteral("installation"), installation},
                            {QStringLiteral("core_origin"), coreOrigin},
                            {QStringLiteral("history_origin"), historyOrigin},
                        }},
                    });
                }
            }
        }

        muzaiten::native::postGuarded(
            *ownerLoop, alive,
            [folder, recoveryStatus, checkpointsArr = std::move(checkpointsArr), discoveryError, sharedReply]() mutable {
                if (!*sharedReply) return;
                QJsonObject out{
                    {QStringLiteral("recovery_folder"), folder},
                    {QStringLiteral("checkpoints"), checkpointsArr},
                };
                if (!recoveryStatus.isEmpty()) out.insert(QStringLiteral("recovery_status"), recoveryStatus);
                if (!discoveryError.isEmpty()) out.insert(QStringLiteral("message"), discoveryError);
                (*sharedReply)(out);
            });
    });
}

QJsonObject RuntimeIpcV2::handleCheckpointsList(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const QString overridePath = args.value(QStringLiteral("path")).toString().trimmed();
    replyWithCheckpointsList(overridePath, std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleCheckpointRestore(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    QString folder = args.value(QStringLiteral("path")).toString().trimmed();
    const QString destination = args.value(QStringLiteral("destination")).toString().trimmed();
    const bool acceptPrefix = args.value(QStringLiteral("accept_prefix")).toBool(false);

    if (folder.isEmpty() && m_core.m_recoveryFolder != nullptr) {
        folder = m_core.m_recoveryFolder->status().value(QStringLiteral("folder")).toString();
    }
    if (folder.isEmpty() && m_core.m_database != nullptr) {
        folder = m_core.m_database->setting(QStringLiteral("recovery.folder")).trimmed();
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
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
        QJsonObject out;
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
                        out = {
                            {QStringLiteral("restored"), true},
                            {QStringLiteral("verified"), true},
                            {QStringLiteral("id"), id},
                            {QStringLiteral("destination"), destination},
                            {QStringLiteral("operation"), QString::fromStdString(restored->operation)},
                            {QStringLiteral("message"), QStringLiteral("Checkpoint restored to destination directory.")},
                        };
                    }
                } else {
                    out = {
                        {QStringLiteral("restored"), false},
                        {QStringLiteral("verified"), true},
                        {QStringLiteral("requires_offline_restore"), true},
                        {QStringLiteral("id"), id},
                        {QStringLiteral("path"), folder},
                        {QStringLiteral("message"),
                         QStringLiteral("Checkpoint verified. In-place restore requires stopping the active runtime or supplying a separate \"destination\" directory.")},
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
    return {};
}

QJsonObject RuntimeIpcV2::handleRecoveryFolderSet(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    const bool decline = args.value(QStringLiteral("decline")).toBool(false);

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
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return {
                {QStringLiteral("recovery_folder"), m_core.m_recoveryFolder->status().value(QStringLiteral("folder")).toString()},
                {QStringLiteral("checkpoints"), QJsonArray{}},
            };
        }
        replyWithCheckpointsList({}, std::move(reply));
        return {};
    }

    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"));
    }
    if (decline || path.isEmpty()) {
        m_core.m_database->removeSetting(QStringLiteral("recovery.folder"));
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
        if (!m_core.m_database->setSetting(QStringLiteral("recovery.folder"), cleaned)) {
            return makeError(m_core.m_database->lastError());
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("recovery_folder")});
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return {
            {QStringLiteral("recovery_folder"), m_core.m_database->setting(QStringLiteral("recovery.folder"))},
            {QStringLiteral("checkpoints"), QJsonArray{}},
        };
    }
    replyWithCheckpointsList({}, std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleLegacyAdoptionStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const AppPaths::Profile profile = m_core.m_stores.profile();
    const QString legacyLibPath = joinPathQ(profile.data, QStringLiteral("library.sqlite"));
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

            (*sharedReply)({
                {QStringLiteral("legacy_detected"), legacyDetected},
                {QStringLiteral("legacy_path"), legacyDetected ? legacyLibPath : QString{}},
                {QStringLiteral("adopted"), adopted},
                {QStringLiteral("legacy_bridge"), legacyBridge},
                {QStringLiteral("interrupted"), interrupted},
                {QStringLiteral("reconciliation_idle"), reconcileIdle},
                {QStringLiteral("track_count"), tracks},
                {QStringLiteral("playlist_count"), playlists},
                {QStringLiteral("message"), message},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLegacyAdoptionRun(const QJsonObject &args)
{
    const QString requestedPath = args.value(QStringLiteral("path")).toString().trimmed();
    const bool adoptRatings = args.value(QStringLiteral("adopt_ratings")).toBool(true);
    const bool adoptPlaylists = args.value(QStringLiteral("adopt_playlists")).toBool(true);

    if (!requestedPath.isEmpty() && !pathExistsQ(requestedPath)) {
        return makeError(QStringLiteral("Requested legacy library path does not exist"), QStringLiteral("not-found"));
    }

    if (m_core.m_selectedHistory) {
        if (m_core.m_stores.legacyBridge()) {
            m_core.scheduleLegacyIdentityReconciliation();
            return {
                {QStringLiteral("adopted"), true},
                {QStringLiteral("reconciliation_scheduled"), true},
                {QStringLiteral("adopt_ratings"), adoptRatings},
                {QStringLiteral("adopt_playlists"), adoptPlaylists},
                {QStringLiteral("message"),
                 QStringLiteral("Legacy library is already adopted; identity reconciliation has been scheduled.")},
            };
        }
        return {
            {QStringLiteral("adopted"), true},
            {QStringLiteral("reconciliation_scheduled"), false},
            {QStringLiteral("adopt_ratings"), adoptRatings},
            {QStringLiteral("adopt_playlists"), adoptPlaylists},
            {QStringLiteral("message"), QStringLiteral("Core store is already active.")},
        };
    }

    const QString legacyLibPath = !requestedPath.isEmpty()
        ? requestedPath
        : joinPathQ(m_core.m_stores.profile().data, QStringLiteral("library.sqlite"));
    return {
        {QStringLiteral("adopted"), false},
        {QStringLiteral("requires_offline_adoption"), true},
        {QStringLiteral("legacy_path"), pathExistsQ(legacyLibPath) ? legacyLibPath : QString{}},
        {QStringLiteral("adopt_ratings"), adoptRatings},
        {QStringLiteral("adopt_playlists"), adoptPlaylists},
        {QStringLiteral("message"),
         QStringLiteral("Close the player and runtime. Inspect the same profile offline with muzaiten legacy-bridge inspect.")},
    };
}

QJsonObject RuntimeIpcV2::handleUiLegacySettingsExport()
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

    QJsonObject settings;
    if (m_core.m_state != nullptr) {
        for (const QString &key : kExportKeys) {
            const QString val = m_core.m_state->setting(key);
            if (!val.isEmpty()) {
                settings.insert(key, val);
            }
        }
    }

    return {
        {QStringLiteral("read_only"), true},
        {QStringLiteral("key_count"), static_cast<int>(settings.size())},
        {QStringLiteral("settings"), settings},
    };
}
