#include "runtime/RuntimeIpcV2Internal.h"

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

namespace {

using muzaiten::runtime_ipc_detail::absoluteFilePathQ;
using muzaiten::runtime_ipc_detail::absoluteParentDirQ;
using muzaiten::runtime_ipc_detail::canonicalFilePathQ;
using muzaiten::runtime_ipc_detail::cleanPathQ;
using muzaiten::runtime_ipc_detail::completeBaseNameQ;
using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::fileNameQ;
using muzaiten::runtime_ipc_detail::joinPathQ;
using muzaiten::runtime_ipc_detail::kDefaultListLimit;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mintUuidString;
using muzaiten::runtime_ipc_detail::parseCanonicalUuid;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::pathExistsQ;
using muzaiten::runtime_ipc_detail::pathFileSizeQ;
using muzaiten::runtime_ipc_detail::pathIsDirQ;
using muzaiten::runtime_ipc_detail::pathIsFileQ;
using muzaiten::runtime_ipc_detail::pathIsReadableQ;
using muzaiten::runtime_ipc_detail::sha256HexQ;
using muzaiten::runtime_ipc_detail::suffixLowerQ;
using muzaiten::runtime_ipc_detail::toFsPath;

QString resolvePlaylistEntryPath(const QString &rawPath, const QString &baseDir)
{
    QString p = rawPath.trimmed();
    if (p.isEmpty()) return {};
    if (p.startsWith(QLatin1String("file://"), Qt::CaseInsensitive)) {
        if (const auto local = muzaiten::native::localPathFromFileUrl(p.toUtf8().toStdString());
            local && !local->empty()) {
            p = QString::fromUtf8(local->data(), static_cast<qsizetype>(local->size()));
        }
    }
    if (p.contains(QLatin1String("://"))) {
        return p;
    }
    if (p.startsWith(u'/')) {
        return cleanPathQ(p);
    }
    return cleanPathQ(joinPathQ(baseDir, p));
}

std::vector<PlaylistImport::ImportEntry> parsePlsFile(const QString &filePath, QString *errorOut)
{
    const auto textOpt = muzaiten::native::readFileText(toFsPath(filePath));
    if (!textOpt) {
        if (errorOut) *errorOut = QStringLiteral("Could not open playlist file: %1").arg(filePath);
        return {};
    }
    QMap<int, QString> files;
    QMap<int, QString> titles;
    QMap<int, qint64> lengths;
    const QString content = QString::fromUtf8(textOpt->data(), static_cast<qsizetype>(textOpt->size()));
    for (const QString &rawLine : content.split(u'\n')) {
        const QString line = rawLine.trimmed();
        const qsizetype eq = line.indexOf(u'=');
        if (eq <= 0) continue;
        const QString key = line.left(eq);
        const QString val = line.mid(eq + 1).trimmed();
        QString kind;
        qsizetype digitsStart = 0;
        if (key.startsWith(QLatin1String("file"), Qt::CaseInsensitive)) {
            kind = QStringLiteral("file");
            digitsStart = 4;
        } else if (key.startsWith(QLatin1String("title"), Qt::CaseInsensitive)) {
            kind = QStringLiteral("title");
            digitsStart = 5;
        } else if (key.startsWith(QLatin1String("length"), Qt::CaseInsensitive)) {
            kind = QStringLiteral("length");
            digitsStart = 6;
        } else {
            continue;
        }
        if (digitsStart >= key.size()) continue;
        bool allDigits = true;
        for (qsizetype i = digitsStart; i < key.size(); ++i) {
            if (!key.at(i).isDigit()) {
                allDigits = false;
                break;
            }
        }
        if (!allDigits) continue;
        const int idx = key.mid(digitsStart).toInt();
        if (idx <= 0) continue;
        if (kind == QLatin1String("file")) files.insert(idx, val);
        else if (kind == QLatin1String("title")) titles.insert(idx, val);
        else if (kind == QLatin1String("length")) lengths.insert(idx, val.toLongLong());
    }
    std::vector<PlaylistImport::ImportEntry> entries;
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        const int idx = it.key();
        const QString titleText = titles.value(idx);
        PlaylistImport::ImportEntry entry = !titleText.isEmpty()
            ? PlaylistImport::parseLine(titleText.toStdString())
            : PlaylistImport::parseLine(completeBaseNameQ(it.value()).toStdString());
        entry.directPath = it.value().toStdString();
        if (entry.rawLine.empty()) entry.rawLine = it.value().toStdString();
        const qint64 secs = lengths.value(idx, 0);
        if (secs > 0) entry.durationMs = secs * 1000;
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<PlaylistImport::ImportEntry> parseXspfFile(const QString &filePath, QString *playlistTitleOut,
                                                       QString *errorOut)
{
    const auto bytesOpt = muzaiten::native::readFileText(toFsPath(filePath));
    if (!bytesOpt) {
        if (errorOut) *errorOut = QStringLiteral("Could not open playlist file: %1").arg(filePath);
        return {};
    }
    muzaiten::native::XmlReader xml(*bytesOpt);
    auto readTextQ = [&xml]() {
        const std::string text = xml.readElementText(true);
        return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size())).trimmed();
    };
    std::vector<PlaylistImport::ImportEntry> entries;
    bool inTrackList = false;
    bool inTrack = false;
    PlaylistImport::ImportEntry current;
    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == muzaiten::native::XmlReader::Token::StartElement) {
            const std::string name = muzaiten::native::toLowerAscii(xml.name());
            if (name == "tracklist") {
                inTrackList = true;
            } else if (inTrackList && name == "track") {
                inTrack = true;
                current = {};
            } else if (!inTrackList && !inTrack && name == "title") {
                const QString title = readTextQ();
                if (playlistTitleOut && playlistTitleOut->isEmpty()) *playlistTitleOut = title;
            } else if (inTrack) {
                if (name == "location") current.directPath = readTextQ().toStdString();
                else if (name == "title") current.title = readTextQ().toStdString();
                else if (name == "creator") current.artist = readTextQ().toStdString();
                else if (name == "album") current.album = readTextQ().toStdString();
                else if (name == "annotation") current.comment = readTextQ().toStdString();
                else if (name == "duration") {
                    const qint64 ms = readTextQ().toLongLong();
                    if (ms > 0) current.durationMs = ms;
                }
            }
        } else if (token == muzaiten::native::XmlReader::Token::EndElement) {
            const std::string name = muzaiten::native::toLowerAscii(xml.name());
            if (name == "track" && inTrack) {
                inTrack = false;
                if (!current.directPath.empty() || !current.title.empty()) {
                    if (current.title.empty() && !current.directPath.empty()) {
                        const auto guessed = PlaylistImport::parseLine(
                            completeBaseNameQ(QString::fromStdString(current.directPath)).toStdString());
                        current.title = guessed.title;
                        if (current.artist.empty()) current.artist = guessed.artist;
                    }
                    if (current.rawLine.empty()) {
                        current.rawLine = !current.directPath.empty() ? current.directPath : current.title;
                    }
                    entries.push_back(std::move(current));
                }
            } else if (name == "tracklist") {
                inTrackList = false;
            }
        }
    }
    if (xml.hasError() && errorOut) {
        *errorOut = QStringLiteral("Invalid XSPF playlist XML: %1").arg(QString::fromStdString(xml.errorString()));
        return {};
    }
    return entries;
}

QString playlistItemStatusName(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched: return QStringLiteral("matched");
    case PlaylistItemStatus::Missing: return QStringLiteral("missing");
    case PlaylistItemStatus::Pending: return QStringLiteral("pending");
    case PlaylistItemStatus::MultiMatch: return QStringLiteral("multi_match");
    case PlaylistItemStatus::Approximate: return QStringLiteral("approximate");
    }
    return QStringLiteral("matched");
}

Json playlistSummaryToJson(const Playlist &pl, qint64 totalDurationMs, bool isCore)
{
    Json obj{
        {"id", pl.id},
        {"name", pl.name},
        {"comment", pl.comment},
        {"track_count", pl.itemCount},
        {"total_duration_ms", totalDurationMs},
        {"created_at", pl.createdAt},
        {"updated_at", pl.updatedAt},
        {"is_core", isCore},
    };
    if (!pl.coreId.empty()) obj["core_id"] = pl.coreId;
    return obj;
}

PlaylistItem playlistItemFromTrack(const Track &track)
{
    PlaylistItem item;
    item.trackPath = track.path;
    item.titleSnapshot = track.title.empty() ? track.filename : track.title;
    item.artistSnapshot = track.artistName;
    item.albumSnapshot = track.albumTitle;
    item.durationMs = track.durationMs;
    item.status = PlaylistItemStatus::Matched;
    item.localFile = track.localFile;
    item.localCatalogue = track.localCatalogue;
    item.extensionListing = track.extensionListing;
    if (track.localCatalogue) {
        item.recordingId = track.localCatalogue->recording;
    }
    if (track.localFile) {
        item.boundSourceId = track.localFile->id;
    } else if (!track.extensionListingId.empty()) {
        item.boundSourceId = track.extensionListingId;
    }
    if (!track.localFile && !track.isPublicExtensionListing() && !track.extensionConnectionId.empty()) {
        item.connectionId = track.extensionConnectionId;
    }
    return item;
}

Json playlistCandidates(const std::vector<std::string> &paths, const QHash<QString, Search::SearchRecord> &records = {})
{
    Json candidates = Json::array();
    for (const std::string &pathStd : paths) {
        const QString path = QString::fromStdString(pathStd);
        Json candidate{{"path", pathStd}};
        if (const auto it = records.constFind(path); it != records.cend()) {
            candidate["title"] = it->title;
            candidate["artist"] = it->artistName;
            candidate["album"] = it->albumTitle;
            candidate["label"] = it->artistName.empty()
                ? it->title : (it->artistName + " - " + it->title);
        } else {
            candidate["label"] = jsonqt::jstr(fileNameQ(path));
        }
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

Json playlistTrackJson(const PlaylistItem &item, const Json &track)
{
    QString kind;
    switch (item.routeIssue.kind) {
    case ListingRouteFailure::Kind::None: break;
    case ListingRouteFailure::Kind::Ambiguous: kind = QStringLiteral("ambiguous"); break;
    case ListingRouteFailure::Kind::ExtensionDisabled: kind = QStringLiteral("extension_disabled"); break;
    case ListingRouteFailure::Kind::AccountNotSignedIn: kind = QStringLiteral("account_not_signed_in"); break;
    case ListingRouteFailure::Kind::ChooseAccount: kind = QStringLiteral("choose_account"); break;
    case ListingRouteFailure::Kind::NoProvider: kind = QStringLiteral("no_provider"); break;
    }
    Json route = Json::object();
    if (!kind.isEmpty())
        route = Json{{"kind", jsonqt::jstr(kind)}, {"message", item.routeIssue.message}};
    Json trackObj = track.is_object() ? track : Json::object();
    if (!item.recordingId.empty() && jsonqt::qstr(trackObj, "recording_id").isEmpty()) {
        trackObj["recording_id"] = item.recordingId;
    }
    const std::string releaseId = item.localCatalogue ? item.localCatalogue->release : std::string{};
    if (!releaseId.empty() && jsonqt::qstr(trackObj, "release_id").isEmpty()) {
        trackObj["release_id"] = releaseId;
    }
    Json out{
        {"item_id", item.id},
        {"occurrence_id", item.occurrenceId},
        {"ordinal", item.ordinal},
        {"added_at", item.addedAt},
        {"status", jsonqt::jstr(playlistItemStatusName(item.status))},
        {"source_text", item.sourceText},
        {"comment", item.comment},
        {"recording_id", item.recordingId},
        {"candidates", playlistCandidates(item.candidatePaths)},
        {"route_issue", std::move(route)},
        {"track", std::move(trackObj)},
    };
    if (!releaseId.empty()) out["release_id"] = releaseId;
    return out;
}

muzaiten::domain::PlaylistOccurrenceInput reviewedPlaylistInput(const PlaylistItem &item, bool replace = false)
{
    auto input = LocalCatalogue::playlistInput(item, replace, false);
    auto &meta = *input.privateMetadata;
    meta.reviewStatus = playlistItemStatusName(item.status).toStdString();
    meta.candidatePaths.emplace();
    for (const auto &path : item.candidatePaths)
        meta.candidatePaths->push_back(path);
    return input;
}

void assignPlaylistMatch(PlaylistItem &item, const Track &track, PlaylistItemStatus status)
{
    const auto match = playlistItemFromTrack(track);
    item.trackPath = match.trackPath;
    if (!track.path.empty()) {
        item.titleSnapshot = match.titleSnapshot;
        item.artistSnapshot = match.artistSnapshot;
        item.albumSnapshot = match.albumSnapshot;
        item.durationMs = match.durationMs;
    }
    item.recordingId = match.recordingId;
    item.boundSourceId = match.boundSourceId;
    item.localFile = match.localFile;
    item.localCatalogue = match.localCatalogue;
    item.extensionListing = match.extensionListing;
    item.status = status;
}

// Core owns distinct occurrences in the queue and playlist. Pair them before
// player admission so filtering an unavailable row cannot shift later links.
QueueSession::PlaylistLinks projectPlaylistRows(QVector<Track> &tracks,
                                                const QueueSession::PlaylistLinks &links = {},
                                                const QVector<Track> &live = {})
{
    QHash<QString, QString> queueByPlaylist;
    for (auto it = links.cbegin(); it != links.cend(); ++it)
        queueByPlaylist.insert(it.value(), it.key());
    QHash<QString, const Track *> byId;
    for (const auto &row : live) byId.insert(QString::fromStdString(row.queueOccurrenceId), &row);

    QueueSession::PlaylistLinks projected;
    for (Track &row : tracks) {
        const QString playlistId = QString::fromStdString(row.queueOccurrenceId);
        QString queueId = queueByPlaylist.take(playlistId);
        const auto *prior = byId.value(queueId);
        if (queueId.isEmpty() || (prior && (prior->path != row.path
                || queuePlaylistCanonicalKey(*prior) != queuePlaylistCanonicalKey(row)
                || prior->localFile != row.localFile || prior->extensionConnectionId != row.extensionConnectionId))) {
            queueId = QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format());
        }
        row.queueOccurrenceId = queueId.toStdString();
        if (!playlistId.isEmpty()) projected.insert(queueId, playlistId);
    }
    return projected;
}

Json diffTrackSummaryJson(const Track &track, const QString &op = {})
{
    const QString path = QString::fromStdString(TrackJson::publicPath(track.path));
    const QString title = track.title.empty() && !path.isEmpty()
        ? (track.filename.empty() ? completeBaseNameQ(path) : QString::fromStdString(track.filename))
        : QString::fromStdString(track.title);
    const std::string &artist = track.artistName.empty() ? track.albumArtistName : track.artistName;
    Json obj{
        {"title", jsonqt::jstr(title)},
        {"artist", artist},
        {"album", track.albumTitle},
        {"path", jsonqt::jstr(path)},
    };
    if (!op.isEmpty()) {
        obj["op"] = jsonqt::jstr(op);
    }
    return obj;
}

Json buildQueuePlaylistDiffReply(qint64 playlistId, const QString &coreId, const QString &playlistName,
                                 const QVector<Track> &liveQueue,
                                 const QueuePlaylistDiffResult &diff)
{
    const auto &liveToBase = diff.liveToBase;

    QHash<int, const QueuePlaylistDiffHunk *> removedByBase;
    QHash<int, const QueuePlaylistDiffHunk *> movedByLive;
    QHash<int, const QueuePlaylistDiffHunk *> addedByLive;
    QVector<int> removedBases;
    Json addedArr = Json::array();
    Json removedArr = Json::array();

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            removedByBase.insert(hunk.baseIndex, &hunk);
            removedBases.push_back(hunk.baseIndex);
            removedArr.push_back(diffTrackSummaryJson(hunk.track));
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            movedByLive.insert(hunk.liveIndex, &hunk);
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            addedByLive.insert(hunk.liveIndex, &hunk);
            addedArr.push_back(diffTrackSummaryJson(hunk.track));
            break;
        }
    }
    std::sort(removedBases.begin(), removedBases.end());

    const auto entryFor = [](const QueuePlaylistDiffHunk &hunk, const QString &kind) {
        Json json = diffTrackSummaryJson(hunk.track, kind);
        json["hunk_id"] = hunk.id;
        json["old_index"] = hunk.baseIndex;
        json["new_index"] = hunk.liveIndex;
        json["ephemeral"] = hunk.ephemeralDetour;
        return json;
    };
    Json entriesArr = Json::array();
    int nextRemovedPos = 0;
    for (int j = 0; j < static_cast<int>(liveQueue.size()); ++j) {
        if (const auto *added = addedByLive.value(j, nullptr)) {
            entriesArr.push_back(entryFor(*added, QStringLiteral("add")));
        } else if (const auto *moved = movedByLive.value(j, nullptr)) {
            entriesArr.push_back(entryFor(*moved, QStringLiteral("move")));
        } else if (liveToBase.at(j) >= 0) {
            const int baseIdx = liveToBase.at(j);
            while (nextRemovedPos < removedBases.size() && removedBases.at(nextRemovedPos) < baseIdx) {
                const int remBase = removedBases.at(nextRemovedPos++);
                if (const auto *rem = removedByBase.value(remBase, nullptr)) {
                    entriesArr.push_back(entryFor(*rem, QStringLiteral("remove")));
                }
            }
            entriesArr.push_back(diffTrackSummaryJson(liveQueue.at(j), QStringLiteral("keep")));
        }
    }
    while (nextRemovedPos < removedBases.size()) {
        const int remBase = removedBases.at(nextRemovedPos++);
        if (const auto *rem = removedByBase.value(remBase, nullptr)) {
            entriesArr.push_back(entryFor(*rem, QStringLiteral("remove")));
        }
    }

    const bool hasDiff = diff.hasSubstantiveChanges();
    const QString summary = hasDiff ? QString::fromStdString(diff.compactSummary()) : QStringLiteral("In sync");

    Json out{
        {"playlist_id", playlistId},
        {"playlist_name", jsonqt::jstr(playlistName)},
        {"has_diff", hasDiff},
        {"added_count", diff.addedCount},
        {"removed_count", diff.removedCount},
        {"moved_count", diff.movedCount},
        {"ephemeral_count", diff.ephemeralCount},
        {"reordered", diff.movedCount > 0},
        {"summary", jsonqt::jstr(summary)},
        {"added", std::move(addedArr)},
        {"removed", std::move(removedArr)},
        {"entries", std::move(entriesArr)},
    };
    if (!coreId.isEmpty()) {
        out["core_id"] = jsonqt::jstr(coreId);
    }
    return out;
}

using namespace Qt::StringLiterals;

struct PlaylistAccount {
    QString extension, service, account;
    ExtensionConnectionRef connection;
    QByteArray fingerprint;
    bool operator==(const PlaylistAccount &) const = default;
};

std::optional<PlaylistAccount> playlistAccount(const ExtensionStatus &status, const ServiceRoutingTable &routing)
{
    const auto route = ObservedPlayback::activeProvider(routing, status.id);
    if (!route || !extensionCanInvokeActions(status.state) || !status.granted.contains(u"playlists.write"_s)
        || status.currentFingerprint.isEmpty() || status.currentFingerprint != status.approvedFingerprint)
        return {};
    const auto playlist = status.serviceItemFor(u"playlist");
    for (const auto &readiness : status.readiness) {
        if (readiness.capability == u"playlists.write" && readiness.state != ExtensionReadiness::State::Ready
            && (!readiness.connection || readiness.connection->id == route->activeConnectionId)) return {};
    }
    const auto service = playlist ? QString::fromStdString(playlist->service) : status.primaryService();
    if (service.isEmpty()) return {};
    std::optional<PlaylistAccount> result;
    for (const auto &conn : status.connections) {
        if (conn.ref.id != route->activeConnectionId || conn.retired) continue;
        if (conn.ref.generation <= 0 || result) return {};
        result = PlaylistAccount{status.id, service, QString::fromStdString(route->activeAccountId), conn.ref, status.currentFingerprint};
    }
    return result;
}

std::optional<PlaylistAccount> playlistAccount(ExtensionHost *host, const QString &extension)
{
    const auto routing = host->serviceRouting();
    for (const auto &status : host->extensions())
        if (status.id == extension) return playlistAccount(status, *routing);
    return {};
}

Json playlistDestination(const PlaylistAccount &account, const ExtensionStatus &status)
{
    QString label = status.name;
    for (const auto &conn : status.connections) {
        if (conn.ref == account.connection && !conn.accountLabel.isEmpty())
            label += u" (%1)"_s.arg(conn.accountLabel);
    }
    return Json{{"extension", jsonqt::jstr(account.extension)}, {"connection", jsonqt::jstr(account.connection.id)}, {"label", jsonqt::jstr(label)}};
}

struct PlaylistRead : std::enable_shared_from_this<PlaylistRead> {
    ExtensionHost *host = nullptr;
    muzaiten::native::AliveToken hostAlive;
    PlaylistAccount account;
    QString playlist;
    ExtensionPlaylistDetail full;
    QSet<QString> cursors;
    std::function<void(ExtensionPlaylistDetail, Async::Error)> done;

    void next(const QString &cursor)
    {
        if (!host || !hostAlive.alive() || playlistAccount(host, account.extension) != account || cursors.contains(cursor)
            || cursors.size() >= 500) {
            return done({}, {"stale-precondition", "The account or page sequence changed."});
        }
        cursors.insert(cursor);
        host->readExtensionPlaylist(account.extension, playlist, cursor,
            [self = shared_from_this()](Async::Result<ExtensionPlaylistDetail> reply) {
                if (!reply.ok() || !reply.value) return self->done({}, reply.error);
                self->accept(std::move(*reply.value));
            }, account.connection.id);
    }

    void accept(ExtensionPlaylistDetail page)
    {
        if (page.playlistId != playlist || page.collectionKind != u"finite"
            || (!page.nextCursor.isEmpty() && (page.items.isEmpty() || page.complete))
            || (!full.playlistId.isEmpty() && (page.revision != full.revision || page.title != full.title
                || page.editable != full.editable || page.ordering != full.ordering
                || page.availableOrderings != full.availableOrderings
                || (page.totalCount >= 0 && full.totalCount >= 0 && page.totalCount != full.totalCount)))) {
            return done({}, {"stale-precondition", "Inconsistent playlist pages. Read the playlist again."});
        }
        if (full.playlistId.isEmpty()) full = std::move(page);
        else {
            full.items.append(std::move(page.items));
            full.nextCursor = page.nextCursor;
            full.complete = page.complete;
            if (page.totalCount >= 0) full.totalCount = page.totalCount;
        }
        if (full.items.size() > 50000 || (full.totalCount >= 0 && full.items.size() > full.totalCount))
            return done({}, {"invalid_playlist_detail", "Playlist exceeds the review limit or reported size."});
        if (!full.nextCursor.isEmpty()) return next(full.nextCursor);
        if (!RemotePlaylist::complete(full))
            return done({}, {"incomplete-playlist", "A complete playlist with exact entry keys is required."});
        done(std::move(full), {});
    }
};

void readRemotePlaylist(ExtensionHost *host, const PlaylistAccount &account, const QString &playlist,
                        std::function<void(ExtensionPlaylistDetail, Async::Error)> done)
{
    auto read = std::make_shared<PlaylistRead>();
    read->host = host;
    read->hostAlive = host ? host->aliveToken() : muzaiten::native::AliveToken{};
    read->account = account;
    read->playlist = playlist;
    read->done = std::move(done);
    read->next({});
}


constexpr qsizetype kPlaylistReplyEnvelopeMargin = 4096;

qsizetype playlistReplyByteBudget(qsizetype hardCap) noexcept
{
    const qsizetype safeHardCap = std::max<qsizetype>(1024, hardCap);
    const qsizetype halfCap = safeHardCap / 2;
    if (halfCap > kPlaylistReplyEnvelopeMargin + 1024) {
        return halfCap - kPlaylistReplyEnvelopeMargin;
    }
    return std::max<qsizetype>(1024, safeHardCap - std::min<qsizetype>(kPlaylistReplyEnvelopeMargin, safeHardCap / 4));
}

struct PlaylistPageEnvelope {
    qsizetype byteBudget = 0;
    bool hasRequestId = false;
    Json requestId;
};

PlaylistPageEnvelope capturePlaylistPageEnvelope(const IpcServer *ipc)
{
    const IpcServer::ClientLimits limits = ipc != nullptr ? ipc->limits() : IpcServer::ClientLimits{};
    const qsizetype hardCap = std::min(limits.maxOutboundBytes, limits.maxReadyReplyBytes);
    PlaylistPageEnvelope env;
    env.byteBudget = playlistReplyByteBudget(hardCap);
    if (ipc != nullptr) {
        if (const IpcServer::RequestContext *req = ipc->currentRequest(); req != nullptr) {
            env.hasRequestId = req->hasRequestId;
            env.requestId = req->requestId;
        }
    }
    return env;
}

qsizetype playlistBaseReplyEncodedBytes(Json baseReply, const PlaylistPageEnvelope &env)
{
    baseReply["ok"] = true;
    if (env.hasRequestId) {
        baseReply["request_id"] = env.requestId;
    }
    return static_cast<qsizetype>(muzaiten::native::dumpJsonSafe(baseReply).size()) + 1;
}

template <typename BuildFn>
void fillBoundedPlaylistReplyArray(Json &baseReply, std::string_view arrayKey,
                                   int total, int start, int maxEnd,
                                   const PlaylistPageEnvelope &env, BuildFn &&buildElement)
{
    // Measure exact compact UTF-8 JSON bytes (including JSON escapes and framing)
    // against the active IPC cap while always admitting one entry for progress.
    const std::string key(arrayKey);
    baseReply["has_more"] = false;
    baseReply[key] = Json::array();
    qsizetype usedBytes = playlistBaseReplyEncodedBytes(baseReply, env);

    Json arr = Json::array();
    for (int i = start; i < maxEnd; ++i) {
        Json elem = buildElement(i);
        const qsizetype elemBytes = static_cast<qsizetype>(muzaiten::native::dumpJsonSafe(elem).size());
        const qsizetype delta = elemBytes + (arr.empty() ? 0 : 1);
        if (!arr.empty() && usedBytes + delta > env.byteBudget) {
            break;
        }
        arr.push_back(std::move(elem));
        usedBytes += delta;
    }

    const int actualEnd = start + static_cast<int>(arr.size());
    baseReply["has_more"] = actualEnd < total;
    baseReply[key] = std::move(arr);
}


} // namespace

Json RuntimeIpcV2::handleObservedDiff(const Json &args, const QString &actor)
{
    if (!m_core.m_queueSession) return makeError(QStringLiteral("Queue is unavailable"));
    const Json effective = enrichObservedAddArgs(args);
    return m_core.m_queueSession->observedDiff(ObservedPlaylists(m_core.m_stores.profile()), effective, actor);
}

Json RuntimeIpcV2::handleQueuePlaylistDiff(const Json &args, const QString &actor, bool edit)
{
    qint64 playlistId = jsonqt::int64Field(args, "playlist_id", 0);
    QString coreId = jsonqt::qstr(args, "core_id").trimmed();
    const bool includeEphemeral = jsonqt::boolField(args, "include_ephemeral", false);

    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return Json{
            {"error", "no-linked-playlist"},
            {"code", "no-linked-playlist"},
            {"message", "Queue is not linked to a playlist and no playlist_id was provided"},
        };
    }

    const QVector<Track> liveQueue = m_core.m_player != nullptr
        ? QVector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
        : QVector<Track>{};
    const bool isLinkedTarget = hasLinked
        && ((!coreId.isEmpty() && coreId == m_core.m_queueSession->sourcePlaylistCoreId())
            || (playlistId > 0 && playlistId == m_core.m_queueSession->sourcePlaylistId()));
    const QSet<QString> ephemeralIds = isLinkedTarget
        ? m_core.m_queueSession->ephemeralOccurrenceIds()
        : QSet<QString>{};
    const int playNextBegin = (isLinkedTarget && m_core.m_player != nullptr && m_core.m_player->queueIndex() >= 0)
        ? m_core.m_player->queueIndex() + 1
        : -1;
    const int playNextEnd = (isLinkedTarget && m_core.m_player != nullptr)
        ? m_core.m_player->playNextInsertIndex()
        : -1;

    const quint64 queueRevision = m_core.m_player ? m_core.m_player->queueRevision() : 0;
    const Async::Revision playlistRevision = hasLinked ? m_core.m_queueSession->playlistRevision() : 0;
    const QString action = jsonqt::qstr(args, "action");
    const QString token = jsonqt::qstr(args, "diff_token");
    const Json selected = jsonqt::fieldArray(args, "hunk_ids");
    const QString name = jsonqt::qstr(args, "name").trimmed();
    if (edit && (!isLinkedTarget || token.isEmpty()
        || (action != QLatin1String("apply") && action != QLatin1String("revert") && action != QLatin1String("fork")
            && action != QLatin1String("reset"))
        || ((action == QLatin1String("apply") || action == QLatin1String("revert")) && selected.empty())
        || (action == QLatin1String("fork") && name.isEmpty()))) {
        return makeError(QStringLiteral("Choose a linked playlist diff and a valid action"), QStringLiteral("invalid-request"));
    }
    const bool argsRemote = jsonqt::boolField(args, "remote_options", false);
    const auto complete = [this, liveQueue, ephemeralIds, playNextBegin, playNextEnd, includeEphemeral, argsRemote,
                           queueRevision, playlistRevision, isLinkedTarget, edit, action, token, selected, name, actor]
        (const Playlist &pl, QVector<Track> baseTracks) -> Json {
        Json basis = Json::array({pl.id, jsonqt::jstr(pl.coreId), static_cast<qint64>(queueRevision),
                                  static_cast<qint64>(playlistRevision), includeEphemeral, playNextBegin, playNextEnd});
        for (const auto &track : baseTracks) {
            basis.push_back(Json::array({jsonqt::jstr(track.queueOccurrenceId), jsonqt::jstr(queuePlaylistCanonicalKey(track))}));
        }
        const auto diffToken = sha256HexQ(muzaiten::native::dumpJsonSafe(basis));
        auto *session = m_core.m_queueSession;
        const QString plCoreIdQ = QString::fromStdString(pl.coreId);
        const bool linked = isLinkedTarget && session && plCoreIdQ == session->sourcePlaylistCoreId()
            && (!pl.coreId.empty() || !session->playlistLinks().isEmpty());
        QueueSession::PlaylistLinks links;
        if (linked) links = projectPlaylistRows(baseTracks, session->playlistLinks(), liveQueue);
        const std::vector<Track> baseVec(baseTracks.begin(), baseTracks.end());
        const std::vector<Track> liveVec(liveQueue.begin(), liveQueue.end());
        std::unordered_set<std::string> ephemeralSet;
        for (const QString &eid : ephemeralIds) ephemeralSet.insert(eid.toStdString());
        const auto diff = computeQueuePlaylistDiff(baseVec, liveVec, ephemeralSet, playNextBegin,
                                                  playNextEnd, includeEphemeral, linked);
        if (!edit) {
            Json out = buildQueuePlaylistDiffReply(pl.id, plCoreIdQ, QString::fromStdString(pl.name), liveQueue, diff);
            if (isLinkedTarget) {
                out["diff_token"] = jsonqt::jstr(diffToken);
                if (argsRemote) out["can_push_remote"] = !queueRemoteDestinations(liveQueue).empty();
            }
            return out;
        }
        auto *player = m_core.m_player;
        if (!session || !player || session->sourceKind() != QLatin1String("playlist")
            || (pl.coreId.empty() ? session->sourcePlaylistId() != pl.id : session->sourcePlaylistCoreId() != plCoreIdQ)
            || token != diffToken || queueRevision != player->queueRevision()
            || playlistRevision != session->playlistRevision()) {
            return makeError(QStringLiteral("The queue or backing playlist changed. Reopen the diff."),
                             QStringLiteral("stale-precondition"));
        }
        if (action == QLatin1String("fork")) {
            if (!session->forkQueueAsNewPlaylist(name, liveQueue)) {
                return makeError(QStringLiteral("Could not fork the queue"), QStringLiteral("playlist-error"));
            }
            return Json{{"accepted", true}};
        }
        std::unordered_set<int> hunks;
        QSet<int> valid;
        for (const auto &hunk : diff.hunks) {
            if (includeEphemeral || !hunk.ephemeralDetour) valid.insert(hunk.id);
        }
        for (const auto &id : selected) {
            if (!id.is_number() || !valid.contains(jsonqt::intVal(id, -1))) {
                return makeError(QStringLiteral("A selected change is no longer in the diff"),
                                 QStringLiteral("stale-precondition"));
            }
            hunks.insert(jsonqt::intVal(id));
        }
        if (linked && session->playlistLinks().isEmpty() && !baseTracks.isEmpty() && !liveQueue.isEmpty())
            return makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition"));
        if (action == QLatin1String("apply")) {
            const auto priorLinks = session->playlistLinks();
            if (linked) session->setPlaylistLinks(std::move(links));
            const auto targetVec = applySelectedDiffHunks(baseVec, liveVec, diff, hunks);
            const QVector<Track> target(targetVec.begin(), targetVec.end());
            if (session->applyTracksToBackingPlaylistFenced(target, {queueRevision, playlistRevision})
                != QueueSession::PreconditionStatus::Ok) {
                if (linked) session->setPlaylistLinks(priorLinks);
                return makeError(QStringLiteral("Could not apply the selected queue changes"), QStringLiteral("playlist-error"));
            }
        } else {
            if (linked) session->setPlaylistLinks(std::move(links));
            auto target = action == QLatin1String("reset") ? baseVec : revertSelectedDiffHunks(baseVec, liveVec, diff, hunks);
            const auto current = player->currentOccurrenceId();
            int index = -1;
            if (!current.empty()) {
                for (std::size_t row = 0; row < target.size(); ++row) {
                    if (target.at(row).queueOccurrenceId == current) { index = static_cast<int>(row); break; }
                }
            }
            player->resetQueue(target, index, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor.toStdString(), /*recordUndo=*/true);
            player->prepareNext();
            session->scheduleQueueStateSave();
        }
        return Json{{"applied", true}, {"status", m_core.ipcStatus()}};
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [ctx, playlistId, coreId, complete, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? QStringLiteral("Playlist read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                const std::string coreIdStd = coreId.toStdString();
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreIdStd.empty() && pl.coreId == coreIdStd) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                QVector<Track> baseTracks;
                const auto items = res.value->items.value(found->id);
                baseTracks.reserve(items.size());
                for (const PlaylistItem &it : items) {
                    Track track = res.value->tracks.value(QString::fromStdString(it.occurrenceId));
                    if (track.path.empty()) {
                        track.path = it.trackPath;
                        track.title = it.titleSnapshot;
                        track.artistName = it.artistSnapshot;
                        track.albumTitle = it.albumSnapshot;
                        track.durationMs = it.durationMs;
                    }
                    track.queueOccurrenceId = it.occurrenceId;
                    baseTracks.push_back(std::move(track));
                }
                reply(complete(*found, baseTracks));
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const std::vector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
    std::vector<std::string> paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const std::vector<Track> resolved = m_core.m_database != nullptr ? m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
    QVector<Track> baseTracks;
    baseTracks.reserve(static_cast<qsizetype>(items.size()));
    for (std::size_t i = 0; i < items.size(); ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.empty()) ? resolved.at(i) : Track{};
        if (track.path.empty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
        }
        track.queueOccurrenceId = std::to_string(it.id);
        baseTracks.push_back(std::move(track));
    }
    return complete(pl, baseTracks);
}


struct RuntimeIpcV2::RemoteReview {
    enum class SourceKind { Queue, Observed, CorePlaylist, Standalone };
    SourceKind sourceKind = SourceKind::Queue;
    QString id, reviewToken, queue, playlist, mode;
    QString observedId, corePlaylistId, sourceTitle, sourceFingerprint;
    qint64 legacyPlaylistId = 0;
    bool independent = false;
    bool sourceComplete = true;
    quint64 revision = 0, playlistRevision = 0;
    PlaylistAccount account;
    bool includeRecommendations = false;
    QString desiredTitle, desiredDescription;
    Json explicitItems = Json::array();
    bool hasExplicitItems = false;
    Json preview = Json::object();
    Json basis = Json::object();
    Json projection = Json::object();
    QVector<RemotePlaylist::Row> rows;
    int skipped = 0;
    ExtensionPlaylistDetail before;
    RemotePlaylist::Plan plan;
};

Json RuntimeIpcV2::writableRemoteDestinations() const
{
    Json result = Json::array();
    if (!m_core.m_extensions) return result;
    const auto routing = m_core.m_extensions->serviceRouting();
    for (const auto &status : m_core.m_extensions->extensions()) {
        if (const auto account = playlistAccount(status, *routing)) result.push_back(playlistDestination(*account, status));
    }
    return result;
}

Json RuntimeIpcV2::queueRemoteDestinations(const QVector<Track> &tracks) const
{
    Json result = Json::array();
    if (!m_core.m_extensions) return result;
    const auto routing = m_core.m_extensions->serviceRouting();
    QSet<QString> eligible;
    for (const auto &track : tracks) {
        if (!track.hasServiceSource()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) eligible.insert(QString::fromStdString(route.extensionId));
    }
    for (const auto &status : m_core.m_extensions->extensions()) {
        if (!eligible.contains(status.id)) continue;
        if (const auto account = playlistAccount(status, *routing)) result.push_back(playlistDestination(*account, status));
    }
    return result;
}

Json RuntimeIpcV2::handleQueuePlaylistRemote(const Json &args)
{
    using namespace Qt::StringLiterals;
    using SourceKind = RemoteReview::SourceKind;
    auto *host = m_core.m_extensions;
    auto *session = m_core.m_queueSession;
    auto *player = m_core.m_player;
    if (!host || !session || !player) return makeError(u"Queue is unavailable."_s, u"not-found"_s);
    const QString action = jsonqt::qstr(args, "action", u"destinations"_s);
    const bool commit = action == u"commit";
    const Json stale = makeError(u"The queue, playlist or account changed. Review again."_s, u"stale-precondition"_s);
    const Json invalid = makeError(u"Choose and confirm an editable remote playlist."_s, u"invalid-request"_s);
    if (action != u"destinations" && action != u"list" && action != u"review" && !commit) return invalid;
    if (!m_remoteRequest.expired()) return makeError(u"A playlist request is in progress."_s, u"busy"_s);

    const auto revision = player->queueRevision();
    const auto store = ObservedPlaylists(m_core.m_stores.profile());
    const QString observedId = jsonqt::qstr(args, "observed_id");
    const QString corePlaylistId = jsonqt::hasField(args, "core_playlist_id")
        ? jsonqt::qstr(args, "core_playlist_id").trimmed()
        : jsonqt::qstr(args, "core_id").trimmed();
    const qint64 legacyPlaylistId = jsonqt::int64Field(args, "playlist_id", 0);
    const bool hasCoreParam = jsonqt::hasField(args, "core_playlist_id") || jsonqt::hasField(args, "core_id")
        || jsonqt::hasField(args, "playlist_id");
    const bool hasCoreSource = !corePlaylistId.isEmpty() || legacyPlaylistId > 0;
    const bool hasExplicitItems = jsonqt::hasField(args, "items");
    const bool standaloneFlag = jsonqt::boolField(args, "standalone", false);
    const QString requestedMode = jsonqt::qstr(args, "mode", u"add"_s);

    if (!commit) {
        if (observedId.isEmpty() && (jsonqt::hasField(args, "observed_id") || jsonqt::hasField(args, "diff_token")
            || jsonqt::hasField(args, "hunk_ids"))) return invalid;
        if (hasCoreParam && !hasCoreSource) return invalid;
        if (!observedId.isEmpty() && hasCoreSource) return invalid;
        if (hasExplicitItems && (!jsonqt::fieldValue(args, "items").is_array() || !observedId.isEmpty() || hasCoreSource))
            return invalid;
        if (standaloneFlag && (!observedId.isEmpty() || hasCoreSource)) return invalid;
    }

    const SourceKind sourceKind = !observedId.isEmpty() ? SourceKind::Observed
        : hasCoreSource ? SourceKind::CorePlaylist
        : (hasExplicitItems || standaloneFlag) ? SourceKind::Standalone
        : SourceKind::Queue;

    Json destinations = Json::array();
    QString only;
    Json observedSource = Json::object();
    bool observedIndependent = false;
    if (!commit && sourceKind == SourceKind::Observed) {
        observedSource = store.read(observedId);
        if (!observedSource.is_object() || observedSource.empty() || jsonqt::qstr(observedSource, "collection_kind") != u"finite"_s) return stale;
        observedIndependent = jsonqt::boolField(observedSource, "independent", false);
        only = observedIndependent ? QString{} : jsonqt::qstr(observedSource, "key");
        if (!observedIndependent && only.isEmpty()) return stale;
        if (observedIndependent) {
            destinations = writableRemoteDestinations();
        } else {
            const auto routing = host->serviceRouting();
            for (const auto &status : host->extensions()) {
                if (jsonqt::qstr(observedSource, "extension") != status.id) continue;
                const auto account = playlistAccount(status, *routing);
                if (account && jsonqt::qstr(observedSource, "account") == account->account
                    && jsonqt::qstr(observedSource, "service") == account->service)
                    destinations.push_back(playlistDestination(*account, status));
            }
        }
    } else if (!commit && (sourceKind == SourceKind::CorePlaylist || sourceKind == SourceKind::Standalone
                           || (action == u"destinations" && requestedMode == u"create"))) {
        destinations = writableRemoteDestinations();
    } else if (!commit) {
        const auto &q = player->queue();
        destinations = queueRemoteDestinations(QVector<Track>(q.begin(), q.end()));
    }

    if (action == u"destinations") {
        if (sourceKind == SourceKind::CorePlaylist) {
            if (m_core.m_selectedHistory) {
                auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
                if (!reply) {
                    if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                    return makeError(u"Deferred IPC reply is unavailable."_s);
                }
                const std::optional<QString> targetCore = corePlaylistId.isEmpty()
                    ? std::nullopt : std::optional<QString>(corePlaylistId);
                auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
                ensureLibraryReader()->corePlaylists(
                    ctx->token(), 1, targetCore, /*includeItems=*/false,
                    [ctx, corePlaylistId, legacyPlaylistId, destinations, revision, reply = std::move(reply)]
                    (Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                        if (!res.ok() || !res.value)
                            return reply(makeError(res.error.message.empty() ? u"Playlist read failed"_s : QString::fromStdString(res.error.message)));
                        const std::string corePlStd = corePlaylistId.toStdString();
                        const Playlist *found = nullptr;
                        for (const Playlist &pl : res.value->playlists) {
                            if ((!corePlStd.empty() && pl.coreId == corePlStd)
                                || (legacyPlaylistId > 0 && pl.id == legacyPlaylistId)) {
                                found = &pl;
                                break;
                            }
                        }
                        if (!found) return reply(makeError(u"Playlist not found"_s, u"not-found"_s));
                        reply(Json{{"destinations", destinations},
                                   {"queue_revision", static_cast<qint64>(revision)},
                                   {"queue_bound", false},
                                   {"source_title", jsonqt::jstr(found->name)},
                                   {"source_complete", true}});
                    });
                return Json::object();
            }
            if (!m_core.m_playlistDb) return makeError(u"Playlist store is unavailable"_s);
            const Playlist pl = m_core.m_playlistDb->playlist(legacyPlaylistId);
            if (pl.id <= 0) return makeError(u"Playlist not found"_s, u"not-found"_s);
            return Json{{"destinations", destinations},
                        {"queue_revision", static_cast<qint64>(revision)},
                        {"queue_bound", false},
                        {"source_title", jsonqt::jstr(pl.name)},
                        {"source_complete", true}};
        }
        Json out{{"destinations", destinations},
                 {"queue_revision", static_cast<qint64>(revision)},
                 {"queue_bound", sourceKind == SourceKind::Queue && requestedMode != u"create"}};
        if (sourceKind == SourceKind::Observed) {
            out["source_title"] = jsonqt::jstr(jsonqt::qstr(observedSource, "title"));
            out["source_complete"] = jsonqt::boolField(observedSource, "complete", false);
            out["source_independent"] = observedIndependent;
            out["source_revision"] = jsonqt::jstr(jsonqt::qstr(observedSource, "revision"));
        } else if (sourceKind == SourceKind::Standalone || requestedMode == u"create") {
            out["source_complete"] = true;
        }
        return out;
    }

    auto review = std::make_shared<RemoteReview>();
    if (commit) {
        if (!m_remoteReview) return stale;
        const QString reqId = jsonqt::qstr(args, "review_id");
        const QString reqToken = jsonqt::qstr(args, "review_token");
        if (reqId.isEmpty() && reqToken.isEmpty()) return stale;
        if (!reqId.isEmpty() && reqId != m_remoteReview->id) return stale;
        if (!reqToken.isEmpty() && reqToken != m_remoteReview->reviewToken) return stale;
        if (!m_remoteReview->plan.confirmed(args)) return invalid;
        review = std::exchange(m_remoteReview, {});
    } else {
        const QString extension = jsonqt::qstr(args, "extension");
        const auto account = playlistAccount(host, extension);
        const bool checkQueueRevision = sourceKind == SourceKind::Queue;
        const bool isCreate = action == u"review" && requestedMode == u"create";
        const Json allowedDests = isCreate ? writableRemoteDestinations() : destinations;
        if (!account || jsonqt::qstr(args, "connection") != account->connection.id
            || (checkQueueRevision && jsonqt::int64Field(args, "expected_queue_revision", -1) != static_cast<qint64>(revision))
            || !std::ranges::any_of(allowedDests, [&](const Json &row) {
                return jsonqt::qstr(row, "extension") == extension;
            })) return stale;
        review->sourceKind = sourceKind;
        review->observedId = observedId;
        review->corePlaylistId = corePlaylistId;
        review->legacyPlaylistId = legacyPlaylistId;
        review->independent = observedIndependent;
        review->account = *account;
        review->queue = session->queueId();
        review->revision = revision;
        review->playlistRevision = session->playlistRevision();
        review->mode = requestedMode;
        review->playlist = jsonqt::qstr(args, "remote_playlist");
        review->includeRecommendations = jsonqt::boolField(args, "include_ephemeral", false);
        review->desiredTitle = jsonqt::qstr(args, "title");
        review->desiredDescription = jsonqt::qstr(args, "description");
        review->hasExplicitItems = hasExplicitItems;
        if (hasExplicitItems) review->explicitItems = jsonqt::fieldArray(args, "items");
        if (action == u"review") {
            if (review->mode == u"create") {
                if (!review->playlist.trimmed().isEmpty()) return invalid;
                if (review->desiredTitle.trimmed().isEmpty() || review->desiredTitle.contains(QChar::Null)
                    || review->desiredDescription.contains(QChar::Null)) return invalid;
            } else {
                if (review->mode == u"selected" && (observedId.isEmpty() || observedIndependent
                    || review->includeRecommendations || jsonqt::fieldArray(args, "hunk_ids").empty()
                    || jsonqt::qstr(args, "diff_token").isEmpty())) return invalid;
                if (review->playlist.trimmed().isEmpty() || review->playlist.contains(QChar::Null)
                    || review->playlist.toUtf8().size() > 512 || (!only.isEmpty() && only != review->playlist)) return invalid;
            }
            if (sourceKind == SourceKind::Observed) {
                const bool hasToken = !jsonqt::qstr(args, "diff_token").isEmpty();
                const bool hasHunks = jsonqt::hasField(args, "hunk_ids");
                if (hasToken || hasHunks) {
                    if (!hasToken || !jsonqt::fieldValue(args, "hunk_ids").is_array()) return invalid;
                    review->preview = Json{{"action", "preview"}, {"id", jsonqt::jstr(observedId)},
                        {"diff_token", jsonqt::fieldValue(args, "diff_token")},
                        {"hunk_ids", jsonqt::fieldValue(args, "hunk_ids")}};
                }
            }
            m_remoteReview.reset();
        }
    }

    struct SelfGuard {
        RuntimeIpcV2 *ptr = nullptr;
        muzaiten::native::AliveToken alive;
        explicit operator bool() const noexcept { return ptr != nullptr && alive.alive(); }
        RuntimeIpcV2 *operator->() const noexcept { return ptr; }
    };
    const SelfGuard self{this, m_alive.token()};
    const auto alive = m_alive.token();
    const auto bound = [self, host, review] {
        return self && self->m_core.m_extensions == host && playlistAccount(host, review->account.extension) == review->account;
    };

    const auto computeReviewToken = [](const RemoteReview &r) -> QString {
        Json items = Json::array();
        for (const auto &row : r.rows) items.push_back(Json::array({jsonqt::jstr(row.item), jsonqt::jstr(row.key)}));
        const Json basis = Json::array({
            jsonqt::jstr(r.account.extension), jsonqt::jstr(r.account.connection.id),
            jsonqt::jstr(r.account.account), jsonqt::jstr(r.account.service),
            jsonqt::jstr(r.mode), jsonqt::jstr(r.playlist), jsonqt::jstr(r.before.revision),
            jsonqt::jstr(r.desiredTitle), jsonqt::jstr(r.desiredDescription),
            std::move(items), jsonqt::jstr(r.sourceFingerprint),
        });
        return sha256HexQ(muzaiten::native::dumpJsonSafe(basis));
    };

    const auto resolveSource = [this, alive, self, bound, host, session, player, review, store](bool capture, std::function<void(bool)> done) {
        if (!bound() || m_core.m_queueSession != session || m_core.m_player != player) {
            done(false);
            return;
        }
        const auto &account = review->account;
        auto finish = [&](QVector<RemotePlaylist::Row> rows, int skipped, const QString &title,
                          bool complete, const QString &fingerprint) {
            if (capture) {
                review->rows = std::move(rows);
                review->skipped = skipped;
                review->sourceTitle = title;
                review->sourceComplete = complete;
                review->sourceFingerprint = fingerprint;
                done(true);
            } else {
                done(rows == review->rows && skipped == review->skipped
                     && title == review->sourceTitle && complete == review->sourceComplete
                     && fingerprint == review->sourceFingerprint);
            }
        };

        if (review->sourceKind == SourceKind::Standalone) {
            QVector<RemotePlaylist::Row> rows;
            int skipped = 0;
            Json fpBasis = Json::array({"standalone"});
            for (const auto &v : review->explicitItems) {
                if (v.is_string()) {
                    const QString raw = jsonqt::qstrVal(v).trimmed();
                    const std::string rawStd = raw.toStdString();
                    if (isExtensionMedia(rawStd)) {
                        const auto ref = MediaRef::fromUri(rawStd);
                        if (ref && ref->extensionId == account.extension.toStdString() && !ref->item.empty()) {
                            const QString itemQ = QString::fromStdString(ref->item);
                            rows.append({itemQ, {}, itemQ, {}});
                            fpBasis.push_back(ref->item);
                        } else {
                            ++skipped;
                        }
                    } else if (!raw.isEmpty()) {
                        rows.append({raw, {}, raw, {}});
                        fpBasis.push_back(rawStd);
                    } else {
                        ++skipped;
                    }
                } else if (v.is_object()) {
                    const QString item = jsonqt::qstr(v, "item").trimmed();
                    const QString path = jsonqt::qstr(v, "path").trimmed();
                    const QString title = jsonqt::qstr(v, "title");
                    if (!item.isEmpty()) {
                        const QString ext = jsonqt::qstr(v, "extension");
                        const QString svc = jsonqt::qstr(v, "service");
                        if ((!ext.isEmpty() && ext != account.extension) || (!svc.isEmpty() && svc != account.service)) {
                            ++skipped;
                        } else {
                            rows.append({item, {}, title.isEmpty() ? item : title, {}});
                            fpBasis.push_back(jsonqt::jstr(item));
                        }
                    } else if (isExtensionMedia(path.toStdString())) {
                        const auto ref = MediaRef::fromUri(path.toStdString());
                        if (ref && ref->extensionId == account.extension.toStdString() && !ref->item.empty()) {
                            const QString itemQ = QString::fromStdString(ref->item);
                            rows.append({itemQ, {}, title.isEmpty() ? itemQ : title, {}});
                            fpBasis.push_back(ref->item);
                        } else {
                            ++skipped;
                        }
                    } else {
                        ++skipped;
                    }
                } else {
                    ++skipped;
                }
            }
            fpBasis.push_back(skipped);
            const QString fp = sha256HexQ(muzaiten::native::dumpJsonSafe(fpBasis));
            finish(std::move(rows), skipped, {}, true, fp);
            return;
        }

        if (review->sourceKind == SourceKind::Queue) {
            if (session->queueId() != review->queue || player->queueRevision() != review->revision
                || session->playlistRevision() != review->playlistRevision) {
                done(false);
                return;
            }
            const auto routing = host->serviceRouting();
            const auto &queue = player->queue();
            const std::string extStd = account.extension.toStdString();
            const std::string svcStd = account.service.toStdString();
            const std::string connStd = account.connection.id.toStdString();
            QVector<RemotePlaylist::Row> rows;
            int skipped = 0;
            for (std::size_t i = 0; i < queue.size(); ++i) {
                const auto &track = queue[i];
                const QString occQ = QString::fromStdString(track.queueOccurrenceId);
                const bool generated = session->generatedOccurrenceIds().contains(occQ);
                const bool temporary = session->ephemeralOccurrenceIds().contains(occQ)
                    || (static_cast<int>(i) > player->queueIndex() && static_cast<int>(i) < player->playNextInsertIndex());
                if (!track.hasServiceSource() || (generated ? !review->includeRecommendations : temporary)) {
                    ++skipped;
                    continue;
                }
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                const auto ref = MediaRef::fromUri(route.uri);
                if (route.status != ServiceRouteResult::Status::Routed || !ref || ref->extensionId != extStd
                    || route.extensionId != extStd || route.service != svcStd
                    || (!route.connectionId.empty() && route.connectionId != connStd)) {
                    ++skipped;
                    continue;
                }
                rows.append({QString::fromStdString(ref->item), {}, QString::fromStdString(track.title), {}});
            }
            const QString fp = u"queue:%1:%2:%3"_s.arg(review->queue).arg(review->revision).arg(review->playlistRevision);
            finish(std::move(rows), skipped, {}, true, fp);
            return;
        }

        if (review->sourceKind == SourceKind::Observed) {
            auto extractObserved = [&](const Json &source, const QString &tag) -> bool {
                const bool indep = jsonqt::boolField(source, "independent", false);
                const bool comp = jsonqt::boolField(source, "complete", false);
                if (jsonqt::qstr(source, "id") != review->observedId || jsonqt::qstr(source, "collection_kind") != u"finite"_s)
                    return false;
                if (!indep) {
                    if (jsonqt::qstr(source, "extension") != account.extension || jsonqt::qstr(source, "account") != account.account
                        || jsonqt::qstr(source, "service") != account.service)
                        return false;
                    if (review->mode != u"create" && jsonqt::qstr(source, "key") != review->playlist) return false;
                }
                QVector<RemotePlaylist::Row> rows;
                int skipped = 0;
                Json fpItems = Json::array();
                for (const auto &row : jsonqt::fieldArray(source, "items")) {
                    const Json listing = jsonqt::fieldObject(row, "listing");
                    const Json ref = listing.empty() ? jsonqt::fieldObject(row, "source") : listing;
                    const QString rowExt = jsonqt::qstr(row, "source_extension");
                    const QString rowAcct = jsonqt::qstr(row, "source_account");
                    const QString key = jsonqt::qstr(ref, "key");
                    const bool eligible = jsonqt::qstr(ref, "service") == account.service && !key.isEmpty()
                        && (rowExt.isEmpty() || rowExt == account.extension)
                        && (rowAcct.isEmpty() || rowAcct == account.account);
                    if (!eligible) {
                        if (!indep && !jsonqt::qstr(row, "occurrence_key").isEmpty()) return false;
                        ++skipped;
                        continue;
                    }
                    const QString occKey = (indep || review->mode == u"create")
                        ? QString{} : jsonqt::qstr(row, "occurrence_key");
                    rows.append({key, occKey, jsonqt::qstr(row, "title"), {}});
                    fpItems.push_back(Json::array({jsonqt::jstr(key), jsonqt::jstr(occKey)}));
                }
                const QString title = jsonqt::qstr(source, "title");
                const Json fpBasis = Json::array({jsonqt::jstr(tag), jsonqt::jstr(review->observedId),
                                                  jsonqt::fieldValue(source, "revision"),
                                                  jsonqt::fieldValue(source, "diff_token"),
                                                  jsonqt::jstr(title), comp, indep, std::move(fpItems), skipped});
                const QString fp = sha256HexQ(muzaiten::native::dumpJsonSafe(fpBasis));
                if (capture) review->independent = indep;
                finish(std::move(rows), skipped, title, comp, fp);
                return true;
            };

            if (!review->preview.empty()) {
                Json projection = handleObservedDiff(review->preview);
                if (jsonqt::hasField(projection, "error") || jsonqt::boolField(projection, "stale", false)) {
                    done(false);
                    return;
                }
                if (review->mode == u"selected") {
                    const auto sameSource = [&](const Json &source) {
                        return jsonqt::boolField(source, "complete", false) && !jsonqt::boolField(source, "independent", false)
                            && jsonqt::qstr(source, "id") == review->observedId
                            && jsonqt::qstr(source, "extension") == account.extension
                            && jsonqt::qstr(source, "account") == account.account
                            && jsonqt::qstr(source, "service") == account.service
                            && jsonqt::qstr(source, "key") == review->playlist;
                    };
                    const Json basis = store.read(review->observedId);
                    if (!basis.is_object() || basis.empty() || !sameSource(projection)
                        || jsonqt::fieldValue(projection, "diff_token") != jsonqt::fieldValue(review->preview, "diff_token")) {
                        done(false);
                        return;
                    }
                    projection.erase("latest_observation");
                    if (capture) {
                        if (!sameSource(basis) || jsonqt::qstr(basis, "collection_kind") != u"finite"_s
                            || jsonqt::qstr(basis, "latest_observation").isEmpty()) {
                            done(false);
                            return;
                        }
                        review->basis = basis;
                        review->projection = projection;
                        review->sourceTitle = jsonqt::qstr(projection, "title");
                        review->sourceComplete = true;
                        review->sourceFingerprint = jsonqt::qstr(projection, "diff_token");
                    }
                    done(basis == review->basis && projection == review->projection);
                    return;
                }
                if (!extractObserved(projection, u"observed-draft"_s)) done(false);
                return;
            }
            const Json saved = store.read(review->observedId);
            if (!saved.is_object() || saved.empty() || !extractObserved(saved, u"observed-head"_s)) done(false);
            return;
        }

        // SourceKind::CorePlaylist
        auto finishTracks = [this, alive, host, review, capture, done](const Playlist &pl, QVector<Track> tracks) mutable {
            if (!alive.alive() || m_core.m_extensions != host || playlistAccount(host, review->account.extension) != review->account) {
                done(false);
                return;
            }
            m_core.hydrateExtensionTracks(tracks);
            const auto routing = host->serviceRouting();
            const auto &acct = review->account;
            QVector<RemotePlaylist::Row> rows;
            int skipped = 0;
            Json fpBasis = Json::array({pl.id, jsonqt::jstr(pl.coreId), jsonqt::jstr(pl.name)});
            for (const auto &track : tracks) {
                fpBasis.push_back(Json::array({jsonqt::jstr(track.queueOccurrenceId), jsonqt::jstr(track.path),
                                               jsonqt::jstr(track.title), jsonqt::jstr(track.extensionConnectionId),
                                               jsonqt::jstr(track.extensionListingId)}));
                if (!track.hasServiceSource()) {
                    ++skipped;
                    continue;
                }
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                const auto ref = MediaRef::fromUri(route.uri);
                if (route.status != ServiceRouteResult::Status::Routed || !ref
                    || ref->extensionId != acct.extension.toStdString()
                    || route.extensionId != acct.extension.toStdString()
                    || route.service != acct.service.toStdString()
                    || (!route.connectionId.empty() && route.connectionId != acct.connection.id.toStdString())) {
                    ++skipped;
                    continue;
                }
                rows.append({QString::fromStdString(ref->item), {}, QString::fromStdString(track.title), {}});
            }
            const QString fp = sha256HexQ(muzaiten::native::dumpJsonSafe(fpBasis));
            const QString plNameQ = QString::fromStdString(pl.name);
            if (capture) {
                review->rows = std::move(rows);
                review->skipped = skipped;
                review->sourceTitle = plNameQ;
                review->sourceComplete = true;
                review->sourceFingerprint = fp;
                done(true);
            } else {
                done(rows == review->rows && skipped == review->skipped
                     && plNameQ == review->sourceTitle && fp == review->sourceFingerprint);
            }
        };

        if (m_core.m_selectedHistory) {
            const std::optional<QString> targetCore = review->corePlaylistId.isEmpty()
                ? std::nullopt : std::optional<QString>(review->corePlaylistId);
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            ensureLibraryReader()->corePlaylists(
                ctx->token(), 1, targetCore, /*includeItems=*/true,
                [ctx, review, finishTracks = std::move(finishTracks), done](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                    if (!res.ok() || !res.value) return done(false);
                    const std::string targetCoreStd = review->corePlaylistId.toStdString();
                    const Playlist *found = nullptr;
                    for (const Playlist &pl : res.value->playlists) {
                        if ((!targetCoreStd.empty() && pl.coreId == targetCoreStd)
                            || (review->legacyPlaylistId > 0 && pl.id == review->legacyPlaylistId)) {
                            found = &pl;
                            break;
                        }
                    }
                    if (!found) return done(false);
                    QVector<Track> tracks;
                    const auto items = res.value->items.value(found->id);
                    tracks.reserve(items.size());
                    for (const PlaylistItem &it : items) {
                        Track track = res.value->tracks.value(QString::fromStdString(it.occurrenceId));
                        if (track.path.empty()) {
                            track.path = it.trackPath;
                            track.title = it.titleSnapshot;
                            track.artistName = it.artistSnapshot;
                            track.albumTitle = it.albumSnapshot;
                            track.durationMs = it.durationMs;
                            if (it.extensionListing) track.extensionListing = it.extensionListing;
                            if (!it.connectionId.empty()) track.extensionConnectionId = it.connectionId;
                        }
                        track.queueOccurrenceId = it.occurrenceId;
                        tracks.push_back(std::move(track));
                    }
                    finishTracks(*found, std::move(tracks));
                });
            return;
        }

        if (!self->m_core.m_playlistDb) {
            done(false);
            return;
        }
        const Playlist pl = self->m_core.m_playlistDb->playlist(review->legacyPlaylistId);
        if (pl.id <= 0) {
            done(false);
            return;
        }
        const std::vector<PlaylistItem> items = self->m_core.m_playlistDb->items(review->legacyPlaylistId);
        std::vector<std::string> paths;
        paths.reserve(items.size());
        for (const PlaylistItem &it : items) paths.push_back(it.trackPath);
        const std::vector<Track> resolved = self->m_core.m_database
            ? self->m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
        QVector<Track> tracks;
        tracks.reserve(static_cast<qsizetype>(items.size()));
        for (std::size_t i = 0; i < items.size(); ++i) {
            const PlaylistItem &it = items.at(i);
            Track track = (i < resolved.size() && !resolved.at(i).path.empty()) ? resolved.at(i) : Track{};
            if (track.path.empty()) {
                track.path = it.trackPath;
                track.title = it.titleSnapshot;
                track.artistName = it.artistSnapshot;
                track.albumTitle = it.albumSnapshot;
                track.durationMs = it.durationMs;
            }
            track.queueOccurrenceId = std::to_string(it.id);
            tracks.push_back(std::move(track));
        }
        finishTracks(pl, std::move(tracks));
    };

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(u"Deferred IPC reply is unavailable."_s);
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_remoteRequest = send;
    const auto &account = review->account;

    if (action == u"list") {
        const QString cursor = jsonqt::qstr(args, "cursor");
        host->listExtensionPlaylists(account.extension, cursor, [send, bound, only, cursor, stale, review, self]
            (Async::Result<ExtensionPlaylistList> result) {
                if (!bound() || (review->sourceKind == SourceKind::Queue
                    && (!self->m_core.m_player || self->m_core.m_player->queueRevision() != review->revision)))
                    return (*send)(stale);
                if (!result.ok() || !result.value) {
                    return (*send)(makeError(QString::fromStdString(result.error.message),
                                             QString::fromStdString(result.error.code)));
                }
                if (!cursor.isEmpty() && result.value->nextCursor == cursor) return (*send)(stale);
                (*send)(Json{{"playlists", RemotePlaylist::editableTargets(*result.value, only)},
                             {"next_cursor", jsonqt::jstr(result.value->nextCursor)},
                             {"can_create", true}});
            }, account.connection.id);
        return Json::object();
    }

    resolveSource(!commit, [self, host, review, resolveSource, computeReviewToken, bound, send, stale, commit, store](bool ok) {
        if (!ok) return (*send)(stale);

        // Upstream playlist creation (`mode: "create"`).
        if (review->mode == u"create") {
            if (!commit) {
                review->plan = RemotePlaylist::planCreate(review->desiredTitle, review->desiredDescription, review->rows);
                if (!review->plan.error.isEmpty())
                    return (*send)(makeError(review->plan.error, u"unsafe-playlist-edit"_s));
                review->id = mintUuidString();
                review->reviewToken = computeReviewToken(*review);
                self->m_remoteReview = review;
                Json out = review->plan.createPreview(review->skipped);
                out["review_id"] = jsonqt::jstr(review->id);
                out["review_token"] = jsonqt::jstr(review->reviewToken);
                out["queue_revision"] = static_cast<qint64>(review->revision);
                out["queue_bound"] = review->sourceKind == SourceKind::Queue;
                out["source_fingerprint"] = jsonqt::jstr(review->sourceFingerprint);
                return (*send)(out);
            }
            const auto &target = review->account;
            if (!bound() || host->activeConnectionId(target.extension) != target.connection.id)
                return (*send)(stale);
            host->applyExtensionPlaylistDiff(target.extension, {}, {}, review->plan.ops,
                [self, host, review, store, bound, send](Async::Result<ExtensionPlaylistApplyResult> applied) {
                    Json uncertain = makeError(u"Could not verify the created playlist. Check the service before retrying."_s,
                                               u"playlist_edit_uncertain"_s);
                    if (!bound()) return (*send)(uncertain);
                    if (!applied.ok() || !applied.value) {
                        if (!applied.error.code.empty() && applied.error.code != "timeout")
                            return (*send)(makeError(applied.error.message.empty()
                                ? u"Could not create the playlist on the service."_s : QString::fromStdString(applied.error.message),
                                QString::fromStdString(applied.error.code)));
                        return (*send)(uncertain);
                    }
                    const QString createdId = applied.value->playlistId;
                    readRemotePlaylist(host, review->account, createdId,
                        [self, review, store, bound, send, applied = std::move(applied), uncertain, createdId]
                        (ExtensionPlaylistDetail after, Async::Error failure) {
                            if (!bound() || !failure.isEmpty()
                                || !RemotePlaylist::verifiedCreate(review->plan, *applied.value, after)) {
                                Json outcome = uncertain;
                                outcome["remote_playlist"] = jsonqt::jstr(createdId);
                                return (*send)(outcome);
                            }
                            const auto &owner = review->account;
                            const Json saved = store.preserveRemote(owner.extension, owner.account,
                                owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                            const bool hasSaved = saved.is_object() && !saved.empty();
                            if (hasSaved) self->notifyPlaylistsChanged();
                            const auto summary = !hasSaved
                                ? u"Created and verified on the service. Reload to save the service version."_s
                                : u"Created playlist on the service and saved it locally."_s;
                            Json out{{"verified", true}, {"create", true}, {"created", true},
                                {"mode", "create"}, {"revision", jsonqt::jstr(after.revision)},
                                {"ordering", jsonqt::jstr(after.ordering)},
                                {"remote_playlist", jsonqt::jstr(after.playlistId)},
                                {"playlist_id", jsonqt::jstr(after.playlistId)},
                                {"title", jsonqt::jstr(after.title)},
                                {"description", jsonqt::jstr(review->plan.description)},
                                {"queue_revision", static_cast<qint64>(review->revision)},
                                {"review_id", jsonqt::jstr(review->id)},
                                {"review_token", jsonqt::jstr(review->reviewToken)},
                                {"extension", jsonqt::jstr(owner.extension)},
                                {"connection", jsonqt::jstr(owner.connection.id)},
                                {"generation", owner.connection.generation},
                                {"service", jsonqt::jstr(owner.service)},
                                {"complete", true}, {"count", after.items.size()},
                                {"added", review->plan.added}, {"add_count", review->plan.added},
                                {"moved", 0}, {"readded", 0}, {"removed", 0},
                                {"skipped", review->skipped}, {"skipped_count", review->skipped},
                                {"summary", jsonqt::jstr(summary)}};
                            if (const Json *v = jsonqt::findField(saved, "id")) out["observed_id"] = *v;
                            if (const Json *v = jsonqt::findField(saved, "revision")) out["verified_observation"] = *v;
                            (*send)(std::move(out));
                        });
                }, target.connection.id, false);
            return;
        }

        readRemotePlaylist(host, review->account, review->playlist,
            [self, host, review, resolveSource, computeReviewToken, bound, send, stale, commit, store]
            (ExtensionPlaylistDetail full, Async::Error error) {
                resolveSource(false, [self, host, review, resolveSource, computeReviewToken, bound, send, stale, commit, store,
                                      full = std::move(full), error = std::move(error)](bool stillValid) mutable {
                    if (!stillValid) return (*send)(stale);
                    if (!error.isEmpty()) {
                        return (*send)(makeError(QString::fromStdString(error.message),
                                                 QString::fromStdString(error.code)));
                    }
                    if (!commit) {
                        if (review->mode == u"selected") {
                            review->plan = RemotePlaylist::planSelected(full, review->basis, review->projection,
                                                                        jsonqt::fieldArray(review->preview, "hunk_ids"));
                        } else if (review->mode == u"sync") {
                            const QString desiredTitle = !review->desiredTitle.trimmed().isEmpty()
                                ? review->desiredTitle.trimmed() : review->sourceTitle;
                            review->plan = RemotePlaylist::planSync(full, review->rows, desiredTitle, review->sourceComplete);
                        } else {
                            review->plan = RemotePlaylist::plan(full, review->rows, review->mode);
                            if (review->mode == u"add" && !review->sourceComplete)
                                review->plan.partialSource = true;
                        }
                        if (!review->plan.error.isEmpty())
                            return (*send)(makeError(review->plan.error, u"unsafe-playlist-edit"_s));
                        if (review->sourceKind == SourceKind::Observed
                            && (review->mode == u"manual" || review->mode == u"readd")
                            && (!review->sourceComplete || review->rows.size() != review->plan.expected.size()))
                            return (*send)(makeError(u"Some upstream entries are outside the selection. Review the full membership before reordering."_s,
                                                     u"unsafe-playlist-edit"_s));
                        Json out = review->plan.preview(full);
                        if (!review->plan.ops.isEmpty()) {
                            review->id = mintUuidString();
                            review->before = std::move(full);
                            review->reviewToken = computeReviewToken(*review);
                            self->m_remoteReview = review;
                        }
                        out["review_id"] = jsonqt::jstr(review->id);
                        out["review_token"] = jsonqt::jstr(review->reviewToken);
                        out["queue_revision"] = static_cast<qint64>(review->revision);
                        out["queue_bound"] = review->sourceKind == SourceKind::Queue;
                        out["source_fingerprint"] = jsonqt::jstr(review->sourceFingerprint);
                        out["skipped"] = review->skipped;
                        out["skipped_count"] = review->skipped;
                        return (*send)(out);
                    }
                    if (!RemotePlaylist::sameSnapshot(review->before, full)) return (*send)(stale);
                    const auto &target = review->account;
                    const Json saved = store.preserveRemote(target.extension, target.account, target.connection.generation,
                                                            target.service, full);
                    const QString recoveryId = jsonqt::qstr(saved, "id");
                    const QString recoveryRevision = jsonqt::qstr(saved, "revision");
                    if (recoveryId.isEmpty() || recoveryRevision.isEmpty() || !jsonqt::boolField(saved, "complete", false)
                        || (review->mode == u"selected" && recoveryId != jsonqt::qstr(review->basis, "id")))
                        return (*send)(makeError(u"Could not save a full recovery copy. No changes sent."_s, u"recovery-failed"_s));
                    if (review->mode == u"selected") review->basis["latest_observation"] = jsonqt::jstr(recoveryRevision);
                    if (!bound() || host->activeConnectionId(target.extension) != target.connection.id)
                        return (*send)(stale);
                    host->applyExtensionPlaylistDiff(target.extension, review->playlist, full.revision, review->plan.ops,
                        [self, host, review, resolveSource, store, bound, send, recoveryId, recoveryRevision]
                        (Async::Result<ExtensionPlaylistApplyResult> applied) {
                            Json uncertain = makeError(u"Could not verify the remote edit. Check the playlist and local recovery copy before reviewing again."_s,
                                                       u"playlist_edit_uncertain"_s);
                            uncertain["recovery_id"] = jsonqt::jstr(recoveryId);
                            uncertain["recovery_revision"] = jsonqt::jstr(recoveryRevision);
                            if (!bound()) return (*send)(uncertain);
                            readRemotePlaylist(host, review->account, review->playlist,
                                [self, review, resolveSource, store, bound, send, applied = std::move(applied),
                                 uncertain, recoveryId, recoveryRevision]
                                (ExtensionPlaylistDetail after, Async::Error failure) {
                                    if (!bound() || !failure.isEmpty()) return (*send)(uncertain);
                                    const auto &plan = review->plan;
                                    if (!applied.ok() || !applied.value
                                        || !RemotePlaylist::verified(review->before, plan, *applied.value, after)) {
                                        if (applied.error.code == "revision_conflict")
                                            return (*send)(makeError(u"Playlist revision changed. Review again."_s,
                                                                     QString::fromStdString(applied.error.code)));
                                        Json outcome = uncertain;
                                        outcome["revision"] = jsonqt::jstr(after.revision);
                                        if (RemotePlaylist::matchesEffects(review->before, plan, after))
                                            outcome["error"] = "The service now shows the requested changes, but acknowledgement failed. Do not resend.";
                                        else if (RemotePlaylist::sameSnapshot(review->before, after))
                                            outcome["error"] = "The playlist still looks unchanged. Check the service before reviewing again.";
                                        else
                                            outcome["error"] = "The playlist changed, but differs from the plan. Check the service and local recovery copy.";
                                        return (*send)(outcome);
                                    }
                                    auto finishReply = [self, review, store, send, after = std::move(after),
                                                        recoveryId, recoveryRevision](bool canReconcile) mutable {
                                        const auto &appliedPlan = review->plan;
                                        const bool selected = appliedPlan.mode == u"selected";
                                        const bool sync = appliedPlan.mode == u"sync";
                                        bool reconciled = false;
                                        if (selected && canReconcile) {
                                            Json local = review->preview;
                                            local["action"] = "apply";
                                            const Json savedDraft = self->handleObservedDiff(local);
                                            reconciled = !jsonqt::hasField(savedDraft, "error") && jsonqt::hasField(savedDraft, "diff_token");
                                        }
                                        const auto &owner = review->account;
                                        const Json verified = store.preserveRemote(owner.extension, owner.account,
                                            owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                                        const bool hasVerified = verified.is_object() && !verified.empty();
                                        if (sync && canReconcile && review->sourceKind == SourceKind::Observed
                                            && !review->independent && review->skipped == 0 && review->sourceComplete
                                            && hasVerified && jsonqt::qstr(verified, "id") == review->observedId) {
                                            const QString verifiedRev = jsonqt::qstr(verified, "revision");
                                            if (!review->preview.empty()
                                                && !jsonqt::fieldArray(review->preview, "hunk_ids").empty()) {
                                                Json local = review->preview;
                                                local["action"] = "apply";
                                                (void)self->handleObservedDiff(local);
                                            }
                                            if (!verifiedRev.isEmpty()) {
                                                const Json fresh = self->handleObservedDiff(Json{{"id", jsonqt::jstr(review->observedId)}});
                                                if (!jsonqt::hasField(fresh, "error")
                                                    && jsonqt::qstr(fresh, "follow_observation") == verifiedRev) {
                                                    Json followReq{
                                                        {"action", "follow"},
                                                        {"id", jsonqt::jstr(review->observedId)},
                                                        {"observation", jsonqt::jstr(verifiedRev)},
                                                    };
                                                    if (const Json *tok = jsonqt::findField(fresh, "diff_token")) {
                                                        followReq["diff_token"] = *tok;
                                                    }
                                                    const Json followed = self->handleObservedDiff(followReq);
                                                    if (!jsonqt::hasField(followed, "error")) reconciled = true;
                                                }
                                            }
                                        }
                                        if (hasVerified) self->notifyPlaylistsChanged();
                                        const auto summary = !hasVerified
                                            ? u"Verified on the service. Reload to save the service version. Do not resend."_s
                                            : selected && !reconciled
                                            ? u"Verified on the service. The local draft needs review. Do not resend."_s
                                            : appliedPlan.switchOnly() ? u"Verified Manual order. Review again to plan moves."_s
                                            : selected ? u"Verified and saved the selected changes locally."_s
                                            : sync ? u"Verified and synced playlist changes on the service."_s
                                            : u"Verified the updated playlist on the service."_s;
                                        Json out{{"verified", true}, {"revision", jsonqt::jstr(after.revision)},
                                            {"ordering", jsonqt::jstr(after.ordering)},
                                            {"remote_playlist", jsonqt::jstr(review->playlist)},
                                            {"remote_revision", jsonqt::jstr(review->before.revision)},
                                            {"queue_revision", static_cast<qint64>(review->revision)},
                                            {"review_id", jsonqt::jstr(review->id)},
                                            {"review_token", jsonqt::jstr(review->reviewToken)},
                                            {"extension", jsonqt::jstr(review->account.extension)},
                                            {"connection", jsonqt::jstr(review->account.connection.id)},
                                            {"generation", review->account.connection.generation},
                                            {"service", jsonqt::jstr(review->account.service)},
                                            {"complete", true}, {"count", after.items.size()},
                                            {"added", appliedPlan.added}, {"moved", appliedPlan.moved},
                                            {"readded", appliedPlan.readded}, {"removed", appliedPlan.removed},
                                            {"title", jsonqt::jstr(after.title)},
                                            {"recovery_id", jsonqt::jstr(recoveryId)},
                                            {"recovery_revision", jsonqt::jstr(recoveryRevision)},
                                            {"replan_required", appliedPlan.switchOnly()},
                                            {"draft_reconciled", reconciled}, {"summary", jsonqt::jstr(summary)}};
                                        if (const Json *v = jsonqt::findField(verified, "revision")) out["verified_observation"] = *v;
                                        (*send)(std::move(out));
                                    };
                                    if (plan.mode == u"selected" || (plan.mode == u"sync"
                                        && review->sourceKind == SourceKind::Observed && !review->independent)) {
                                        resolveSource(false, std::move(finishReply));
                                    } else {
                                        finishReply(false);
                                    }
                                });
                        }, target.connection.id, review->plan.readded > 0);
                });
            });
    });
    return Json::object();
}

Json RuntimeIpcV2::handleQueuePlaylistSync(const Json &args, const QString &effectiveActor)
{
    const QString direction = jsonqt::qstr(args, "direction").trimmed().toLower();
    if (direction != QLatin1String("queue_to_playlist") && direction != QLatin1String("playlist_to_queue")) {
        return makeError(
            QStringLiteral("queue-playlist-sync \"direction\" must be queue_to_playlist or playlist_to_queue"),
            QStringLiteral("invalid-request"));
    }

    qint64 playlistId = jsonqt::int64Field(args, "playlist_id", 0);
    QString coreId = jsonqt::qstr(args, "core_id").trimmed();
    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return Json{
            {"error", "no-linked-playlist"},
            {"code", "no-linked-playlist"},
            {"message", "Queue is not linked to a playlist and no playlist_id was provided"},
        };
    }

    const auto queueRevision = m_core.m_player ? m_core.m_player->queueRevision() : 0;
    const auto playlistRevision = m_core.m_queueSession ? m_core.m_queueSession->playlistRevision() : 0;
    const auto stale = [this, queueRevision, playlistRevision, revision = m_playlistsRevision] {
        return !m_core.m_player || !m_core.m_queueSession || revision != m_playlistsRevision
            || m_core.m_player->queueRevision() != queueRevision
            || m_core.m_queueSession->playlistRevision() != playlistRevision;
    };
    if (jsonqt::hasField(args, "expected_playlist_revision")
        && jsonqt::int64Field(args, "expected_playlist_revision", -1) != static_cast<qint64>(m_playlistsRevision))
        return makeError(QStringLiteral("The playlist changed"), QStringLiteral("stale-precondition"));
    if (jsonqt::hasField(args, "expected_queue_revision")
        && jsonqt::int64Field(args, "expected_queue_revision", -1) != static_cast<qint64>(queueRevision))
        return makeError(QStringLiteral("The queue changed"), QStringLiteral("stale-precondition"));

    auto applyPlaylistToQueue = [this, effectiveActor, stale](const Playlist &pl, QVector<Track> tracks,
                                                       bool deferred) -> Json {
        if (m_core.m_queueSession == nullptr || m_core.m_player == nullptr) {
            return makeError(QStringLiteral("Queue session is unavailable"));
        }
        if (pl.itemCount > 0 && tracks.isEmpty()) {
            return makeError(QStringLiteral("No playlist tracks are available. Queue unchanged."),
                             QStringLiteral("unplayable-playlist"));
        }
        m_core.hydrateExtensionTracks(tracks);
        if (stale()) return makeError(QStringLiteral("The queue or playlist changed"), QStringLiteral("stale-precondition"));
        const QString plCoreIdQ = QString::fromStdString(pl.coreId);
        const QString plNameQ = QString::fromStdString(pl.name);
        const bool alreadyLinked = m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
            && (pl.coreId.empty() ? m_core.m_queueSession->sourcePlaylistId() == pl.id
                                  : m_core.m_queueSession->sourcePlaylistCoreId() == plCoreIdQ);
        if (!alreadyLinked) {
            m_core.m_queueSession->setQueueIdentity(
                mintUuidString(),
                QStringLiteral("playlist"), pl.id, plNameQ, plCoreIdQ);
        }
        if (alreadyLinked && !pl.coreId.empty() && m_core.m_queueSession->playlistLinks().isEmpty()
            && !tracks.isEmpty() && !m_core.m_player->queue().empty())
            return makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition"));
        const auto &playerQueue = m_core.m_player->queue();
        m_core.m_queueSession->setPlaylistLinks(projectPlaylistRows(
            tracks, m_core.m_queueSession->playlistLinks(), QVector<Track>(playerQueue.begin(), playerQueue.end())));
        m_core.m_queueSession->setBasePlaylistTracks(tracks);
        const quint64 revBefore = m_core.m_player->queueRevision();
        m_core.m_queueSession->resetQueueToBasePlaylistFenced({}, effectiveActor);
        if (!tracks.isEmpty()) {
            const auto &afterQueue = m_core.m_player->queue();
            m_core.m_queueSession->setBasePlaylistTracks(QVector<Track>(afterQueue.begin(), afterQueue.end()));
        }
        if (deferred && !m_core.m_inIpcCommand && m_core.m_player->queueRevision() == revBefore) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(
                QStringLiteral("queue"),
                {QStringLiteral("queue-playlist-sync"), QStringLiteral("queue")},
                effectiveActor);
        }
        Json out{
            {"playlist_id", pl.id},
            {"direction", "playlist_to_queue"},
            {"track_count", static_cast<int>(tracks.size())},
            {"status", m_core.ipcStatus()},
        };
        if (!pl.coreId.empty()) out["core_id"] = pl.coreId;
        return out;
    };

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [this, ctx, playlistId, coreId, direction, stale, applyPlaylistToQueue = std::move(applyPlaylistToQueue),
             sharedReply](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!*sharedReply) return;
                if (!res.ok() || !res.value) {
                    (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Playlist read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                const std::string coreIdStd = coreId.toStdString();
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreIdStd.empty() && pl.coreId == coreIdStd) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    (*sharedReply)(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                const Playlist targetPlaylist = *found;
                const QVector<PlaylistItem> existingItems = res.value->items.value(found->id);

                if (direction == QLatin1String("playlist_to_queue")) {
                    QVector<Track> tracks;
                    tracks.reserve(existingItems.size());
                    for (const PlaylistItem &it : existingItems) {
                        Track track = res.value->tracks.value(QString::fromStdString(it.occurrenceId));
                        if (track.path.empty()) {
                            track.path = it.trackPath;
                            track.title = it.titleSnapshot;
                            track.artistName = it.artistSnapshot;
                            track.albumTitle = it.albumSnapshot;
                            track.durationMs = it.durationMs;
                        }
                        if (!track.path.empty()) {
                            track.queueOccurrenceId = it.occurrenceId;
                            tracks.push_back(std::move(track));
                        }
                    }
                    (*sharedReply)(applyPlaylistToQueue(targetPlaylist, std::move(tracks), /*deferred=*/true));
                    return;
                }

                // queue_to_playlist on Core store.
                QVector<Track> liveQueue = m_core.m_player != nullptr
                    ? QVector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
                    : QVector<Track>{};
                auto runCoreSync = [this, targetPlaylist, existingItems, sharedReply, stale](QVector<Track> tracks) mutable {
                    if (stale()) {
                        (*sharedReply)(makeError(QStringLiteral("The queue or playlist changed"), QStringLiteral("stale-precondition")));
                        return;
                    }
                    using namespace muzaiten::domain;
                    const QString targetCoreQ = QString::fromStdString(targetPlaylist.coreId);
                    const bool linked = m_core.m_queueSession->sourcePlaylistCoreId() == targetCoreQ;
                    if (linked && !existingItems.isEmpty() && m_core.m_queueSession->playlistLinks().isEmpty()) {
                        (*sharedReply)(makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition")));
                        return;
                    }
                    const std::string playlistCore = targetPlaylist.coreId;

                    std::unordered_map<std::string, std::string> existingByOcc;
                    std::unordered_map<std::string, std::vector<std::string>> existingByRec;
                    std::unordered_map<std::string, std::vector<std::string>> existingByBound;
                    std::unordered_map<std::string, std::vector<std::string>> existingByPath;
                    std::vector<std::string> allExistingOrder;
                    allExistingOrder.reserve(static_cast<std::size_t>(existingItems.size()));
                    for (const PlaylistItem &it : existingItems) {
                        if (it.occurrenceId.empty()) continue;
                        const std::string &occ = it.occurrenceId;
                        allExistingOrder.push_back(occ);
                        existingByOcc.insert_or_assign(occ, occ);
                        if (!it.recordingId.empty()) existingByRec[it.recordingId].push_back(occ);
                        if (!it.boundSourceId.empty()) existingByBound[it.boundSourceId].push_back(occ);
                        if (!it.trackPath.empty()) existingByPath[it.trackPath].push_back(occ);
                    }

                    struct SyncState {
                        Playlist targetPlaylist;
                        QVector<Track> liveTracks;
                        std::vector<std::string> toRemove;
                        std::vector<PlaylistOccurrenceInput> newInputs;
                        QVector<int> newTrackIndices;
                        QVector<std::string> resolvedOrder;
                        std::vector<std::string> initialOrder;
                        std::shared_ptr<IpcServer::Reply> reply;
                    };
                    auto state = std::make_shared<SyncState>();
                    state->targetPlaylist = targetPlaylist;
                    state->liveTracks = tracks;
                    state->initialOrder = std::move(allExistingOrder);
                    state->resolvedOrder.reserve(tracks.size());
                    state->reply = sharedReply;

                    std::unordered_set<std::string> usedOccs;
                    const auto takeUnused = [&](const std::unordered_map<std::string, std::vector<std::string>> &table,
                                                const std::string &key) -> std::string {
                        if (key.empty()) return {};
                        const auto it = table.find(key);
                        if (it == table.end()) return {};
                        for (const std::string &cand : it->second) {
                            if (!usedOccs.contains(cand)) return cand;
                        }
                        return {};
                    };

                    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
                        const Track &t = tracks.at(i);
                        std::string matched;
                        const std::string id = linked
                            ? m_core.m_queueSession->playlistLinks().value(QString::fromStdString(t.queueOccurrenceId)).toStdString()
                            : t.queueOccurrenceId;
                        if (const auto it = existingByOcc.find(id); it != existingByOcc.end() && !usedOccs.contains(id)) {
                            matched = it->second;
                        }
                        if (!linked && matched.empty() && t.localCatalogue && !t.localCatalogue->recording.empty()) {
                            matched = takeUnused(existingByRec, t.localCatalogue->recording);
                        }
                        if (!linked && matched.empty()) {
                            const std::string &boundKey = t.localFile ? t.localFile->id : t.extensionListingId;
                            matched = takeUnused(existingByBound, boundKey);
                        }
                        if (!linked && matched.empty() && !t.path.empty()) {
                            matched = takeUnused(existingByPath, t.path);
                        }
                        if (!matched.empty()) {
                            usedOccs.insert(matched);
                            state->resolvedOrder.push_back(std::move(matched));
                        } else {
                            state->newTrackIndices.push_back(static_cast<int>(state->resolvedOrder.size()));
                            state->resolvedOrder.push_back({});
                            state->newInputs.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
                        }
                    }

                    for (const std::string &existingId : state->initialOrder) {
                        if (!usedOccs.contains(existingId)) {
                            state->toRemove.push_back(existingId);
                        }
                    }

                    // Committing playlist commands advances the playlist revision.
                    auto finish = [this, state, queue = m_core.m_queueSession->queueId()]() {
                        if (m_core.m_queueSession && m_core.m_queueSession->queueId() == queue
                            && m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
                            && m_core.m_queueSession->sourcePlaylistCoreId() == QString::fromStdString(state->targetPlaylist.coreId)) {
                            QueueSession::PlaylistLinks links;
                            for (qsizetype i = 0; i < state->liveTracks.size(); ++i)
                                links.insert(QString::fromStdString(state->liveTracks.at(i).queueOccurrenceId),
                                             QString::fromStdString(state->resolvedOrder.at(i)));
                            m_core.m_queueSession->setPlaylistLinks(std::move(links));
                            m_core.m_queueSession->setBasePlaylistTracks(state->liveTracks);
                            m_core.m_queueSession->bumpPlaylistRevision();
                        }
                        notifyPlaylistsChanged();
                        if (*state->reply) {
                            (*state->reply)(Json{
                                {"playlist_id", state->targetPlaylist.id},
                                {"core_id", state->targetPlaylist.coreId},
                                {"direction", "queue_to_playlist"},
                                {"track_count", static_cast<int>(state->liveTracks.size())},
                                {"status", m_core.ipcStatus()},
                            });
                        }
                    };

                    auto runReorder = [this, state, playlistCore, finish]() mutable {
                        std::vector<std::string> finalOrder;
                        finalOrder.reserve(static_cast<std::size_t>(state->resolvedOrder.size()));
                        for (const std::string &id : state->resolvedOrder) {
                            if (!id.empty()) finalOrder.push_back(id);
                        }
                        if (finalOrder.empty() || finalOrder == state->initialOrder) {
                            finish();
                            return;
                        }
                        const auto cmdId = mintUuidString().toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{ReorderPlaylistOccurrences{playlistCore, std::move(finalOrder)}}, {}},
                            [state, finish](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                finish();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    };

                    auto runAppend = [this, state, playlistCore, runReorder]() mutable {
                        if (state->newInputs.empty()) {
                            runReorder();
                            return;
                        }
                        AppendPlaylistOccurrences cmd;
                        cmd.playlist = playlistCore;
                        cmd.occurrences = std::move(state->newInputs);
                        const auto cmdId = mintUuidString().toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                            [state, runReorder](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                std::size_t cursor = 0;
                                for (const int slot : state->newTrackIndices) {
                                    if (cursor < out->occurrenceIds.size() && slot >= 0 && slot < state->resolvedOrder.size()) {
                                        state->resolvedOrder[slot] = out->occurrenceIds[cursor++];
                                    }
                                }
                                runReorder();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    };

                    if (!state->toRemove.empty()) {
                        RemovePlaylistOccurrences cmd{playlistCore, std::move(state->toRemove)};
                        const auto cmdId = mintUuidString().toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                            [state, runAppend](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                runAppend();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    } else {
                        runAppend();
                    }
                };

                QStringList missingLocalPaths;
                QVector<int> missingLocalIndices;
                for (int i = 0; i < static_cast<int>(liveQueue.size()); ++i) {
                    const Track &t = liveQueue.at(i);
                    if (!t.hasServiceSource() && !isExtensionMedia(t.path) && !t.path.empty()
                        && (!t.localFile || !t.localCatalogue)) {
                        missingLocalPaths.push_back(QString::fromStdString(t.path));
                        missingLocalIndices.push_back(i);
                    }
                }
                if (missingLocalPaths.isEmpty()) {
                    runCoreSync(std::move(liveQueue));
                } else {
                    auto candCtx = std::make_shared<muzaiten::native::AliveGuard>();
                    ensureLibraryReader()->localPlaylistCandidates(
                        candCtx->token(), 1, missingLocalPaths,
                        [candCtx, liveQueue = std::move(liveQueue), missingLocalIndices = std::move(missingLocalIndices),
                         runCoreSync = std::move(runCoreSync)](Async::Result<QVector<Track>> candRes) mutable {
                            if (candRes.ok() && candRes.value) {
                                std::unordered_map<std::string, Track> byPath;
                                for (const Track &t : *candRes.value) {
                                    if (!t.path.empty()) byPath.insert_or_assign(t.path, t);
                                }
                                for (const int idx : missingLocalIndices) {
                                    auto it = byPath.find(liveQueue.at(idx).path);
                                    if (it != byPath.end()) {
                                        if (!liveQueue[idx].localFile) liveQueue[idx].localFile = it->second.localFile;
                                        if (!liveQueue[idx].localCatalogue) liveQueue[idx].localCatalogue = it->second.localCatalogue;
                                    }
                                }
                            }
                            runCoreSync(std::move(liveQueue));
                        });
                }
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }

    if (direction == QLatin1String("playlist_to_queue")) {
        const std::vector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
        std::vector<std::string> paths;
        paths.reserve(items.size());
        for (const PlaylistItem &it : items) {
            if (!it.trackPath.empty()) paths.push_back(it.trackPath);
        }
        const std::vector<Track> resolved = m_core.m_database != nullptr
            ? m_core.m_database->tracksForPaths(paths)
            : std::vector<Track>{};
        QVector<Track> tracks;
        tracks.reserve(static_cast<qsizetype>(items.size()));
        for (std::size_t i = 0; i < items.size(); ++i) {
            const PlaylistItem &it = items.at(i);
            Track t = (i < resolved.size() && !resolved.at(i).path.empty()) ? resolved.at(i) : Track{};
            if (t.path.empty()) {
                t.path = it.trackPath;
                t.title = it.titleSnapshot;
                t.artistName = it.artistSnapshot;
                t.albumTitle = it.albumSnapshot;
                t.durationMs = it.durationMs;
            }
            t.queueOccurrenceId = std::to_string(it.id);
            if (!t.path.empty()) tracks.push_back(std::move(t));
        }
        return applyPlaylistToQueue(pl, std::move(tracks), /*deferred=*/false);
    }

    // queue_to_playlist on Legacy store.
    const QVector<Track> liveQueue = m_core.m_player != nullptr
        ? QVector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
        : QVector<Track>{};
    const bool isLinkedTarget = hasLinked && m_core.m_queueSession->sourcePlaylistId() == playlistId;
    if (isLinkedTarget) {
        if (!m_core.m_queueSession->applyTracksToBackingPlaylist(liveQueue, QStringLiteral("IPC sync"))) {
            return makeError(QStringLiteral("Failed to update playlist from queue"));
        }
    } else {
        const std::vector<PlaylistItem> currentItems = m_core.m_playlistDb->items(playlistId);
        std::unordered_map<std::string, std::vector<std::int64_t>> idsByPath;
        QSet<qint64> allCurrentIds;
        for (const PlaylistItem &item : currentItems) {
            allCurrentIds.insert(item.id);
            idsByPath[item.trackPath].push_back(item.id);
        }
        std::unordered_map<std::string, std::size_t> cursorByPath;
        QSet<qint64> keptIds;
        std::vector<std::int64_t> desiredIds;
        desiredIds.reserve(static_cast<std::size_t>(liveQueue.size()));
        for (const Track &t : liveQueue) {
            if (t.path.empty()) continue;
            std::int64_t itemId = 0;
            const auto it = idsByPath.find(t.path);
            if (it != idsByPath.end()) {
                std::size_t &cursor = cursorByPath[t.path];
                if (cursor < it->second.size()) {
                    itemId = it->second.at(cursor++);
                }
            }
            if (itemId <= 0) {
                itemId = m_core.m_playlistDb->addItem(playlistId, playlistItemFromTrack(t));
                if (itemId <= 0) {
                    return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
                }
            }
            keptIds.insert(itemId);
            desiredIds.push_back(itemId);
        }
        for (const qint64 existingId : allCurrentIds) {
            if (!keptIds.contains(existingId)) {
                if (!m_core.m_playlistDb->removeItem(existingId)) {
                    return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
                }
            }
        }
        if (!desiredIds.empty() && !m_core.m_playlistDb->reorderItems(playlistId, desiredIds)) {
            return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
        }
        notifyPlaylistsChanged();
    }
    return Json{
        {"playlist_id", pl.id},
        {"direction", "queue_to_playlist"},
        {"track_count", static_cast<int>(liveQueue.size())},
        {"status", m_core.ipcStatus()},
    };
}


void enrichObservedReadRecord(Json &record, const ObservedPlaylists &store,
                              AppCore &core, const ServiceRoutingTable &routing,
                              const muzaiten::domain::HistoryPath *selectedHistory)
{
    const Json rawItems = jsonqt::fieldArray(record, "items");
    if (rawItems.empty()) return;

    const auto receipts = store.readArtworkReceipts(rawItems);
    const QString topExtension = jsonqt::qstr(record, "extension");
    const QString topAccount = jsonqt::qstr(record, "account");
    const QString topService = jsonqt::qstr(record, "service");

    std::optional<muzaiten::domain::CoreStore> coreStore;
    bool coreOpenAttempted = false;
    const auto resolveReleaseForRecording = [&](const QString &recordingId) -> QString {
        if (!recordingId.startsWith(QLatin1String("recording_")) || selectedHistory == nullptr) return {};
        if (!coreOpenAttempted) {
            coreOpenAttempted = true;
            if (auto opened = muzaiten::domain::CoreStore::open(selectedHistory->corePath())) {
                coreStore.emplace(std::move(*opened));
            }
        }
        if (!coreStore) return {};
        if (const auto sources = coreStore->recordingSources(recordingId.toStdString())) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        return QString::fromStdString(*binding.release);
                    }
                }
            }
        }
        return {};
    };

    Json enriched = Json::array();
    for (std::size_t i = 0; i < rawItems.size(); ++i) {
        Json row = rawItems.at(i).is_object() ? rawItems.at(i) : Json::object();
        const QString kind = jsonqt::qstr(row, "kind");
        const bool isTrackKind = kind.isEmpty() || kind == "track"_L1 || kind == "recording"_L1;
        QString rowExtension = jsonqt::qstr(row, "source_extension");
        if (rowExtension.isEmpty()) rowExtension = topExtension;
        QString rowAccount = jsonqt::qstr(row, "source_account");
        if (rowAccount.isEmpty()) rowAccount = topAccount;

        const Json source = jsonqt::fieldObject(row, "source");
        const Json listing = jsonqt::fieldObject(row, "listing");
        const Json &delivery = listing.empty() ? source : listing;
        const QString sourceKey = jsonqt::qstr(source, "key");
        const QString key = jsonqt::qstr(delivery, "key");
        const QString topItem = jsonqt::qstr(row, "item");
        const bool deliveryMatches = !listing.empty() || topItem.isEmpty() || topItem == sourceKey;
        const QString mediaUri = (isTrackKind && deliveryMatches && !rowExtension.isEmpty() && !key.isEmpty()
                                  && !key.startsWith("batch:"_L1) && !sourceKey.startsWith("batch:"_L1)
                                  && !key.contains(QChar::Null))
            ? QString::fromStdString(MediaRef{rowExtension.toStdString(), key.toStdString()}.toUri())
            : QString{};

        // Expose extension_connection_id only for non-public rows whose account pin matches
        // the active verified provider session.
        QString connectionId;
        const QString scope = jsonqt::qstr(delivery, "scope");
        if (scope != "public"_L1 && !rowExtension.isEmpty() && !rowAccount.isEmpty()) {
            const auto provider = ObservedPlayback::activeProvider(routing, rowExtension);
            QString service = jsonqt::qstr(delivery, "service");
            if (service.isEmpty()) service = topService;
            if (provider && rowAccount.toStdString() == provider->activeAccountId
                && !service.isEmpty() && std::ranges::contains(provider->services, service.toStdString())) {
                connectionId = QString::fromStdString(provider->activeConnectionId);
            }
        }

        QString artworkRef;
        QString artworkSha256;
        QString listingId;
        QString recordingId;
        QString releaseId;
        if (!mediaUri.isEmpty()) {
            if (const auto hint = core.lookupCachedExtensionArtwork(mediaUri, connectionId)) {
                artworkRef = hint->artworkRef;
                artworkSha256 = hint->artworkSha256;
                listingId = hint->listingId;
                recordingId = hint->recordingId;
                releaseId = hint->releaseId;
            }
            if (listingId.isEmpty() || recordingId.isEmpty() || releaseId.isEmpty()) {
                if (const auto ids = core.lookupCachedExtensionCoreIds(mediaUri, connectionId)) {
                    if (listingId.isEmpty()) listingId = ids->listingId;
                    if (recordingId.isEmpty()) recordingId = ids->recordingId;
                    if (releaseId.isEmpty()) releaseId = ids->releaseId;
                }
            }
        }
        if (static_cast<qsizetype>(i) < receipts.size()) {
            const auto &receipt = receipts.at(static_cast<qsizetype>(i));
            if (recordingId.isEmpty() && !receipt.recordingId.isEmpty()) recordingId = receipt.recordingId;
            if (listingId.isEmpty() && !receipt.listingId.isEmpty()) listingId = receipt.listingId;
            if (artworkSha256.isEmpty() && !receipt.sha256.isEmpty()) artworkSha256 = receipt.sha256;
        }
        if (!recordingId.isEmpty() && releaseId.isEmpty()) {
            releaseId = resolveReleaseForRecording(recordingId);
        }

        Track track;
        track.path = mediaUri.toStdString();
        track.extensionConnectionId = connectionId.toStdString();
        track.extensionArtworkRef = artworkRef.toStdString();
        track.extensionArtworkSha256 = artworkSha256.toStdString();
        track.extensionListingId = listingId.toStdString();
        if (!recordingId.isEmpty() || !releaseId.isEmpty()) {
            LocalCatalogueIdentity cat;
            cat.recording = recordingId.toStdString();
            cat.release = releaseId.toStdString();
            track.localCatalogue = std::move(cat);
        }
        const QString artworkKey = RuntimeIpcV2::artworkKeyForTrack(track);

        if (!mediaUri.isEmpty()) {
            row["path"] = jsonqt::jstr(mediaUri);
            row["extension_id"] = jsonqt::jstr(rowExtension);
        }
        if (!connectionId.isEmpty()) row["extension_connection_id"] = jsonqt::jstr(connectionId);
        if (!artworkRef.isEmpty()) row["extension_artwork_ref"] = jsonqt::jstr(artworkRef);
        if (!artworkSha256.isEmpty()) row["extension_artwork_sha256"] = jsonqt::jstr(artworkSha256);
        if (!listingId.isEmpty()) row["listing_id"] = jsonqt::jstr(listingId);
        if (!recordingId.isEmpty()) row["recording_id"] = jsonqt::jstr(recordingId);
        if (!releaseId.isEmpty()) row["release_id"] = jsonqt::jstr(releaseId);
        if (!artworkKey.isEmpty()) row["artwork_key"] = jsonqt::jstr(artworkKey);
        enriched.push_back(std::move(row));
    }
    record["items"] = std::move(enriched);
}

Json RuntimeIpcV2::handleObservedPlaylists(const Json &args, const QString &actor)
{
    using namespace Qt::StringLiterals;
    const ObservedPlaylists store(m_core.m_stores.profile());
    const auto routing = m_core.serviceRouting();
    const auto withConnection = [routing](Json record) {
        if (!record.is_object()) record = Json::object();
        const auto provider = ObservedPlayback::activeProvider(*routing, jsonqt::qstr(record, "extension"));
        if (provider && jsonqt::qstr(record, "account").toStdString() == provider->activeAccountId
            && std::ranges::contains(provider->services, jsonqt::qstr(record, "service").toStdString()))
            record["live_connection"] = provider->activeConnectionId;
        return record;
    };
    const QString action = jsonqt::qstr(args, "action");
    const QString id = jsonqt::qstr(args, "id");
    const QString revision = jsonqt::qstr(args, "revision");
    QString error;
    Json result = Json::object();
    if (action == QLatin1String("list")) {
        Json playlists = Json::array();
        for (const auto &entry : store.list(&error)) {
            playlists.push_back(withConnection(entry.is_object() ? entry : Json::object()));
        }
        result["playlists"] = std::move(playlists);
    } else if (action == QLatin1String("history") && !id.isEmpty()) {
        result["playlists"] = store.history(id, &error);
    } else if (action == QLatin1String("read")) {
        if (!id.isEmpty()) result = store.read(id, revision, &error);
        else if (revision.isEmpty()) {
            result = store.lookup(jsonqt::qstr(args, "service"),
                                  jsonqt::qstr(args, "account"),
                                  jsonqt::qstr(args, "key"), &error);
        }
        if (error.isEmpty() && result.is_object() && !result.empty()) {
            result = withConnection(std::move(result));
            enrichObservedReadRecord(result, store, m_core, *routing, m_core.m_selectedHistory.get());
        }
    } else if (action == QLatin1String("recover") && !id.isEmpty() && !revision.isEmpty()) {
        const Json selected = store.read(id, revision, &error);
        if (selected.is_object() && !selected.empty()) {
            result = store.fork(jsonqt::qstr(args, "title"),
                                jsonqt::fieldArray(selected, "items"), &error);
            if (result.is_object() && !result.empty()) notifyPlaylistsChanged();
        }
    } else if (action == "save"_L1) {
        const QString routeIdStr = jsonqt::qstr(args, "route_id").trimmed();
        const QString routeId = parseCanonicalUuid(routeIdStr);
        if (routeIdStr.isEmpty() || routeId.isEmpty())
            return makeError(u"observed-playlists save requires \"route_id\""_s, u"invalid-request"_s);
        const auto routeIt = m_catalogueRoutes.find(routeId);
        if (routeIt == m_catalogueRoutes.end())
            return closedCatalogueRouteError(routeId);
        if (!routeIt->lastDetailResult || routeIt->lastDetailSerial == 0)
            return makeError(u"Active catalogue detail is not a playlist"_s, u"invalid-request"_s);
        const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&routeIt->lastDetailResult->content);
        if (!rootItem || rootItem->kind != ExtensionCatalogue::SubjectKind::Playlist)
            return makeError(u"Active catalogue detail is not a playlist"_s, u"invalid-request"_s);
        if (const Json *serialVal = jsonqt::findField(args, "serial")) {
            const auto serialOpt = muzaiten::native::getInt64(*serialVal);
            if (!serialVal->is_number() || !serialOpt || *serialOpt <= 0
                || static_cast<quint64>(*serialOpt) != routeIt->lastDetailSerial) {
                return makeError(u"Playlist view changed. Reload it and try again."_s, u"stale-precondition"_s);
            }
        }
        const bool isGenerated = routeIt->lastDetailResult->detailDynamic
            || routeIt->lastDetailResult->collectionKind == "generated"_L1;
        const bool isEditable = rootItem->editable.value_or(false) && !isGenerated;
        if (const Json *indVal = jsonqt::findField(args, "independent"); indVal && !indVal->is_boolean())
            return makeError(u"\"independent\" must be a boolean"_s, u"invalid-request"_s);
        const bool independent = jsonqt::hasField(args, "independent")
            ? jsonqt::boolField(args, "independent", false)
            : !isEditable;
        const Json payload = muzaiten::runtime_ipc_detail::catalogueResultToJson(
            routeId, routeIt->lastDetailSerial, *routeIt->lastDetailResult);
        if (!independent) {
            result = observeCatalogueResult(payload, &error);
            if (!result.is_object() || result.empty()) {
                return makeError(error.isEmpty() ? u"Could not save playlist"_s : error,
                                 error.contains(u"matching provider"_s) ? u"stale-precondition"_s : u"playlist-archive"_s);
            }
            result = withConnection(std::move(result));
        } else {
            Json observation = payload;
            if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting()))
                return makeError(u"Open the matching provider account and refresh the playlist."_s,
                                 u"stale-precondition"_s);
            const Json session = jsonqt::fieldObject(observation, "session");
            const QString extId = jsonqt::qstr(session, "extension_id");
            const qint64 generation = jsonqt::int64Field(session, "connection_generation", 0);
            const QString accountPin = jsonqt::qstr(observation, "account_pin");
            const auto services = routing->declaredServices(extId.toStdString());
            Json items = jsonqt::fieldArray(observation, "items");
            for (std::size_t i = 0; i < items.size(); ++i) {
                Json row = items.at(i).is_object() ? items.at(i) : Json::object();
                row["source_extension"] = jsonqt::jstr(extId);
                row["source_account"] = jsonqt::jstr(accountPin);
                row["source_generation"] = generation;
                const Json source = jsonqt::fieldObject(row, "source");
                const Json listing = jsonqt::fieldObject(row, "listing");
                if (!std::ranges::contains(services, jsonqt::qstr(source, "service").toStdString())
                    || (!listing.empty() && !std::ranges::contains(services, jsonqt::qstr(listing, "service").toStdString()))) {
                    row["exclude_artwork"] = true;
                }
                items[i] = std::move(row);
            }
            QString title = jsonqt::qstr(args, "title").trimmed();
            if (title.isEmpty()) {
                const Json rootObj = jsonqt::fieldObject(observation, "item");
                title = jsonqt::qstr(rootObj, "title").trimmed();
                if (title.isEmpty()) title = jsonqt::qstr(rootObj, "name").trimmed();
                if (title.isEmpty()) title = jsonqt::qstr(jsonqt::fieldObject(rootObj, "source"), "key").trimmed();
            }
            result = store.fork(title, items, &error, /*captureArtwork=*/true);
            if (result.is_object() && !result.empty()) {
                notifyPlaylistsChanged();
                result = withConnection(std::move(result));
            }
        }
    } else if (action == QLatin1String("export") && !id.isEmpty()) {
        const QString file = jsonqt::qstr(args, "file");
        if (jsonqt::hasField(args, "file") && (file.isEmpty() || revision.isEmpty()))
            return makeError(u"Choose a new .mzt file and a saved revision."_s);
        const QString profile = jsonqt::qstr(args, "profile");
        if (jsonqt::hasField(args, "profile") && profile != "private"_L1 && profile != "sharing"_L1)
            return makeError(u"Choose a private or sharing profile."_s);
        if (const Json *incVal = jsonqt::findField(args, "include_personal");
            incVal && (!incVal->is_boolean() || profile != "sharing"_L1))
            return makeError(u"Personal inclusion requires the sharing profile."_s);
        result = store.exportMzt(id, revision, &error, profile == "sharing"_L1,
                                 jsonqt::boolField(args, "include_personal", false), file);
    } else if (action == "play"_L1 && !id.isEmpty() && !revision.isEmpty()) {
        const QString occurrence = jsonqt::qstr(args, "occurrence_id");
        if (jsonqt::hasField(args, "occurrence_id") && occurrence.isEmpty()) return makeError(u"Invalid saved track."_s);
        if (m_core.m_shutdownStarted || !m_core.m_extensions || !m_core.m_queueSession || !m_core.m_player)
            return makeError(u"Playback is unavailable."_s);
        const Json current = store.read(id, {}, &error);
        if (jsonqt::qstr(current, "revision") != revision)
            return makeError(u"Saved playlist changed. Reload it and try again."_s, u"stale-precondition"_s);
        const Json draft = handleObservedDiff(Json{{"id", jsonqt::jstr(id)}, {"action", "read"}}, actor);
        if (jsonqt::boolField(draft, "stale", true) || jsonqt::qstr(draft, "revision") != revision)
            return makeError(u"Review the existing playlist draft before playing."_s, u"stale-precondition"_s);
        const auto selection = ObservedPlayback::select(draft, revision, occurrence, *m_core.serviceRouting(),
            [this](const Track &track) {
                return m_core.m_extensions->readyTrackSession(track, u"media.resolve"_s);
            });
        if (!selection)
            return makeError(u"Track or account unavailable. Open the matching provider and refresh the playlist."_s,
                             u"unplayable-playlist-item"_s);
        // Unavailable source rows can stay outside the projection. Never
        // silently skip a draft addition without an admitted playback route.
        const QSet<qsizetype> playable(selection->rows.cbegin(), selection->rows.cend());
        for (const auto &change : jsonqt::fieldArray(draft, "hunks")) {
            if (jsonqt::qstr(change, "kind") == "add"_L1 && !playable.contains(jsonqt::intField(change, "to", -1)))
                return makeError(u"Review unavailable additions before playing this draft."_s,
                                 u"unplayable-playlist-item"_s);
        }
        if (!m_core.m_queueSession->detachObservedQueue())
            return makeError(u"Could not save the playlist draft."_s, u"playlist-error"_s);
        Json receipt = m_core.submitQueueTracks(selection->tracks, AppCore::QueuePlacement::Replace,
                                                true, selection->start, actor);
        if (!jsonqt::hasField(receipt, "error")) {
            m_core.m_queueSession->linkObserved(current, selection->occurrences, selection->rows, true);
            receipt["status"] = m_core.ipcStatus();
        }
        return receipt;
    } else {
        return makeError(QStringLiteral("Invalid observed playlist request"), QStringLiteral("invalid-request"));
    }
    if (!error.isEmpty()) return makeError(error, QStringLiteral("playlist-archive"));
    if (!result.is_object() || result.empty()) return makeError(QStringLiteral("Playlist revision unavailable"), QStringLiteral("not-found"));
    return result;
}


Json RuntimeIpcV2::handlePlaylistsList(const Json &args)
{
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 0, 0, kMaxCollectionLimit);
    const PlaylistPageEnvelope pageEnv = capturePlaylistPageEnvelope(m_core.m_ipc);

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, std::nullopt, /*includeItems=*/false,
            [revision = m_playlistsRevision, offset, limit, pageEnv, ctx,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? QStringLiteral("Playlists read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                const auto &playlists = res.value->playlists;
                const int total = static_cast<int>(playlists.size());
                const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
                Json out{
                    {"revision", static_cast<qint64>(revision)},
                    {"total_count", total},
                    {"offset", start},
                    {"limit", limit},
                };
                fillBoundedPlaylistReplyArray(out, "playlists", total, start, maxEnd, pageEnv,
                                              [&playlists](int i) {
                                                  return playlistSummaryToJson(playlists.at(i), 0, /*isCore=*/true);
                                              });
                reply(std::move(out));
            });
        return Json::object();
    }

    std::vector<Playlist> pls;
    if (m_core.m_playlistDb != nullptr) {
        pls = m_core.m_playlistDb->playlists();
    }
    const int total = static_cast<int>(pls.size());
    const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
    std::unordered_map<std::int64_t, std::vector<PlaylistItem>> itemsMap;
    if (m_core.m_playlistDb != nullptr && start < maxEnd) {
        std::vector<std::int64_t> ids;
        ids.reserve(static_cast<std::size_t>(maxEnd - start));
        for (int i = start; i < maxEnd; ++i) ids.push_back(pls.at(static_cast<std::size_t>(i)).id);
        itemsMap = m_core.m_playlistDb->itemsForPlaylists(ids);
    }
    Json out{
        {"revision", static_cast<qint64>(m_playlistsRevision)},
        {"total_count", total},
        {"offset", start},
        {"limit", limit},
    };
    fillBoundedPlaylistReplyArray(out, "playlists", total, start, maxEnd, pageEnv,
                                  [&pls, &itemsMap](int i) {
                                      const Playlist &pl = pls.at(static_cast<std::size_t>(i));
                                      qint64 totalMs = 0;
                                      if (const auto it = itemsMap.find(pl.id); it != itemsMap.end()) {
                                          for (const PlaylistItem &item : it->second) {
                                              totalMs += std::max<qint64>(0, item.durationMs);
                                          }
                                      }
                                      return playlistSummaryToJson(pl, totalMs, /*isCore=*/false);
                                  });
    return out;
}

// A collection revision alone cannot distinguish two orders returned across an
// asynchronous read. Bind the displayed playlist and its complete ordered IDs.
static QString playlistBasis(const Playlist &playlist, const QVector<PlaylistItem> &items)
{
    Json order = Json::array({playlist.id, playlist.coreId});
    for (const auto &item : items)
        order.push_back(playlist.coreId.empty() ? Json(item.id) : Json(item.occurrenceId));
    return sha256HexQ(muzaiten::native::dumpJsonSafe(order));
}

Json RuntimeIpcV2::handlePlaylistTracks(const Json &args)
{
    const qint64 id = jsonqt::int64Field(args, "id", 0);
    const QString coreId = jsonqt::qstr(args, "core_id");
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("playlist-tracks requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);
    const PlaylistPageEnvelope pageEnv = capturePlaylistPageEnvelope(m_core.m_ipc);

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [this, ctx, id, coreId, offset, limit, pageEnv, revision = m_playlistsRevision,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? QStringLiteral("Playlist read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                const std::string coreIdStd = coreId.toStdString();
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreIdStd.empty() && pl.coreId == coreIdStd) || (id > 0 && pl.id == id)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                const auto items = res.value->items.value(found->id);
                qint64 totalMs = 0;
                for (const PlaylistItem &it : items) totalMs += std::max<qint64>(0, it.durationMs);
                const int total = static_cast<int>(items.size());
                const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
                Json out{
                    {"revision", static_cast<qint64>(revision)},
                    {"playlist_basis", jsonqt::jstr(playlistBasis(*found, items))},
                    {"playlist", playlistSummaryToJson(*found, totalMs, /*isCore=*/true)},
                    {"total_count", total},
                    {"offset", start},
                    {"limit", limit},
                };
                QVector<Track> sliceTracks;
                sliceTracks.reserve(std::max(0, maxEnd - start));
                for (int i = start; i < maxEnd; ++i) {
                    const PlaylistItem &it = items.at(i);
                    Track track = res.value->tracks.value(QString::fromStdString(it.occurrenceId));
                    if (track.path.empty()) {
                        track.path = it.trackPath;
                        track.title = it.titleSnapshot;
                        track.artistName = it.artistSnapshot;
                        track.albumTitle = it.albumSnapshot;
                        track.durationMs = it.durationMs;
                        track.rating0To100 = it.fileRating0To100;
                        track.effectiveRating0To100 = it.effectiveRating0To100;
                    }
                    sliceTracks.push_back(std::move(track));
                }
                m_core.hydrateExtensionTracks(sliceTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false);
                fillBoundedPlaylistReplyArray(out, "items", total, start, maxEnd, pageEnv,
                                              [this, &items, &sliceTracks, start](int i) {
                                                  return playlistTrackJson(items.at(i), serializeTrack(sliceTracks.at(i - start)));
                                              });
                reply(std::move(out));
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const std::vector<PlaylistItem> itemsVec = m_core.m_playlistDb->items(id);
    const QVector<PlaylistItem> items(itemsVec.begin(), itemsVec.end());
    qint64 totalMs = 0;
    std::vector<std::string> paths;
    paths.reserve(itemsVec.size());
    for (const PlaylistItem &it : itemsVec) {
        totalMs += std::max<qint64>(0, it.durationMs);
        paths.push_back(it.trackPath);
    }
    const std::vector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
    const int total = static_cast<int>(items.size());
    const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
    Playlist summary = pl;
    summary.itemCount = total;
    Json out{
        {"revision", static_cast<qint64>(m_playlistsRevision)},
        {"playlist_basis", jsonqt::jstr(playlistBasis(pl, items))},
        {"playlist", playlistSummaryToJson(summary, totalMs, /*isCore=*/false)},
        {"total_count", total},
        {"offset", start},
        {"limit", limit},
    };
    QVector<Track> sliceTracks;
    sliceTracks.reserve(std::max(0, maxEnd - start));
    for (int i = start; i < maxEnd; ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (static_cast<std::size_t>(i) < resolved.size()
                       && !resolved.at(static_cast<std::size_t>(i)).path.empty())
            ? resolved.at(static_cast<std::size_t>(i))
            : Track{};
        if (track.path.empty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
            track.rating0To100 = it.fileRating0To100;
            track.effectiveRating0To100 = it.effectiveRating0To100;
        }
        sliceTracks.push_back(std::move(track));
    }
    m_core.hydrateExtensionTracks(sliceTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false);
    fillBoundedPlaylistReplyArray(out, "items", total, start, maxEnd, pageEnv,
                                  [this, &items, &sliceTracks, start](int i) {
                                      return playlistTrackJson(items.at(i), serializeTrack(sliceTracks.at(i - start)));
                                  });
    return out;
}

void RuntimeIpcV2::readPlaylistAlbums(const Json &args, bool create,
    std::function<void(const QVector<Track> &, std::optional<std::uint64_t>)> apply, IpcServer::Reply reject)
{
    using namespace Qt::StringLiterals;
    const auto current = [this, args, create] {
        return jsonqt::qstr(args, "store_generation") == m_core.ipcStoreGeneration()
            && jsonqt::int64Field(args, "library_revision", -1) == static_cast<qint64>(m_libraryRevision)
            && (create || jsonqt::int64Field(args, "playlists_revision", -1) == static_cast<qint64>(m_playlistsRevision));
    };
    const Json keys = jsonqt::fieldArray(args, "albums");
    const Json artists = jsonqt::fieldArray(args, "album_artists");
    if (keys.empty() || keys.size() != artists.size() || jsonqt::hasField(args, "paths") || jsonqt::hasField(args, "tracks")
        || jsonqt::hasField(args, "items")) {
        reject(makeError(u"Supply complete album selections"_s, u"invalid-request"_s));
        return;
    }
    const bool core = bool(m_core.m_selectedHistory);
    QStringList albums;
    QSet<QPair<QString, QString>> seen;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const QString key = jsonqt::qstrVal(keys.at(i));
        const QString artist = jsonqt::qstrVal(artists.at(i));
        const auto identity = qMakePair(key, core ? QString{} : artist);
        if (key.isEmpty() || key.contains(QChar::Null) || !artists.at(i).is_string() || artist.contains(QChar::Null)
            || seen.contains(identity)) {
            reject(makeError(u"Invalid or duplicate album selection"_s, u"invalid-request"_s));
            return;
        }
        seen.insert(identity);
        albums.append(key);
    }
    if (!current()) {
        reject(makeError(u"Library or playlist changed. Select again."_s, u"stale-selection"_s));
        return;
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    auto finish = [ctx, current, apply, reject](Async::Result<LibraryReader::CatalogueRows> result) {
        if (!result.ok() || !result.value || result.value->tracks.isEmpty() || !current()) {
            reject(makeError(u"Album selection is incomplete or changed. Select again."_s, u"stale-selection"_s));
            return;
        }
        apply(result.value->tracks, result.value->frontier);
    };
    auto *reader = ensureLibraryReader();
    if (core) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::PlaylistEditions;
        query.albums = albums;
        query.oneFilePerSlot = true;
        query.showPlaceholders = m_core.m_state->setting("scan.guessedPlaceholders", "0") == "1";
        reader->localCatalogue(ctx->token(), 1, std::move(query), std::move(finish));
        return;
    }
    reader->read(ctx->token(), 1, [albums, artists](LibraryReader::Stores &stores) {
        LibraryReader::CatalogueRows rows;
        QHash<QPair<QString, QString>, QVector<Track>> groups;
        for (const auto &track : stores.library.allTracks(jsonqt::stdListFromQStrList(albums))) {
            if (track.path.empty()) return LibraryReader::CatalogueRows{};
            groups[{QString::fromStdString(track.albumTitle), QString::fromStdString(track.albumArtistName)}].append(track);
        }
        for (qsizetype i = 0; i < albums.size(); ++i) {
            const auto group = groups.constFind({albums.at(i), jsonqt::qstrVal(artists.at(static_cast<std::size_t>(i)))});
            if (group == groups.cend()) return LibraryReader::CatalogueRows{};
            rows.tracks += *group;
        }
        return rows;
    }, std::move(finish));
}

bool RuntimeIpcV2::parsePlaylistAddInputs(const Json &args, QVector<PlaylistTrackInput> &out, QString &errorOut)
{
    using namespace Qt::StringLiterals;
    out.clear();
    const bool hasPaths = jsonqt::hasField(args, "paths");
    const bool hasItems = jsonqt::hasField(args, "items");
    const bool hasTracks = jsonqt::hasField(args, "tracks");
    if (hasPaths && !jsonqt::fieldValue(args, "paths").is_array()) {
        errorOut = u"Invalid playlist paths"_s;
        return false;
    }
    if (hasItems && !jsonqt::fieldValue(args, "items").is_array()) {
        errorOut = u"Invalid playlist items"_s;
        return false;
    }
    if (hasTracks && !jsonqt::fieldValue(args, "tracks").is_array()) {
        errorOut = u"Invalid playlist tracks"_s;
        return false;
    }
    if (hasItems && hasTracks) {
        errorOut = u"Supply either items or tracks, not both"_s;
        return false;
    }

    const auto parseStructuredArray = [&](const Json &arr) -> bool {
        out.reserve(static_cast<qsizetype>(arr.size()));
        for (const auto &value : arr) {
            if (!value.is_object()) {
                errorOut = u"Each playlist item must be an object"_s;
                return false;
            }
            const Json *pathVal = jsonqt::findField(value, "path");
            if (!pathVal || !pathVal->is_string()) {
                errorOut = u"Invalid playlist path"_s;
                return false;
            }
            PlaylistTrackInput entry;
            entry.path = jsonqt::qstrVal(*pathVal);
            if (entry.path.isEmpty() || entry.path.contains(QChar::Null)) {
                errorOut = u"Invalid playlist path"_s;
                return false;
            }
            entry.isExtension = isExtensionMedia(entry.path.toStdString());
            if (entry.isExtension && !MediaRef::fromUri(entry.path.toStdString())) {
                errorOut = u"Invalid extension media URI"_s;
                return false;
            }
            entry.extensionConnectionId = jsonqt::qstr(value, "extension_connection_id");
            if (entry.extensionConnectionId.isEmpty())
                entry.extensionConnectionId = jsonqt::qstr(value, "connection_id");
            entry.recordingId = jsonqt::qstr(value, "recording_id");
            entry.listingId = jsonqt::qstr(value, "listing_id");
            entry.title = jsonqt::qstr(value, "title");
            entry.artist = jsonqt::qstr(value, "artist");
            entry.album = jsonqt::qstr(value, "album");
            if (jsonqt::hasField(value, "duration_ms")) {
                entry.durationMs = std::max<qint64>(0, jsonqt::int64Field(value, "duration_ms", 0));
            } else if (jsonqt::hasField(value, "duration_sec")) {
                entry.durationMs = std::max<qint64>(0, static_cast<qint64>(jsonqt::doubleField(value, "duration_sec", 0.0) * 1000.0));
            }
            const Json *catPtr = jsonqt::findField(value, "catalogue");
            const Json &catObj = (catPtr && catPtr->is_object()) ? *catPtr : value;
            const QString routeText = jsonqt::hasField(catObj, "route_id")
                ? jsonqt::qstr(catObj, "route_id")
                : jsonqt::qstr(catObj, "catalogue_route");
            const qint64 serialVal = jsonqt::hasField(catObj, "serial")
                ? jsonqt::int64Field(catObj, "serial", 0)
                : jsonqt::int64Field(catObj, "catalogue_serial", 0);
            if (!routeText.isEmpty() && serialVal > 0) {
                const QString parsedRoute = parseCanonicalUuid(routeText);
                if (!parsedRoute.isEmpty()) {
                    entry.catalogueRouteId = parsedRoute;
                    entry.catalogueSerial = static_cast<quint64>(serialVal);
                    entry.hasCatalogueCoords = true;
                    entry.catalogueDetail = jsonqt::hasField(catObj, "detail")
                        ? jsonqt::boolField(catObj, "detail", false)
                        : jsonqt::boolField(catObj, "catalogue_detail", false);
                    const Json *rowVal = jsonqt::hasField(catObj, "row")
                        ? jsonqt::findField(catObj, "row")
                        : jsonqt::findField(catObj, "catalogue_row");
                    if (rowVal && rowVal->is_number()) {
                        const qint64 rowIdx = jsonqt::int64Val(*rowVal, -1);
                        if (rowIdx >= 0) entry.catalogueRow = static_cast<qsizetype>(rowIdx);
                    }
                }
            }
            out.push_back(std::move(entry));
        }
        return true;
    };

    if (hasItems || hasTracks) {
        const Json structured = jsonqt::fieldArray(args, hasItems ? "items" : "tracks");
        if (!parseStructuredArray(structured)) return false;
        if (hasPaths) {
            const Json pathsArr = jsonqt::fieldArray(args, "paths");
            if (static_cast<qsizetype>(pathsArr.size()) != out.size()) {
                errorOut = u"Playlist paths and items count mismatch"_s;
                return false;
            }
            for (std::size_t i = 0; i < pathsArr.size(); ++i) {
                if (!pathsArr.at(i).is_string() || jsonqt::qstrVal(pathsArr.at(i)) != out.at(static_cast<qsizetype>(i)).path) {
                    errorOut = u"Playlist paths and items mismatch"_s;
                    return false;
                }
            }
        }
        return true;
    }

    if (hasPaths) {
        const Json pathsArr = jsonqt::fieldArray(args, "paths");
        out.reserve(static_cast<qsizetype>(pathsArr.size()));
        for (const auto &value : pathsArr) {
            if (!value.is_string()) {
                errorOut = u"Invalid playlist paths"_s;
                return false;
            }
            const QString path = jsonqt::qstrVal(value);
            if (path.isEmpty() || path.contains(QChar::Null)) {
                errorOut = u"Invalid playlist paths"_s;
                return false;
            }
            PlaylistTrackInput entry;
            entry.path = path;
            entry.isExtension = isExtensionMedia(path.toStdString());
            if (entry.isExtension && !MediaRef::fromUri(path.toStdString())) {
                errorOut = u"Invalid extension media URI"_s;
                return false;
            }
            out.push_back(std::move(entry));
        }
        return true;
    }
    return true;
}

RuntimeIpcV2::ResolvedPlaylistExtensionCandidate
RuntimeIpcV2::buildExtensionPlaylistCandidate(const PlaylistTrackInput &input) const
{
    ResolvedPlaylistExtensionCandidate out;
    const std::string inputPathStd = input.path.toStdString();
    const auto targetRef = MediaRef::fromUri(inputPathStd);
    const auto routing = m_core.serviceRouting();

    auto matchesTarget = [&](const std::string &candidatePath) {
        if (candidatePath == inputPathStd) return true;
        if (!targetRef) return false;
        const auto candRef = MediaRef::fromUri(candidatePath);
        return candRef && candRef->extensionId == targetRef->extensionId && candRef->item == targetRef->item;
    };

    if (input.hasCatalogueCoords) {
        const auto routeIt = m_catalogueRoutes.constFind(input.catalogueRouteId);
        if (routeIt != m_catalogueRoutes.cend()) {
            const CatalogueRouteState &route = routeIt.value();
            const auto tryResult = [&](const std::optional<ExtensionCatalogue::Result> &resOpt, quint64 resSerial,
                                       Async::RequestId resRequestId, bool isDetail) -> bool {
                if (!resOpt || resSerial != input.catalogueSerial) return false;
                const ExtensionCatalogue::Result &res = *resOpt;
                const ExtensionCatalogue::Item *catItem = nullptr;
                if (isDetail && input.catalogueRow) {
                    if (*input.catalogueRow >= 0 && *input.catalogueRow < res.detailItems.size())
                        catItem = &res.detailItems.at(*input.catalogueRow);
                } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content);
                           page && input.catalogueRow) {
                    if (*input.catalogueRow >= 0 && *input.catalogueRow < page->items.size())
                        catItem = &page->items.at(*input.catalogueRow);
                } else if (!input.catalogueRow) {
                    catItem = std::get_if<ExtensionCatalogue::Item>(&res.content);
                }
                if (!catItem) return false;
                auto projected = ExtensionCatalogue::projectTrackFromItem(
                    res.session.extension, res.session.connection.id, routing.get(), *catItem,
                    /*requireDeliverable=*/false);
                if (!projected || !matchesTarget(projected->path)) return false;
                out.track = std::move(*projected);
                if (resRequestId > 0) {
                    out.catalogueSelection = ExtensionCatalogue::ObservationSelection{
                        input.catalogueRouteId,
                        input.catalogueSerial,
                        resRequestId,
                        input.catalogueRow,
                        ExtensionCatalogue::Detail{catItem->source.ref, catItem->kind},
                    };
                }
                return true;
            };
            bool matched = false;
            if (input.catalogueDetail) {
                matched = tryResult(route.lastDetailResult, route.lastDetailSerial, route.lastDetailRequestId, true)
                    || tryResult(route.lastPageResult, route.lastPageSerial, route.lastPageRequestId, false);
            } else {
                matched = tryResult(route.lastPageResult, route.lastPageSerial, route.lastPageRequestId, false)
                    || tryResult(route.lastDetailResult, route.lastDetailSerial, route.lastDetailRequestId, true);
            }
            (void)matched;
        }
    }

    if (out.track.path.empty()) {
        if (auto cached = findCachedExtensionTrack(input.path, input.extensionConnectionId)) {
            out.track = std::move(*cached);
        }
    }

    if (out.track.path.empty() && m_core.m_player != nullptr) {
        const std::string inputConnStd = input.extensionConnectionId.toStdString();
        for (const Track &queued : m_core.m_player->queue()) {
            if (!matchesTarget(queued.path)) continue;
            if (!inputConnStd.empty() && !queued.extensionConnectionId.empty()
                && queued.extensionConnectionId != inputConnStd)
                continue;
            out.track = queued;
            break;
        }
    }

    if (out.track.path.empty()) {
        out.track.path = inputPathStd;
    }
    if (!input.extensionConnectionId.isEmpty() && out.track.extensionConnectionId.empty()
        && !out.track.isPublicExtensionListing()) {
        out.track.extensionConnectionId = input.extensionConnectionId.toStdString();
    }
    if (out.track.title.empty() && !input.title.isEmpty()) out.track.title = input.title.toStdString();
    if (out.track.artistName.empty() && !input.artist.isEmpty()) out.track.artistName = input.artist.toStdString();
    if (out.track.albumTitle.empty() && !input.album.isEmpty()) out.track.albumTitle = input.album.toStdString();
    if (out.track.durationMs <= 0 && input.durationMs > 0) out.track.durationMs = input.durationMs;
    if (out.track.title.empty() && targetRef) out.track.title = targetRef->item;
    if (!input.recordingId.isEmpty() && (!out.track.localCatalogue || out.track.localCatalogue->recording.empty())) {
        if (!out.track.localCatalogue) out.track.localCatalogue.emplace();
        out.track.localCatalogue->recording = input.recordingId.toStdString();
    }
    if (!input.listingId.isEmpty() && out.track.extensionListingId.empty()) {
        out.track.extensionListingId = input.listingId.toStdString();
    }
    return out;
}

void RuntimeIpcV2::resolveCorePlaylistInputs(
    QVector<PlaylistTrackInput> inputs,
    std::function<void(QVector<Track>, std::optional<std::uint64_t>, bool admittedExtension)> done,
    std::function<void(Json)> reject)
{
    if (inputs.isEmpty()) {
        done({}, std::nullopt, false);
        return;
    }
    struct ResolveState {
        QVector<PlaylistTrackInput> inputs;
        QVector<qsizetype> localIndices;
        QStringList localPaths;
        QVector<qsizetype> extIndices;
        QVector<Track> resolved;
        std::optional<std::uint64_t> frontier;
        bool admittedAnyExtension = false;
        std::function<void(QVector<Track>, std::optional<std::uint64_t>, bool)> done;
        std::function<void(Json)> reject;
    };
    auto state = std::make_shared<ResolveState>();
    state->inputs = std::move(inputs);
    state->resolved.resize(state->inputs.size());
    state->done = std::move(done);
    state->reject = std::move(reject);

    for (qsizetype i = 0; i < state->inputs.size(); ++i) {
        if (state->inputs.at(i).isExtension) {
            state->extIndices.push_back(i);
        } else {
            state->localIndices.push_back(i);
            state->localPaths.push_back(state->inputs.at(i).path);
        }
    }

    auto resolveExtensions = [this, state]() mutable {
        if (state->extIndices.isEmpty()) {
            state->done(std::move(state->resolved), state->frontier, state->admittedAnyExtension);
            return;
        }
        if (!m_core.m_selectedHistory) {
            state->reject(makeError(QStringLiteral("Core store is unavailable")));
            return;
        }

        struct ExtEntry {
            qsizetype outputIndex = 0;
            Track track;
            std::optional<ExtensionCatalogue::ObservationSelection> catalogueSelection;
            bool ready = false;
        };
        auto extEntries = std::make_shared<QVector<ExtEntry>>();
        extEntries->reserve(state->extIndices.size());
        QVector<Track> hydrateBatch;
        hydrateBatch.reserve(state->extIndices.size());
        for (const qsizetype outIdx : state->extIndices) {
            auto cand = buildExtensionPlaylistCandidate(state->inputs.at(outIdx));
            hydrateBatch.push_back(cand.track);
            extEntries->push_back({outIdx, std::move(cand.track), std::move(cand.catalogueSelection), false});
        }
        m_core.hydrateExtensionTracks(hydrateBatch, /*fresherLive=*/false, /*patchLiveQueue=*/false);
        for (qsizetype k = 0; k < extEntries->size(); ++k) {
            (*extEntries)[k].track = std::move(hydrateBatch[k]);
        }

        const auto core = muzaiten::domain::CoreStore::open(m_core.m_selectedHistory->corePath());
        if (!core) {
            state->reject(makeError(QStringLiteral("Core store is unavailable")));
            return;
        }
        const auto isMaterialized = [&](Track &t) -> bool {
            if (!t.localCatalogue || t.localCatalogue->recording.empty()) return false;
            if (!t.extensionListingId.starts_with("listing_")) return false;
            const auto rec = core->find(t.localCatalogue->recording);
            const auto lst = core->find(t.extensionListingId);
            return rec && *rec && (*rec)->kind == "recording"
                && lst && *lst && (*lst)->kind == "listing";
        };

        QVector<qsizetype> catAdmitQueue;
        for (qsizetype k = 0; k < extEntries->size(); ++k) {
            auto &entry = (*extEntries)[k];
            if (isMaterialized(entry.track)) {
                entry.ready = true;
            } else if (entry.catalogueSelection && m_core.m_extensions != nullptr) {
                catAdmitQueue.push_back(k);
            }
        }

        auto finishFallbackAdmit = [this, state, extEntries]() mutable {
            QVector<qsizetype> fallbackIndices;
            QVector<Track> fallbackTracks;
            for (qsizetype k = 0; k < extEntries->size(); ++k) {
                if ((*extEntries)[k].ready) continue;
                Track t = (*extEntries)[k].track;
                // Clear incomplete recording identity so prepareExtensionAdmission
                // creates or resolves both recording and listing IDs.
                if (!t.extensionListingId.starts_with("listing_")) {
                    t.localCatalogue.reset();
                    t.extensionListingId.clear();
                }
                fallbackIndices.push_back(k);
                fallbackTracks.push_back(std::move(t));
            }

            auto finalizeAll = [state, extEntries]() {
                for (qsizetype k = 0; k < extEntries->size(); ++k) {
                    const auto &entry = extEntries->at(k);
                    if (!entry.ready || !entry.track.localCatalogue
                        || entry.track.localCatalogue->recording.empty()
                        || !entry.track.extensionListingId.starts_with("listing_")) {
                        state->reject(makeError(QStringLiteral("Extension track could not be admitted to Core")));
                        return;
                    }
                    state->resolved[entry.outputIndex] = entry.track;
                }
                state->done(std::move(state->resolved),
                            state->admittedAnyExtension ? std::nullopt : state->frontier,
                            state->admittedAnyExtension);
            };

            if (fallbackTracks.isEmpty()) {
                finalizeAll();
                return;
            }

            state->admittedAnyExtension = true;
            m_core.admitExtensionTracks(
                m_alive.token(), std::move(fallbackTracks),
                [this, state, extEntries, fallbackIndices = std::move(fallbackIndices),
                 finalizeAll = std::move(finalizeAll)](AppCore::LocalFileAdmissionResult admitted) mutable {
                    if (!admitted.error.isEmpty()) {
                        state->reject(makeError(admitted.error));
                        return;
                    }
                    if (admitted.items.size() != fallbackIndices.size()) {
                        state->reject(makeError(QStringLiteral("Could not admit extension tracks for playlist")));
                        return;
                    }
                    QVector<Track> rehydrate;
                    rehydrate.reserve(fallbackIndices.size());
                    for (qsizetype i = 0; i < admitted.items.size(); ++i) {
                        const auto &resItem = admitted.items.at(i);
                        if (!resItem.track || !resItem.track->localCatalogue
                            || resItem.track->localCatalogue->recording.empty()
                            || !resItem.track->extensionListingId.starts_with("listing_")) {
                            state->reject(makeError(resItem.error.isEmpty()
                                ? QStringLiteral("Could not admit extension track for playlist")
                                : resItem.error));
                            return;
                        }
                        Track merged = (*extEntries)[fallbackIndices.at(i)].track;
                        merged.localCatalogue = resItem.track->localCatalogue;
                        merged.extensionListingId = resItem.track->extensionListingId;
                        if (resItem.track->extensionListing) merged.extensionListing = resItem.track->extensionListing;
                        if (merged.extensionConnectionId.empty() && !resItem.track->extensionConnectionId.empty()) {
                            merged.extensionConnectionId = resItem.track->extensionConnectionId;
                        }
                        rehydrate.push_back(std::move(merged));
                    }
                    m_core.hydrateExtensionTracks(rehydrate, /*fresherLive=*/false, /*patchLiveQueue=*/false);
                    for (qsizetype i = 0; i < fallbackIndices.size(); ++i) {
                        auto &dst = (*extEntries)[fallbackIndices.at(i)];
                        dst.track = std::move(rehydrate[i]);
                        dst.ready = dst.track.localCatalogue
                            && !dst.track.localCatalogue->recording.empty()
                            && dst.track.extensionListingId.starts_with("listing_");
                    }
                    finalizeAll();
                });
        };

        if (catAdmitQueue.isEmpty()) {
            finishFallbackAdmit();
            return;
        }

        auto queuePtr = std::make_shared<QVector<qsizetype>>(std::move(catAdmitQueue));
        auto cursor = std::make_shared<qsizetype>(0);
        auto stepCat = std::make_shared<std::function<void()>>();
        *stepCat = [this, state, extEntries, queuePtr, cursor, stepCat,
                    finishFallbackAdmit = std::move(finishFallbackAdmit)]() mutable {
            if (*cursor >= queuePtr->size()) {
                *stepCat = nullptr;
                finishFallbackAdmit();
                return;
            }
            const qsizetype entryIdx = queuePtr->at((*cursor)++);
            auto &entry = (*extEntries)[entryIdx];
            if (entry.ready || !entry.catalogueSelection || !m_core.m_extensions) {
                (*stepCat)();
                return;
            }
            ExtensionCatalogue::AdmissionRequest req{*entry.catalogueSelection, mintUuidString()};
            m_core.m_extensions->admitCatalogue(
                std::move(req),
                [this, state, extEntries, entryIdx, stepCat](ExtensionCatalogue::AdmissionResult outcome) mutable {
                    if (outcome && outcome->observation
                        && !outcome->observation->subject.empty()
                        && !outcome->observation->listing.empty()) {
                        state->admittedAnyExtension = true;
                        auto &dst = (*extEntries)[entryIdx];
                        if (!dst.track.localCatalogue) dst.track.localCatalogue.emplace();
                        dst.track.localCatalogue->recording = outcome->observation->subject;
                        dst.track.localCatalogue->observedRecording = dst.track.localCatalogue->recording;
                        dst.track.extensionListingId = outcome->observation->listing;
                        QVector<Track> one{dst.track};
                        m_core.hydrateExtensionTracks(one, /*fresherLive=*/false, /*patchLiveQueue=*/false);
                        dst.track = std::move(one.front());
                        dst.ready = dst.track.localCatalogue
                            && !dst.track.localCatalogue->recording.empty()
                            && dst.track.extensionListingId.starts_with("listing_");
                    }
                    if (*stepCat) (*stepCat)();
                });
        };
        (*stepCat)();
    };

    if (state->localPaths.isEmpty()) {
        resolveExtensions();
        return;
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->localPlaylistFiles(
        ctx->token(), 1, state->localPaths, LibraryReader::PlaylistLookup::Occurrences,
        [ctx, state, resolveExtensions = std::move(resolveExtensions)](
            Async::Result<QVector<Track>> res, std::uint64_t frontier) mutable {
            if (!res.ok() || !res.value || res.value->size() != state->localIndices.size()) {
                state->reject(makeError(res.error.message.empty()
                    ? QStringLiteral("Invalid playlist paths") : QString::fromStdString(res.error.message)));
                return;
            }
            for (qsizetype i = 0; i < state->localIndices.size(); ++i) {
                state->resolved[state->localIndices.at(i)] = std::move((*res.value)[i]);
            }
            state->frontier = frontier;
            resolveExtensions();
        });
}

bool RuntimeIpcV2::resolveLegacyPlaylistInputs(const QVector<PlaylistTrackInput> &inputs, bool strictLocalFiles,
                                               QVector<Track> &out, QString &errorOut) const
{
    out.clear();
    out.resize(inputs.size());
    QVector<qsizetype> localIndices;
    QStringList localPaths;
    QVector<qsizetype> extIndices;
    for (qsizetype i = 0; i < inputs.size(); ++i) {
        if (inputs.at(i).isExtension) {
            extIndices.push_back(i);
        } else {
            localIndices.push_back(i);
            localPaths.push_back(inputs.at(i).path);
        }
    }

    if (!localPaths.isEmpty()) {
        const auto sources = m_core.radioSources();
        const std::vector<Track> dbTracks = m_core.m_database
            ? m_core.m_database->tracksForPaths(jsonqt::stdListFromQStrList(localPaths))
            : std::vector<Track>{};
        for (qsizetype i = 0; i < localIndices.size(); ++i) {
            const qsizetype outIdx = localIndices.at(i);
            const auto &in = inputs.at(outIdx);
            if (strictLocalFiles) {
                if (!in.path.startsWith(u'/') || !pathIsFileQ(in.path) || !pathIsReadableQ(in.path)) {
                    errorOut = QStringLiteral("Playlist track is unavailable");
                    return false;
                }
                Track t = m_core.ipcPathTrack(sources, in.path);
                if (t.path != in.path.toStdString()) {
                    errorOut = QStringLiteral("Playlist track is unavailable");
                    return false;
                }
                out[outIdx] = std::move(t);
            } else {
                Track t = (static_cast<std::size_t>(i) < dbTracks.size()
                           && !dbTracks.at(static_cast<std::size_t>(i)).path.empty())
                    ? dbTracks.at(static_cast<std::size_t>(i))
                    : Track{};
                if (t.path.empty()) {
                    const QString absPath = absoluteFilePathQ(in.path);
                    t.path = absPath.toStdString();
                    t.title = (in.title.isEmpty() ? completeBaseNameQ(absPath) : in.title).toStdString();
                    t.artistName = in.artist.toStdString();
                    t.albumTitle = in.album.toStdString();
                    t.durationMs = in.durationMs;
                }
                out[outIdx] = std::move(t);
            }
        }
    }

    if (!extIndices.isEmpty()) {
        QVector<Track> extTracks;
        extTracks.reserve(extIndices.size());
        for (const qsizetype outIdx : extIndices) {
            extTracks.push_back(buildExtensionPlaylistCandidate(inputs.at(outIdx)).track);
        }
        m_core.hydrateExtensionTracks(extTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false);
        for (qsizetype i = 0; i < extIndices.size(); ++i) {
            out[extIndices.at(i)] = std::move(extTracks[i]);
        }
    }
    return true;
}

Json RuntimeIpcV2::enrichObservedAddArgs(const Json &args) const
{
    using namespace Qt::StringLiterals;
    if (jsonqt::qstr(args, "action") != u"add"_s
        || jsonqt::hasField(args, "queue_index") || jsonqt::hasField(args, "source_id")) {
        return args;
    }
    const bool hasDirect = jsonqt::hasField(args, "items") || jsonqt::hasField(args, "tracks")
        || jsonqt::hasField(args, "paths") || jsonqt::hasField(args, "track") || jsonqt::hasField(args, "path");
    if (!hasDirect) return args;

    Json normalized = args;
    if (jsonqt::hasField(args, "track") && !jsonqt::hasField(args, "items") && !jsonqt::hasField(args, "tracks")) {
        normalized["items"] = Json::array({jsonqt::fieldValue(args, "track")});
        normalized.erase("track");
    } else if (jsonqt::hasField(args, "path") && !jsonqt::hasField(args, "paths")
               && !jsonqt::hasField(args, "items") && !jsonqt::hasField(args, "tracks")) {
        normalized["paths"] = Json::array({jsonqt::fieldValue(args, "path")});
        normalized.erase("path");
    }

    QVector<PlaylistTrackInput> inputs;
    QString err;
    if (!parsePlaylistAddInputs(normalized, inputs, err) || inputs.isEmpty()) {
        return args;
    }

    QVector<Track> resolved(inputs.size());
    QVector<qsizetype> extIndices;
    QVector<qsizetype> localIndices;
    QStringList localPaths;
    for (qsizetype i = 0; i < inputs.size(); ++i) {
        if (inputs.at(i).isExtension) {
            extIndices.push_back(i);
        } else {
            localIndices.push_back(i);
            localPaths.push_back(inputs.at(i).path);
        }
    }
    if (!extIndices.isEmpty()) {
        QVector<Track> batch;
        batch.reserve(extIndices.size());
        for (const qsizetype idx : extIndices) {
            batch.push_back(buildExtensionPlaylistCandidate(inputs.at(idx)).track);
        }
        m_core.hydrateExtensionTracks(batch, /*fresherLive=*/false, /*patchLiveQueue=*/false);
        for (qsizetype k = 0; k < extIndices.size(); ++k) {
            resolved[extIndices.at(k)] = std::move(batch[k]);
        }
    }
    if (!localPaths.isEmpty()) {
        const auto sources = m_core.radioSources();
        for (qsizetype k = 0; k < localIndices.size(); ++k) {
            const qsizetype idx = localIndices.at(k);
            const auto &in = inputs.at(idx);
            Track t = m_core.ipcPathTrack(sources, in.path);
            if (t.path.empty()) {
                t.path = in.path.toStdString();
                t.title = (in.title.isEmpty() ? completeBaseNameQ(in.path) : in.title).toStdString();
                t.artistName = in.artist.toStdString();
                t.albumTitle = in.album.toStdString();
                t.durationMs = in.durationMs;
            }
            resolved[idx] = std::move(t);
        }
    }

    Json enriched = Json::array();
    for (const Track &t : resolved) {
        Json obj{
            {"path", t.path},
            {"title", t.title},
            {"artist", t.artistName},
            {"album", t.albumTitle},
            {"duration_ms", t.durationMs},
        };
        if (!t.extensionConnectionId.empty()) obj["extension_connection_id"] = t.extensionConnectionId;
        if (t.localCatalogue && !t.localCatalogue->recording.empty())
            obj["recording_id"] = t.localCatalogue->recording;
        if (!t.extensionListingId.empty()) obj["listing_id"] = t.extensionListingId;
        if (t.extensionListing) {
            obj["extension_service"] = t.extensionListing->service;
            obj["extension_key"] = t.extensionListing->key;
            obj["extension_owner"] = t.extensionListing->ownerExtension;
            obj["extension_account_scoped"] = t.extensionListing->accountScoped;
        }
        enriched.push_back(std::move(obj));
    }
    Json out = args;
    out.erase("tracks");
    out.erase("paths");
    out.erase("track");
    out.erase("path");
    out["items"] = std::move(enriched);
    return out;
}

Json RuntimeIpcV2::handlePlaylistCreate(const Json &args)
{
    const QString name = jsonqt::qstr(args, "name").trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-create needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    const QString comment = jsonqt::qstr(args, "comment");
    const bool editions = jsonqt::hasField(args, "albums") || jsonqt::hasField(args, "album_artists");
    if (editions && !m_core.m_selectedHistory) {
        if (!m_core.m_playlistDb) return makeError(QStringLiteral("Playlist store is unavailable"));
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        readPlaylistAlbums(args, true, [this, permit, name, comment, reply](const QVector<Track> &tracks, auto) {
            if (!*permit) return;
            auto &db = *m_core.m_playlistDb;
            std::vector<PlaylistItem> items;
            items.reserve(static_cast<std::size_t>(tracks.size()));
            for (const auto &track : tracks) items.push_back(playlistItemFromTrack(track));
            if (!db.beginBatch()) {
                reply(makeError(QString::fromStdString(db.lastError())));
                return;
            }
            const auto id = db.createPlaylist(name.toStdString(), comment.toStdString());
            if (!id || db.appendItems(id, items).size() != items.size() || !db.commitBatch()) {
                const auto error = QString::fromStdString(db.lastError());
                db.rollbackBatch();
                reply(makeError(error));
                return;
            }
            notifyPlaylistsChanged();
            reply(Json{{"id", id}, {"name", jsonqt::jstr(name)}, {"comment", jsonqt::jstr(comment)},
                       {"added", static_cast<int>(tracks.size())}, {"is_core", false}});
        }, reply);
        return Json::object();
    }
    if (m_core.m_selectedHistory) {
        if (!m_core.m_catalogueOwner) return makeError(QStringLiteral("Playlist store is unavailable"));
        QVector<PlaylistTrackInput> inputs;
        QString parseErr;
        if (!editions && !parsePlaylistAddInputs(args, inputs, parseErr))
            return makeError(parseErr.isEmpty() ? QStringLiteral("Invalid playlist paths") : parseErr,
                             QStringLiteral("invalid-request"));
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        auto submitCreate = [this, name, comment, sharedReply, permit](const QVector<Track> &tracks, std::optional<std::uint64_t> frontier) mutable {
            using namespace muzaiten::domain;
            if (!*permit) return;
            CreatePlaylist cmd;
            cmd.name = name.toStdString();
            cmd.description = comment.toStdString();
            for (const Track &t : tracks) {
                cmd.occurrences.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
            }
            const auto cmdId = mintUuidString().toStdString();
            const auto sent = m_core.m_catalogueOwner->submit(
                m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, frontier},
                [this, name, comment, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                    if (!*sharedReply) return;
                    if (!out) {
                        (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                        return;
                    }
                    notifyPlaylistsChanged();
                    (*sharedReply)(Json{
                        {"core_id", out->playlistId.value_or("")},
                        {"name", jsonqt::jstr(name)},
                        {"comment", jsonqt::jstr(comment)},
                        {"added", static_cast<int>(out->occurrenceIds.size())},
                        {"is_core", true},
                    });
                });
            if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        };
        if (editions) {
            readPlaylistAlbums(args, true, std::move(submitCreate), *sharedReply);
        } else if (inputs.isEmpty()) {
            submitCreate({}, std::nullopt);
        } else {
            resolveCorePlaylistInputs(
                std::move(inputs),
                [submitCreate = std::move(submitCreate)](QVector<Track> tracks, std::optional<std::uint64_t> frontier, bool) mutable {
                    submitCreate(tracks, frontier);
                },
                [sharedReply](Json err) mutable {
                    if (*sharedReply) (*sharedReply)(std::move(err));
                });
        }
        return Json::object();
    }

    QVector<PlaylistTrackInput> inputs;
    QString parseErr;
    if (!parsePlaylistAddInputs(args, inputs, parseErr)) {
        return makeError(parseErr.isEmpty() ? QStringLiteral("Invalid playlist paths") : parseErr,
                         QStringLiteral("invalid-request"));
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    QVector<Track> resolvedTracks;
    if (!inputs.isEmpty() && !resolveLegacyPlaylistInputs(inputs, /*strictLocalFiles=*/false, resolvedTracks, parseErr)) {
        return makeError(parseErr.isEmpty() ? QStringLiteral("Invalid playlist tracks") : parseErr);
    }
    const qint64 id = m_core.m_playlistDb->createPlaylist(name.toStdString(), comment.toStdString());
    if (id == 0) {
        return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
    }
    int added = 0;
    if (!resolvedTracks.isEmpty()) {
        std::vector<PlaylistItem> items;
        items.reserve(static_cast<std::size_t>(resolvedTracks.size()));
        for (const Track &t : resolvedTracks) {
            items.push_back(playlistItemFromTrack(t));
        }
        added = static_cast<int>(m_core.m_playlistDb->appendItems(id, items).size());
    }
    notifyPlaylistsChanged();
    return Json{
        {"id", id},
        {"name", jsonqt::jstr(name)},
        {"comment", jsonqt::jstr(comment)},
        {"added", added},
        {"is_core", false},
    };
}

Json RuntimeIpcV2::handlePlaylistRename(const Json &args)
{
    const qint64 id = jsonqt::int64Field(args, "id", 0);
    const QString coreId = jsonqt::qstr(args, "core_id");
    const QString name = jsonqt::qstr(args, "name").trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-rename needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    if (jsonqt::hasField(args, "comment") && jsonqt::boolField(args, "truncated", false)) {
        return makeError(QStringLiteral("Refusing to overwrite a comment from a truncated copy"),
                         QStringLiteral("truncated-comment"));
    }

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-rename in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.name = name.toStdString();
        if (jsonqt::hasField(args, "comment")) {
            cmd.description = jsonqt::qstr(args, "comment").toStdString();
        }
        const auto cmdId = mintUuidString().toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, name, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)(Json{
                    {"core_id", jsonqt::jstr(coreId)},
                    {"name", jsonqt::jstr(name)},
                    {"renamed", true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-rename requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->renamePlaylist(id, name.toStdString())) {
        return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
    }
    if (jsonqt::hasField(args, "comment")) {
        m_core.m_playlistDb->setPlaylistComment(id, jsonqt::qstr(args, "comment").toStdString());
    }
    notifyPlaylistsChanged();
    return Json{
        {"id", id},
        {"name", jsonqt::jstr(name)},
        {"renamed", true},
    };
}

Json RuntimeIpcV2::handlePlaylistDelete(const Json &args)
{
    const qint64 id = jsonqt::int64Field(args, "id", 0);
    const QString coreId = jsonqt::qstr(args, "core_id");

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-delete in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.retire = true;
        const auto cmdId = mintUuidString().toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)(Json{
                    {"core_id", jsonqt::jstr(coreId)},
                    {"deleted", true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-delete requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->deletePlaylist(id)) {
        return makeError(QString::fromStdString(m_core.m_playlistDb->lastError()));
    }
    notifyPlaylistsChanged();
    return Json{
        {"id", id},
        {"deleted", true},
    };
}

Json RuntimeIpcV2::handlePlaylistEdit(const QString &command, const Json &args, const QString &actor)
{
    using namespace muzaiten::domain;
    enum class Action { Add, Remove, Reorder, Match, Comment, Resolve, Missing, Dedupe, Undo, Redo, Export };
    static const QHash<QString, Action> actions{
        {QStringLiteral("playlist-add-items"), Action::Add},
        {QStringLiteral("playlist-remove-items"), Action::Remove},
        {QStringLiteral("playlist-reorder-items"), Action::Reorder},
        {QStringLiteral("playlist-move-items"), Action::Reorder},
        {QStringLiteral("playlist-insert-items"), Action::Add},
        {QStringLiteral("playlist-edit-match"), Action::Match},
        {QStringLiteral("playlist-edit-comment"), Action::Comment},
        {QStringLiteral("playlist-resolve-multi-matches"), Action::Resolve},
        {QStringLiteral("playlist-remove-missing"), Action::Missing},
        {QStringLiteral("playlist-remove-duplicates"), Action::Dedupe},
        {QStringLiteral("playlist-undo"), Action::Undo},
        {QStringLiteral("playlist-redo"), Action::Redo},
        {QStringLiteral("playlist-export"), Action::Export},
    };
    const auto action = actions.value(command);
    const qint64 id = jsonqt::int64Field(args, "id", 0);
    const QString coreId = jsonqt::qstr(args, "core_id");
    const bool core = bool(m_core.m_selectedHistory);
    if ((core && !m_core.m_catalogueOwner) || (!core && !m_core.m_playlistDb))
        return makeError(QStringLiteral("Playlist store is unavailable"));
    if (id <= 0 && (!core || coreId.isEmpty()))
        return makeError(QStringLiteral("A playlist id is required"), QStringLiteral("invalid-request"));

    const qint64 itemId = jsonqt::int64Field(args, "item_id", -1);
    const QString occurrence = jsonqt::qstr(args, "occurrence_id");
    const qint64 index = jsonqt::int64Field(args, "index", -1);
    const QString path = jsonqt::qstr(args, "path");
    const bool clear = jsonqt::boolField(args, "clear", false);
    const Json *comment = jsonqt::findField(args, "comment");
    const bool hasItem = jsonqt::hasField(args, "item_id") || jsonqt::hasField(args, "occurrence_id")
        || jsonqt::hasField(args, "index");
    if ((action == Action::Match && (!hasItem || clear == !path.isEmpty()))
        || (action == Action::Comment && (!comment || !comment->is_string())))
        return makeError(QStringLiteral("Supply an item and a replacement or clear flag, or a comment to edit"), QStringLiteral("invalid-request"));
    if (action == Action::Comment && jsonqt::boolField(args, "truncated", false))
        return makeError(QStringLiteral("Refusing to overwrite a comment from a truncated copy"),
                         QStringLiteral("truncated-comment"));

    const bool editions = action == Action::Add
        && (jsonqt::hasField(args, "albums") || jsonqt::hasField(args, "album_artists"));
    using namespace Qt::StringLiterals;
    const bool insert = command == u"playlist-insert-items"_s;
    const bool guarded = insert || command == u"playlist-move-items"_s;
    const std::string_view anchorKey = core ? "after_occurrence_id" : "after_item_id";
    const std::string_view otherAnchor = core ? "after_item_id" : "after_occurrence_id";
    if (jsonqt::hasField(args, otherAnchor) || jsonqt::hasField(args, anchorKey) != insert ||
        (guarded && (editions || hasItem || core != !coreId.isEmpty() ||
                     jsonqt::hasField(args, core ? "item_ids" : "occurrence_ids"))))
        return makeError(u"Invalid playlist edit target"_s, u"invalid-request"_s);
    const auto current = [this, args, guarded] {
        const auto revision = static_cast<qint64>(m_playlistsRevision);
        return ((!guarded && !jsonqt::hasField(args, "expected_playlist_revision")) ||
                jsonqt::int64Field(args, "expected_playlist_revision", -1) == revision)
            && (!jsonqt::hasField(args, "revision") || jsonqt::int64Field(args, "revision", -1) == revision)
            && ((!guarded && !jsonqt::hasField(args, "store_generation")) ||
                jsonqt::qstr(args, "store_generation") == m_core.ipcStoreGeneration());
    };
    if (editions && (id <= 0 || core != !coreId.isEmpty()))
        return makeError(QStringLiteral("Invalid playlist selection"), QStringLiteral("invalid-request"));
    auto permit = std::make_shared<bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const QString commentText = (comment && comment->is_string()) ? jsonqt::qstrVal(*comment) : QString{};
    auto edit = [=, this](PlaylistUndoState before, std::optional<std::uint64_t> frontier) mutable {
        const auto &playlist = before.playlist;
        if (!*permit || !current() || ((editions || (guarded && jsonqt::hasField(args, "id"))) && playlist.id != id)
            || ((guarded || jsonqt::hasField(args, "playlist_basis"))
                && jsonqt::qstr(args, "playlist_basis") != playlistBasis(playlist, before.items))) {
            reply(makeError(QStringLiteral("Playlist changed"), QStringLiteral("stale-playlist")));
            return;
        }
        const QString key = core ? QString::fromStdString(playlist.coreId) : QString::number(playlist.id);
        if (action == Action::Export) {
            auto format = jsonqt::qstr(args, "format").toLower();
            if (format.isEmpty()) format = suffixLowerQ(path);
            if (!path.startsWith(u'/') || path.contains(QChar::Null)
                || (format != QLatin1String("csv") && format != QLatin1String("m3u8"))) {
                reply(makeError(QStringLiteral("Choose an absolute path and CSV or M3U8"), QStringLiteral("invalid-request")));
                return;
            }
            if (RuntimeIpcV2::pathOverlapsProfile(path, m_core.m_stores.profile())) {
                reply(makeError(QStringLiteral("Refusing to export playlist inside profile storage"),
                                QStringLiteral("invalid-request")));
                return;
            }
            struct stat lst{};
            const bool isSymLink = ::lstat(path.toUtf8().constData(), &lst) == 0 && S_ISLNK(lst.st_mode);
            if (isSymLink || pathIsDirQ(path)) {
                reply(makeError(QStringLiteral("Refusing to overwrite a directory or symbolic link"),
                                QStringLiteral("invalid-request")));
                return;
            }
            const auto encoding = format == QLatin1String("csv") ? PlaylistExport::Format::Csv : PlaylistExport::Format::M3u8;
            std::vector<PlaylistItem> exportItems(before.items.begin(), before.items.end());
            const std::string pathStd = path.toStdString();
            muzaiten::native::ThreadPool::global().submitTo(
                *m_loop, m_alive.token(),
                [pathStd, exportItems = std::move(exportItems), encoding] {
                    return QString::fromStdString(PlaylistExport::write(pathStd, exportItems, encoding));
                },
                [reply](const QString &error) {
                    reply(error.isEmpty() ? Json{{"written", true}} : makeError(error));
                });
            return;
        }

        if (m_playlistEditsPending.contains(key)) {
            reply(makeError(QStringLiteral("Another edit to this playlist is in progress"), QStringLiteral("busy")));
            return;
        }
        const std::string occurrenceStd = occurrence.toStdString();
        const auto target = std::ranges::find_if(before.items, [&](const auto &item) {
            if (!occurrenceStd.empty()) return occurrenceStd == item.occurrenceId;
            if (itemId > 0) return itemId == item.id;
            return index == item.ordinal;
        });
        if (hasItem && target == before.items.end()) {
            reply(makeError(QStringLiteral("Playlist item not found"), QStringLiteral("not-found")));
            return;
        }
        const auto targetIndex = target - before.items.begin();
        qsizetype insertion = before.items.size();
        if (insert) {
            const Json *anchor = jsonqt::findField(args, anchorKey);
            if (before.items.isEmpty()) {
                if (!anchor || !anchor->is_null()) {
                    reply(makeError(u"Playlist anchor is unavailable"_s, u"stale-playlist"_s));
                    return;
                }
            } else {
                qsizetype matches = 0;
                for (qsizetype i = 0; i < before.items.size(); ++i) {
                    const auto &item = before.items.at(i);
                    const bool matchedAnchor = core
                        ? (!item.occurrenceId.empty() && anchor && anchor->is_string()
                           && anchor->get_ref<const std::string &>() == item.occurrenceId)
                        : (item.id > 0 && anchor && anchor->is_number() && muzaiten::native::getInt64(*anchor) == item.id);
                    if (matchedAnchor) {
                        insertion = i + 1;
                        ++matches;
                    }
                }
                if (matches != 1) {
                    reply(makeError(u"Playlist anchor is unavailable"_s, u"stale-playlist"_s));
                    return;
                }
            }
        }
        QStringList paths;
        QVector<PlaylistTrackInput> addInputs;
        QVector<Track> legacyAdd;
        if (action == Action::Add && !editions) {
            QString error;
            if (!parsePlaylistAddInputs(args, addInputs, error)) {
                reply(makeError(error.isEmpty() ? QStringLiteral("Invalid playlist paths") : error,
                                QStringLiteral("invalid-request")));
                return;
            }
            if (addInputs.isEmpty()) {
                reply(makeError(QStringLiteral("No playlist tracks supplied"), QStringLiteral("invalid-request")));
                return;
            }
            if (!core) {
                if (!resolveLegacyPlaylistInputs(addInputs, /*strictLocalFiles=*/insert, legacyAdd, error)) {
                    reply(makeError(error.isEmpty() ? u"Playlist tracks are unavailable"_s : error,
                                    insert ? u"not-found"_s : QString{}));
                    return;
                }
            }
        } else if (action == Action::Match && !clear) {
            paths.push_back(path);
        } else if (action == Action::Resolve) {
            for (const auto &item : before.items)
                if (item.status == PlaylistItemStatus::MultiMatch && !item.candidatePaths.empty())
                    paths.push_back(QString::fromStdString(item.candidatePaths.front()));
        }

        m_playlistEditsPending.insert(key);
        auto finish = [this, key, reply](const Json &response) {
            m_playlistEditsPending.remove(key);
            reply(response);
        };
        auto apply = [=, this, before = std::move(before)](const QVector<Track> &tracks,
                                                           std::optional<std::uint64_t> effectiveFrontier) mutable {
            frontier = effectiveFrontier;
            if (!*permit || !current()) {
                finish(makeError(u"Playlist changed"_s, u"stale-playlist"_s));
                return;
            }
            const auto &pl = before.playlist;
            const auto nativeId = pl.coreId;
            const auto legacyId = pl.id;
            QHash<QString, Track> found;
            if (action == Action::Match || action == Action::Resolve) {
                for (const auto &track : tracks)
                    if (!track.path.empty()) found.insert(QString::fromStdString(track.path), track);
            }
            PlaylistUndoState after = before;
            Json response = core ? Json{{"core_id", pl.coreId}}
                                 : Json{{"id", legacyId}};
            const bool undo = action == Action::Undo;
            const bool redo = action == Action::Redo;
            const auto order = [](const PlaylistUndoState &state) {
                std::vector<std::string> ids;
                for (const auto &item : state.items) ids.push_back(item.occurrenceId);
                return ids;
            };
            const auto sameMatch = [](const PlaylistItem &a, const PlaylistItem &b) {
                return a.trackPath == b.trackPath && a.recordingId == b.recordingId && a.boundSourceId == b.boundSourceId
                    && a.status == b.status && a.candidatePaths == b.candidatePaths && a.titleSnapshot == b.titleSnapshot
                    && a.artistSnapshot == b.artistSnapshot && a.albumSnapshot == b.albumSnapshot
                    && a.durationMs == b.durationMs;
            };
            const auto sameItems = [&](const PlaylistUndoState &a, const PlaylistUndoState &b) {
                if (a.items.size() != b.items.size() || a.playlist.comment != b.playlist.comment) return false;
                for (qsizetype i = 0; i < a.items.size(); ++i) {
                    const auto &x = a.items.at(i);
                    const auto &y = b.items.at(i);
                    if (x.id != y.id || x.occurrenceId != y.occurrenceId || x.comment != y.comment || !sameMatch(x, y))
                        return false;
                }
                return true;
            };
            std::optional<PlaylistCommand> operation;
            if (undo || redo) {
                const auto history = m_playlistHistory.constFind({key, actor});
                if (history == m_playlistHistory.cend() || (undo ? history->undo : history->redo).isEmpty()) {
                    finish(makeError(undo ? QStringLiteral("Nothing to undo") : QStringLiteral("Nothing to redo"), QStringLiteral("empty-history")));
                    return;
                }
                const auto &entry = (undo ? history->undo : history->redo).last();
                const auto &expected = undo ? entry.after : entry.before;
                const auto &desired = undo ? entry.before : entry.after;
                const bool coreStructural = core && order(entry.before) != order(entry.after);
                if (coreStructural ? order(before) != order(expected) : !sameItems(before, expected)) {
                    finish(makeError(QStringLiteral("Playlist changed since this edit"), QStringLiteral("stale-playlist")));
                    return;
                }
                after = desired;
                if (coreStructural) operation = PlaylistCommand{RestorePlaylistOccurrences{nativeId, order(after)}};
            } else if (action == Action::Add) {
                AppendPlaylistOccurrences append{nativeId, {}};
                const auto &added = tracks;
                if (added.isEmpty()) {
                    finish(makeError(QStringLiteral("No valid library tracks found for supplied paths")));
                    return;
                }
                if (core && insert) append.afterOccurrence = jsonqt::qstr(args, anchorKey).toStdString();
                after.items.reserve(before.items.size() + added.size());
                for (const auto &track : added) {
                    auto item = playlistItemFromTrack(track);
                    if (core) append.occurrences.push_back(LocalCatalogue::playlistInput(item));
                    after.items.push_back(std::move(item));
                }
                if (insertion < before.items.size())
                    std::rotate(after.items.begin() + insertion, after.items.begin() + before.items.size(), after.items.end());
                if (core) operation = PlaylistCommand{std::move(append)};
                response["added"] = static_cast<int>(added.size());
            } else if (action == Action::Match) {
                if (!clear && !found.contains(path)) {
                    finish(makeError(QStringLiteral("Replacement track is unavailable"), QStringLiteral("not-found")));
                    return;
                }
                assignPlaylistMatch(after.items[targetIndex], found.value(path),
                    clear ? PlaylistItemStatus::Pending : PlaylistItemStatus::Matched);
                response["updated"] = 1;
            } else if (action == Action::Comment) {
                if (hasItem) after.items[targetIndex].comment = commentText.toStdString();
                else after.playlist.comment = commentText.toStdString();
                response["updated"] = 1;
            } else if (action == Action::Resolve) {
                int resolved = 0;
                for (auto &item : after.items) {
                    const QString firstCand = item.candidatePaths.empty()
                        ? QString{} : QString::fromStdString(item.candidatePaths.front());
                    const auto chosen = found.constFind(firstCand);
                    if (item.status == PlaylistItemStatus::MultiMatch && chosen != found.cend()) {
                        assignPlaylistMatch(item, *chosen, PlaylistItemStatus::Approximate);
                        ++resolved;
                    }
                }
                response["resolved"] = resolved;
            } else {
                const Json requested = jsonqt::fieldArray(args, core ? "occurrence_ids" : "item_ids");
                const auto identity = [&](const PlaylistItem &item) {
                    return core ? QString::fromStdString(item.occurrenceId) : QString::number(item.id);
                };
                QHash<QString, PlaylistItem> byId;
                for (const auto &item : before.items) byId.insert(identity(item), item);
                QSet<QString> selected;
                QVector<PlaylistItem> reordered;
                if (action == Action::Reorder || action == Action::Remove) {
                    for (const auto &value : requested) {
                        const auto itemKey = core ? jsonqt::qstrVal(value) : QString::number(jsonqt::int64Val(value));
                        if (selected.contains(itemKey) || !byId.contains(itemKey)) {
                            finish(makeError(QStringLiteral("Invalid playlist item order or selection"), QStringLiteral("invalid-request")));
                            return;
                        }
                        selected.insert(itemKey);
                        if (action == Action::Reorder) reordered.push_back(byId.value(itemKey));
                    }
                    if (selected.isEmpty() || (action == Action::Reorder && selected.size() != before.items.size())) {
                        finish(makeError(QStringLiteral("Supply a valid playlist item selection or full order"), QStringLiteral("invalid-request")));
                        return;
                    }
                }
                if (action == Action::Reorder) {
                    after.items = std::move(reordered);
                    if (core) operation = PlaylistCommand{ReorderPlaylistOccurrences{nativeId, order(after)}};
                    response["reordered"] = true;
                } else {
                    std::unordered_set<std::string> seen;
                    std::vector<std::string> removed;
                    after.items.removeIf([&](const auto &item) {
                        bool remove = false;
                        if (action == Action::Remove) {
                            remove = selected.contains(identity(item));
                        } else if (action == Action::Missing) {
                            remove = item.status == PlaylistItemStatus::Missing;
                        } else {
                            const std::string duplicateKey = !item.recordingId.empty()
                                ? ("rec:" + item.recordingId)
                                : !item.trackPath.empty() ? ("path:" + item.trackPath)
                                  : ("meta:" + item.titleSnapshot + '|' + item.artistSnapshot);
                            remove = seen.contains(duplicateKey);
                            seen.insert(duplicateKey);
                        }
                        if (remove) removed.push_back(item.occurrenceId);
                        return remove;
                    });
                    response["removed"] = static_cast<qint64>(removed.size());
                    if (core && !removed.empty()) operation = PlaylistCommand{RemovePlaylistOccurrences{nativeId, std::move(removed)}};
                }
            }
            if (sameItems(before, after)) {
                finish(response);
                return;
            }

            auto record = [this, key, actor, undo, redo](PlaylistUndoState oldState, PlaylistUndoState newState) {
                auto &history = m_playlistHistory[{key, actor}];
                if (undo) history.redo.push_back(history.undo.takeLast());
                else if (redo) history.undo.push_back(history.redo.takeLast());
                else {
                    history.redo.clear();
                    history.undo.push_back({std::move(oldState), std::move(newState)});
                }
                constexpr int historyLimit = 50;
                if (history.undo.size() > historyLimit) history.undo.removeFirst();
                if (history.redo.size() > historyLimit) history.redo.removeFirst();
            };
            if (undo || redo) response[undo ? "undone" : "redone"] = true;
            if (core) {
                if (!operation && before.playlist.comment != after.playlist.comment) {
                    operation = PlaylistCommand{UpdatePlaylist{nativeId, {}, after.playlist.comment, false}};
                }
                if (!operation) {
                    UpdatePlaylistOccurrences updates{nativeId, {}};
                    for (qsizetype i = 0; i < before.items.size(); ++i) {
                        const auto &old = before.items.at(i);
                        auto &item = after.items[i];
                        const bool replace = !sameMatch(old, item);
                        if (!replace && old.comment == item.comment) continue;
                        auto input = replace ? reviewedPlaylistInput(item, !undo && !redo)
                                             : LocalCatalogue::playlistInput(item);
                        if (replace && (undo || redo)) input.privateMetadata->clearExtensionOrigin = true;
                        if (replace) item.coreBody = input.body;
                        updates.updates.push_back({nativeId, item.occurrenceId, std::move(input)});
                    }
                    operation = PlaylistCommand{std::move(updates)};
                }
                const auto sent = m_core.m_catalogueOwner->submit(
                    m_alive.token(), CoreCommand{mintUuidString().toStdString(),
                        std::move(*operation), frontier},
                    [=, this, before = std::move(before), after = std::move(after)](CoreResult<CoreCommandOutcome> outcome) mutable {
                        if (!outcome) {
                            finish(makeError(QString::fromStdString(outcome.error().detail)));
                            return;
                        }
                        if (action == Action::Add) {
                            Json ids = Json::array();
                            qsizetype row = insertion;
                            for (const auto &value : outcome->occurrenceIds) {
                                if (row < after.items.size()) after.items[row++].occurrenceId = value;
                                ids.push_back(value);
                            }
                            response["occurrence_ids"] = std::move(ids);
                        }
                        record(std::move(before), std::move(after));
                        notifyPlaylistsChanged();
                        finish(response);
                    });
                if (!sent) finish(makeError(QString::fromStdString(sent.error().detail)));
                return;
            }

            auto &db = *m_core.m_playlistDb;
            if (!db.beginBatch()) {
                finish(makeError(QString::fromStdString(db.lastError())));
                return;
            }
            const auto currentDbItems = db.items(legacyId);
            if (!sameItems(before, {db.playlist(legacyId), QVector<PlaylistItem>(currentDbItems.begin(), currentDbItems.end())})) {
                db.rollbackBatch();
                finish(makeError(QStringLiteral("Playlist changed during the edit"), QStringLiteral("stale-playlist")));
                return;
            }
            QHash<qint64, PlaylistItem> oldItems;
            for (const auto &item : before.items) oldItems.insert(item.id, item);
            bool ok = true;
            std::vector<std::int64_t> desired;
            Json added = Json::array();
            for (auto &item : after.items) {
                const auto old = oldItems.constFind(item.id);
                if (old == oldItems.cend()) {
                    const auto rows = db.appendItemsWithRows(legacyId, {item}, item.id > 0);
                    if (rows.empty()) { ok = false; break; }
                    item = rows.front();
                    added.push_back(item.id);
                } else {
                    if ((!sameMatch(item, *old) || item.comment != old->comment) && !db.updateItem(item)) {
                        ok = false;
                        break;
                    }
                    oldItems.remove(item.id);
                }
                desired.push_back(item.id);
            }
            for (const auto &old : std::as_const(oldItems))
                if (ok) ok = db.removeItem(old.id);
            if (ok && before.playlist.comment != after.playlist.comment)
                ok = db.setPlaylistComment(legacyId, after.playlist.comment);
            if (ok) ok = db.reorderItems(legacyId, desired) && db.commitBatch();
            if (!ok) {
                const auto error = db.lastError();
                db.rollbackBatch();
                finish(makeError(error.empty() ? QStringLiteral("Playlist edit failed") : QString::fromStdString(error)));
                return;
            }
            if (action == Action::Add) response["item_ids"] = std::move(added);
            record(std::move(before), std::move(after));
            notifyPlaylistsChanged();
            finish(response);
        };

        if (editions) {
            readPlaylistAlbums(args, false, [apply = std::move(apply), finish, permit, frontier]
                (const QVector<Track> &tracks, auto readFrontier) mutable {
                if (!*permit || frontier != readFrontier) {
                    finish(makeError(QStringLiteral("Playlist changed"), QStringLiteral("stale-playlist")));
                    return;
                }
                apply(tracks, frontier);
            }, finish);
        } else if (core && action == Action::Add && !addInputs.isEmpty()) {
            resolveCorePlaylistInputs(
                std::move(addInputs),
                [apply = std::move(apply), frontier](QVector<Track> tracks, std::optional<std::uint64_t>, bool admittedExtension) mutable {
                    apply(tracks, admittedExtension ? std::nullopt : frontier);
                },
                finish);
        } else if (core && !paths.isEmpty()) {
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            const auto lookup = action == Action::Add ? LibraryReader::PlaylistLookup::Occurrences
                                                      : LibraryReader::PlaylistLookup::Candidates;
            ensureLibraryReader()->localPlaylistFiles(ctx->token(), 1, paths, lookup,
                [ctx, finish, frontier, apply = std::move(apply)](auto result, auto) mutable {
                    if (!result.ok() || !result.value) finish(makeError(QString::fromStdString(result.error.message)));
                    else apply(*result.value, frontier);
                });
        } else {
            if (!paths.isEmpty() && m_core.m_database) {
                const auto v = m_core.m_database->tracksForPaths(jsonqt::stdListFromQStrList(paths));
                legacyAdd = QVector<Track>(v.begin(), v.end());
            }
            apply(legacyAdd, frontier);
        }
    };

    if (core) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(ctx->token(), 1, coreId.isEmpty() ? std::nullopt : std::optional(coreId), true,
            [ctx, coreId, id, reply, edit = std::move(edit)](Async::Result<LibraryReader::PlaylistSnapshot> result) mutable {
                if (!result.ok() || !result.value) {
                    reply(makeError(QString::fromStdString(result.error.message)));
                    return;
                }
                const std::string coreIdStd = coreId.toStdString();
                const auto &playlists = result.value->playlists;
                const auto found = std::ranges::find_if(playlists, [&](const Playlist &item) {
                    return coreIdStd.empty() ? item.id == id : item.coreId == coreIdStd;
                });
                if (found == playlists.end()) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                edit({*found, result.value->items.value(found->id)}, result.value->frontier);
            });
    } else {
        const auto playlist = m_core.m_playlistDb->playlist(id);
        if (playlist.id <= 0) reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
        else {
            const auto dbItems = m_core.m_playlistDb->items(id);
            edit({playlist, QVector<PlaylistItem>(dbItems.begin(), dbItems.end())}, std::nullopt);
        }
    }
    return Json::object();
}

Json RuntimeIpcV2::handlePlaylistPlayOrEnqueue(const Json &args, bool play, const QString &effectiveActor)
{
    const qint64 id = jsonqt::int64Field(args, "id", 0);
    const QString coreId = jsonqt::qstr(args, "core_id");
    const bool activateRow = play && jsonqt::hasField(args, "index");
    const int ordinal = jsonqt::intField(args, "index", -1);
    if (activateRow && ordinal < 0) {
        return makeError(QStringLiteral("Invalid playlist row"), QStringLiteral("invalid-request"));
    }
    const bool playNext = jsonqt::boolField(args, "play_next", false);
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (const Json *placementVal = jsonqt::findField(args, "placement")) {
        if (!placementVal->is_string()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(jsonqt::qstrVal(*placementVal));
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("Playlist command requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }

    auto applyTracks = [this, play, activateRow, playNext, playIntent, effectiveActor](
                           const Playlist &pl, QVector<Track> tracks, int startIndex) -> Json {
        if (activateRow && startIndex < 0) {
            return makeError(QStringLiteral("This playlist item is missing or unresolved"),
                             QStringLiteral("unplayable-playlist-item"));
        }
        if (tracks.isEmpty()) {
            return makeError(QStringLiteral("Playlist has no playable tracks"), QStringLiteral("empty-playlist"));
        }
        m_core.hydrateExtensionTracks(tracks);
        if (play) {
            const auto placement = m_core.resolvePlayPlacement(
                AppCore::PlayItemClass::Collection, playIntent, /*singleTrack=*/false);
            if (placement == AppCore::QueuePlacement::Replace) {
                const auto links = projectPlaylistRows(tracks);
                Json receipt = m_core.submitQueueTracks(
                    tracks, AppCore::QueuePlacement::Replace, true, activateRow ? startIndex : 0, effectiveActor);
                if (!jsonqt::hasField(receipt, "error") && m_core.m_queueSession != nullptr) {
                    m_core.m_queueSession->setQueueIdentity(
                        mintUuidString(),
                        QStringLiteral("playlist"), pl.id, QString::fromStdString(pl.name), QString::fromStdString(pl.coreId));
                    m_core.m_queueSession->setPlaylistLinks(links);
                    m_core.m_queueSession->setBasePlaylistTracks(
                        m_core.m_player != nullptr
                            ? QVector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
                            : tracks);
                    receipt["status"] = m_core.ipcStatus();
                }
                return receipt;
            }
            for (Track &track : tracks) {
                track.queueOccurrenceId.clear();
            }
            if (m_core.m_queueSession != nullptr) {
                if (!m_core.m_queueSession->hasObservedLink()) m_core.m_queueSession->markQueueAsSpontaneous();
                m_core.m_queueSession->setPlaylistMirrorSuppressed(true);
            }
            Json receipt = m_core.submitQueueTracks(
                tracks, placement, true, activateRow ? startIndex : 0, effectiveActor);
            if (m_core.m_queueSession != nullptr) {
                m_core.m_queueSession->setPlaylistMirrorSuppressed(false);
            }
            return receipt;
        }
        return m_core.submitQueueTracks(
            tracks, playNext ? AppCore::QueuePlacement::Next : AppCore::QueuePlacement::Append,
            false, 0, effectiveActor);
    };

    auto appendPlayable = [ordinal, play](const PlaylistItem &item, Track track, QVector<Track> &tracks, int &startIndex) {
        if (track.path.empty()
            || (item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)) return;
        if (item.ordinal == ordinal) startIndex = static_cast<int>(tracks.size());
        if (play) track.queueOccurrenceId = item.occurrenceId.empty() ? std::to_string(item.id) : item.occurrenceId;
        tracks.push_back(std::move(track));
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [ctx, id, coreId, appendPlayable, applyTracks = std::move(applyTracks), reply = std::move(reply)](
                Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? QStringLiteral("Playlist read failed") : QString::fromStdString(res.error.message)));
                    return;
                }
                const std::string coreIdStd = coreId.toStdString();
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreIdStd.empty() && pl.coreId == coreIdStd) || (id > 0 && pl.id == id)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                QVector<Track> tracks;
                int startIndex = -1;
                for (const PlaylistItem &it : res.value->items.value(found->id)) {
                    appendPlayable(it, res.value->tracks.value(QString::fromStdString(it.occurrenceId)), tracks, startIndex);
                }
                reply(applyTracks(*found, std::move(tracks), startIndex));
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) return makeError(QStringLiteral("Playlist store is unavailable"));
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    const std::vector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    std::vector<std::string> paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const std::vector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
    QVector<Track> playable;
    int startIndex = -1;
    for (std::size_t i = 0; i < items.size(); ++i) {
        Track t = (i < resolved.size() && !resolved.at(i).path.empty()) ? resolved.at(i) : Track{};
        const QString pathQ = QString::fromStdString(paths.at(i));
        if (t.path.empty() && isExtensionMedia(paths.at(i))) {
            t.path = items.at(i).trackPath;
            t.title = items.at(i).titleSnapshot;
            t.artistName = items.at(i).artistSnapshot;
            t.albumTitle = items.at(i).albumSnapshot;
            t.durationMs = items.at(i).durationMs;
        } else if (t.path.empty() && pathExistsQ(pathQ)) {
            t.path = paths.at(i);
            t.title = completeBaseNameQ(pathQ).toStdString();
        }
        appendPlayable(items.at(i), std::move(t), playable, startIndex);
    }
    return applyTracks(pl, std::move(playable), startIndex);
}

Json RuntimeIpcV2::handlePlaylistImportFile(const Json &args)
{
    const QString path = jsonqt::qstr(args, "path").trimmed();
    const QString text = jsonqt::qstr(args, "text");
    const QString url = jsonqt::qstr(args, "url").trimmed();
    const QString name = jsonqt::qstr(args, "name").trimmed();
    const QString token = jsonqt::qstr(args, "preview_token");
    const bool dryRun = jsonqt::boolField(args, "dry_run", false);
    const bool exactOnly = jsonqt::boolField(args, "exact_only", false);
    const Json *overridesValue = jsonqt::findField(args, "overrides");
    if (overridesValue && (!overridesValue->is_array() || dryRun))
        return makeError(QStringLiteral("Overrides require an import commit"), QStringLiteral("invalid-request"));
    const Json overrides = (overridesValue && overridesValue->is_array()) ? *overridesValue : Json::array();
    if (token.isEmpty()
        && (int(!path.isEmpty()) + int(!text.trimmed().isEmpty()) + int(!url.isEmpty())) != 1)
        return makeError(QStringLiteral("Supply one playlist file, pasted tracklist, or URL"), QStringLiteral("invalid-request"));
    if (token.isEmpty() && !path.isEmpty() && !pathIsFileQ(path))
        return makeError(QStringLiteral("Playlist file does not exist"), QStringLiteral("not-found"));
    constexpr qint64 maxInputBytes = 8 * 1024 * 1024;
    if (text.size() > maxInputBytes || (!path.isEmpty() && pathFileSizeQ(path) > maxInputBytes))
        return makeError(QStringLiteral("Playlist input is too large"), QStringLiteral("invalid-request"));
    if (!url.isEmpty() && !YouTubePlaylistFetcher::looksLikePlaylistUrl(url.toStdString()))
        return makeError(QStringLiteral("Enter a YouTube or YouTube Music playlist URL"), QStringLiteral("invalid-request"));

    const quint64 requester = m_core.m_ipc ? m_core.m_ipc->requester() : 0;
    auto disconnected = std::make_shared<bool>(false);
    auto cancelHook = std::make_shared<std::function<void()>>();
    auto reply = requester != 0
        ? m_core.m_ipc->deferReply([disconnected, cancelHook]() {
              *disconnected = true;
              if (*cancelHook) {
                  (*cancelHook)();
              }
          })
        : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    if (!token.isEmpty()) {
        auto found = m_playlistImportPreviews.find(requester);
        if (dryRun || found == m_playlistImportPreviews.end() || found->token != token) {
            reply(makeError(QStringLiteral("Preview expired. Preview the playlist again."), QStringLiteral("stale-preview")));
        } else {
            auto preview = std::move(*found);
            m_playlistImportPreviews.remove(requester);
            commitPlaylistImport(std::move(preview), overrides, std::move(reply));
        }
        return Json::object();
    }

    struct WorkResult {
        PlaylistImportPreview preview;
        QString error;
    };
    const QString filePath = path.isEmpty() ? QString{} : absoluteFilePathQ(path);
    auto start = [this, requester, disconnected, cancelHook, reply, filePath, text, name, exactOnly, dryRun, overrides](
                     std::vector<PlaylistImport::ImportEntry> fetched, QString fetchedName) {
        if (*disconnected) return;
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        *cancelHook = [ctx]() {
            ctx->invalidate();
        };
        ensureLibraryReader()->read(
            ctx->token(), 1,
            [filePath, text, name, exactOnly, fetched = std::move(fetched), fetchedName](
                LibraryReader::Stores &stores) mutable -> WorkResult {
                WorkResult result;
                auto &out = result.preview;
                out.exactOnly = exactOnly;
                PlaylistImport::ImportHeader header;
                QString sourceName = fetchedName;
                auto entries = std::move(fetched);
                const QString ext = suffixLowerQ(filePath);
                if (!text.trimmed().isEmpty()) {
                    entries = PlaylistImport::parse(text.toStdString(), PlaylistImport::Format::Auto, &header);
                } else if (ext == QLatin1String("pls")) {
                    entries = parsePlsFile(filePath, &result.error);
                } else if (ext == QLatin1String("xspf")) {
                    entries = parseXspfFile(filePath, &sourceName, &result.error);
                } else if (!filePath.isEmpty()) {
                    std::string parseErr;
                    entries = PlaylistImport::parseFile(filePath.toStdString(), &parseErr, &header);
                    if (!parseErr.empty()) result.error = QString::fromStdString(parseErr);
                }
                if (!result.error.isEmpty()) return result;
                if (entries.empty()) {
                    result.error = QStringLiteral("No playlist entries found");
                    return result;
                }
                if (entries.size() > 10000) {
                    result.error = QStringLiteral("Too many playlist entries");
                    return result;
                }

                out.name = name.isEmpty() ? QString::fromStdString(header.name).trimmed() : name;
                if (out.name.isEmpty()) out.name = sourceName;
                if (out.name.isEmpty()) out.name = completeBaseNameQ(filePath);
                if (out.name.isEmpty()) out.name = QStringLiteral("Imported Playlist");
                out.comment = QString::fromStdString(header.comment);

                Search::SearchIndex index;
                if (stores.selectedCatalogue) {
                    Search::SelectedSearchSource source(stores.library, *stores.selectedCatalogue);
                    auto records = source.read([] { return false; });
                    const auto rank = Search::RankConfig::fromJsonString(
                        stores.library.setting("search.ranking"));
                    const auto excludes = Search::compileExcludes(rank.excludes);
                    std::erase_if(records, [&](const auto &record) {
                        return std::ranges::any_of(excludes, [&](const auto &exclude) { return exclude.matches(record); });
                    });
                    index.build(std::move(records));
                } else {
                    index = PlaylistImport::buildMatchIndex(stores.library);
                }

                QHash<QString, Search::SearchRecord> byPath;
                for (const auto &record : index.records()) {
                    if (record.path.empty()) continue;
                    const QString recPathQ = QString::fromStdString(record.path);
                    byPath.insert(recPathQ, record);
                    const auto canonical = canonicalFilePathQ(recPathQ);
                    if (!canonical.isEmpty()) byPath.insert(canonical, record);
                }
                const QString base = filePath.isEmpty() ? QString{} : absoluteParentDirQ(filePath);
                for (auto &entry : entries) {
                    if (!entry.directPath.empty() && (!filePath.isEmpty() || entry.directPath.starts_with('/')))
                        entry.directPath = resolvePlaylistEntryPath(QString::fromStdString(entry.directPath), base).toStdString();
                    auto outcome = PlaylistMatcher::match(index, entry, exactOnly);
                    if (outcome.decision != PlaylistMatcher::Decision::Matched
                        && outcome.decision != PlaylistMatcher::Decision::Approximate && !entry.directPath.empty()) {
                        const QString directQ = QString::fromStdString(entry.directPath);
                        auto it = byPath.constFind(cleanPathQ(directQ));
                        if (it == byPath.cend()) it = byPath.constFind(canonicalFilePathQ(directQ));
                        if (it != byPath.cend())
                            outcome = PlaylistMatcher::Outcome{PlaylistMatcher::Decision::Matched, *it, {}, outcome.queryUsed, 100};
                    }

                    PlaylistItem item;
                    item.candidatePaths = outcome.candidatePaths;
                    item.query = outcome.queryUsed;
                    item.externalId = entry.externalId;
                    item.addedAt = entry.addedAt;
                    item.sourceText = entry.artist.empty() ? entry.title
                        : (entry.artist + " - " + entry.title);
                    if (item.sourceText.empty()) item.sourceText = entry.rawLine;
                    if (!entry.album.empty()) item.sourceText += (" / " + entry.album);
                    item.comment = entry.comment;
                    item.titleSnapshot = entry.title.empty()
                        ? completeBaseNameQ(QString::fromStdString(entry.directPath)).toStdString()
                        : entry.title;
                    item.artistSnapshot = entry.artist;
                    item.albumSnapshot = entry.album;
                    item.durationMs = entry.durationMs;
                    const std::string originalTitle = item.titleSnapshot;
                    const std::string originalArtist = item.artistSnapshot;
                    std::string resolved;
                    if (outcome.decision == PlaylistMatcher::Decision::Matched
                        || outcome.decision == PlaylistMatcher::Decision::Approximate) {
                        const auto &best = outcome.best;
                        item.status = outcome.decision == PlaylistMatcher::Decision::Matched
                            ? PlaylistItemStatus::Matched : PlaylistItemStatus::Approximate;
                        item.trackPath = best.path;
                        item.titleSnapshot = best.title;
                        item.artistSnapshot = best.artistName;
                        item.albumSnapshot = best.albumTitle;
                        item.durationMs = best.durationMs;
                        if (item.status == PlaylistItemStatus::Approximate) {
                            if (!std::ranges::contains(item.candidatePaths, best.path)) {
                                item.candidatePaths.insert(item.candidatePaths.begin(), best.path);
                            }
                            if (item.comment.empty()) item.comment = entry.rawLine;
                        }
                        resolved = best.artistName.empty() ? best.title : (best.artistName + " - " + best.title);
                        if (resolved.empty()) resolved = best.path;
                    } else {
                        item.status = outcome.decision == PlaylistMatcher::Decision::MultiMatch
                            ? PlaylistItemStatus::MultiMatch : PlaylistItemStatus::Pending;
                        if (item.comment.empty()) item.comment = entry.rawLine;
                    }
                    out.rows.push_back(Json{
                        {"status", jsonqt::jstr(playlistItemStatusName(item.status))},
                        {"title", originalTitle.empty() ? item.titleSnapshot : originalTitle},
                        {"artist", originalArtist.empty() ? item.artistSnapshot : originalArtist},
                        {"album", entry.album},
                        {"duration_ms", entry.durationMs},
                        {"resolved", resolved},
                        {"score", outcome.confidence0To100},
                        {"candidates", playlistCandidates(item.candidatePaths, byPath)},
                    });
                    out.items.push_back(std::move(item));
                }
                return result;
            },
            [this, ctx, requester, disconnected, reply, dryRun, overrides](Async::Result<WorkResult> result) mutable {
                if (*disconnected) return;
                if (!result.ok() || !result.value || !result.value->error.isEmpty()) {
                    const QString error = result.value
                        ? result.value->error
                        : QString::fromStdString(result.error.message);
                    reply(makeError(error.isEmpty() ? QStringLiteral("Playlist import failed") : error));
                    return;
                }
                auto preview = std::move(result.value->preview);
                if (!dryRun) {
                    commitPlaylistImport(std::move(preview), overrides, std::move(reply));
                    return;
                }
                const auto matched = std::ranges::count_if(preview.items, [](const auto &item) { return !item.trackPath.empty(); });
                preview.token = mintUuidString();
                const Json response{
                    {"dry_run", true},
                    {"exact_only", preview.exactOnly},
                    {"preview_token", jsonqt::jstr(preview.token)},
                    {"name", jsonqt::jstr(preview.name)},
                    {"matched_count", static_cast<qint64>(matched)},
                    {"imported_count", static_cast<qint64>(matched)},
                    {"unmatched_count", static_cast<qint64>(preview.items.size() - matched)},
                    {"total_entries", static_cast<qint64>(preview.items.size())},
                    {"entries", preview.rows},
                    {"message", jsonqt::jstr(QStringLiteral("Matched %1 of %2 tracks. All entries can be imported.")
                        .arg(matched).arg(preview.items.size()))},
                };
                if (m_core.m_ipc && m_core.m_ipc->isRequesterConnected(requester)) {
                    m_playlistImportPreviews.insert(requester, std::move(preview));
                }
                reply(response);
            });
    };
    if (url.isEmpty()) {
        start({}, {});
    } else {
        auto fetcher = std::make_shared<YouTubePlaylistFetcher>();
        auto holder = std::make_shared<std::shared_ptr<YouTubePlaylistFetcher>>(fetcher);
        auto *loop = &muzaiten::native::EventLoop::requireCurrent();
        const auto alive = m_alive.token();
        *cancelHook = [holder]() {
            if (auto f = std::exchange(*holder, nullptr)) f->cancel();
        };
        fetcher->finished.connect(alive,
            [holder, loop, start = std::move(start)](std::vector<PlaylistImport::ImportEntry> entries, std::string title) mutable {
                auto owned = std::exchange(*holder, nullptr);
                loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
                start(std::move(entries), QString::fromStdString(title));
            });
        fetcher->error.connect(alive, [holder, loop, reply](const std::string &message) {
            auto owned = std::exchange(*holder, nullptr);
            loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
            reply(makeError(QString::fromStdString(message)));
        });
        fetcher->fetch(url.toStdString());
    }
    return Json::object();
}

void RuntimeIpcV2::commitPlaylistImport(PlaylistImportPreview preview, const Json &overrides, IpcServer::Reply reply)
{
    QSet<qsizetype> overridden;
    for (const auto &spec : overrides) {
        const qint64 index = jsonqt::int64Field(spec, "index", -1);
        const QString action = jsonqt::qstr(spec, "action");
        const QString path = jsonqt::qstr(spec, "path");
        if (index < 0 || index >= preview.items.size() || overridden.contains(index)
            || (action != QLatin1String("keep") && action != QLatin1String("clear") && action != QLatin1String("select"))
            || (action == QLatin1String("select") && path.isEmpty())) {
            reply(makeError(QStringLiteral("Invalid candidate override"), QStringLiteral("invalid-request")));
            return;
        }
        overridden.insert(index);
        auto &item = preview.items[index];
        if (action != QLatin1String("keep") && item.comment.empty()) item.comment = item.sourceText;
        if (action == QLatin1String("select")) {
            item.trackPath = path.toStdString();
            item.status = PlaylistItemStatus::Matched;
        } else if (action == QLatin1String("clear")) {
            const Json &row = preview.rows.at(static_cast<std::size_t>(index));
            item.trackPath.clear();
            item.titleSnapshot = jsonqt::qstr(row, "title").toStdString();
            item.artistSnapshot = jsonqt::qstr(row, "artist").toStdString();
            item.albumSnapshot = jsonqt::qstr(row, "album").toStdString();
            item.durationMs = jsonqt::int64Field(row, "duration_ms", 0);
            item.status = PlaylistItemStatus::Pending;
        }
    }

    QStringList paths;
    std::unordered_set<std::string> externalIds;
    auto &items = preview.items;
    items.removeIf([&](const PlaylistItem &item) {
        if (!item.externalId.empty() && externalIds.contains(item.externalId)) return true;
        if (!item.externalId.empty()) externalIds.insert(item.externalId);
        if (!item.trackPath.empty()) paths.push_back(QString::fromStdString(item.trackPath));
        return false;
    });

    const bool selected = bool(m_core.m_selectedHistory);
    auto finish = [this, preview = std::move(preview), paths, selected, reply](const QVector<Track> &tracks) mutable {
        std::unordered_map<std::string, Track> byPath;
        for (const auto &track : tracks)
            if (!track.path.empty()) byPath.insert_or_assign(track.path, track);
        for (auto &item : preview.items) {
            if (item.trackPath.empty()) continue;
            if (const auto track = byPath.find(item.trackPath); track != byPath.end()) {
                assignPlaylistMatch(item, track->second, item.status);
            } else {
                reply(makeError(QStringLiteral("A playlist match changed. Preview the playlist again."), QStringLiteral("stale-preview")));
                return;
            }
        }

        Json response{
            {"dry_run", false},
            {"exact_only", preview.exactOnly},
            {"name", jsonqt::jstr(preview.name)},
            {"is_core", selected},
            {"matched_count", paths.size()},
            {"imported_count", preview.items.size()},
            {"unmatched_count", preview.items.size() - paths.size()},
            {"total_entries", static_cast<qsizetype>(preview.rows.size())},
            {"entries", preview.rows},
            {"message", jsonqt::jstr(QStringLiteral("Imported %1 tracks into \"%2\" (%3 unresolved).")
                 .arg(preview.items.size()).arg(preview.name).arg(preview.items.size() - paths.size()))},
        };
        if (selected) {
            using namespace muzaiten::domain;
            if (!m_core.m_catalogueOwner) {
                reply(makeError(QStringLiteral("Core playlist store is unavailable")));
                return;
            }
            CreatePlaylist command;
            command.name = preview.name.toStdString();
            command.description = preview.comment.toStdString();
            for (const auto &item : preview.items)
                command.occurrences.push_back(reviewedPlaylistInput(item));
            const auto sent = m_core.m_catalogueOwner->submit(
                m_alive.token(), CoreCommand{mintUuidString().toStdString(),
                    PlaylistCommand{std::move(command)}, {}},
                [this, response, reply](CoreResult<CoreCommandOutcome> outcome) mutable {
                    if (!outcome) {
                        reply(makeError(QString::fromStdString(outcome.error().detail)));
                        return;
                    }
                    response["playlist_id"] = 0;
                    response["core_id"] = outcome->playlistId.value_or("");
                    notifyPlaylistsChanged();
                    reply(response);
                });
            if (!sent) reply(makeError(QString::fromStdString(sent.error().detail)));
            return;
        }

        auto *db = m_core.m_playlistDb.get();
        if (!db || !db->beginBatch()) {
            reply(makeError(db ? QString::fromStdString(db->lastError()) : QStringLiteral("Playlist store is unavailable")));
            return;
        }
        const qint64 id = db->createPlaylist(preview.name.toStdString(), preview.comment.toStdString());
        std::vector<PlaylistItem> dbItems(preview.items.begin(), preview.items.end());
        if (id <= 0 || db->appendItems(id, dbItems).size() != dbItems.size() || !db->commitBatch()) {
            const QString error = QString::fromStdString(db->lastError());
            db->rollbackBatch();
            reply(makeError(error));
            return;
        }
        response["playlist_id"] = id;
        notifyPlaylistsChanged();
        reply(response);
    };
    if (selected && !paths.isEmpty()) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->localPlaylistCandidates(ctx->token(), 1, paths,
            [ctx, finish = std::move(finish), reply](Async::Result<QVector<Track>> result) mutable {
                if (!result.ok() || !result.value) {
                    reply(makeError(QString::fromStdString(result.error.message)));
                    return;
                }
                finish(*result.value);
            });
    } else {
        QVector<Track> resolved;
        if (m_core.m_database && !paths.isEmpty()) {
            const auto v = m_core.m_database->tracksForPaths(jsonqt::stdListFromQStrList(paths));
            resolved = QVector<Track>(v.begin(), v.end());
        }
        finish(resolved);
    }
}

