#include "runtime/RuntimeIpcV2Internal.h"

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

QVector<PlaylistImport::ImportEntry> parsePlsFile(const QString &filePath, QString *errorOut)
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
    QVector<PlaylistImport::ImportEntry> entries;
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        const int idx = it.key();
        const QString titleText = titles.value(idx);
        PlaylistImport::ImportEntry entry = !titleText.isEmpty()
            ? PlaylistImport::parseLine(titleText)
            : PlaylistImport::parseLine(completeBaseNameQ(it.value()));
        entry.directPath = it.value();
        if (entry.rawLine.isEmpty()) entry.rawLine = it.value();
        const qint64 secs = lengths.value(idx, 0);
        if (secs > 0) entry.durationMs = secs * 1000;
        entries.push_back(std::move(entry));
    }
    return entries;
}

QVector<PlaylistImport::ImportEntry> parseXspfFile(const QString &filePath, QString *playlistTitleOut,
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
    QVector<PlaylistImport::ImportEntry> entries;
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
                if (name == "location") current.directPath = readTextQ();
                else if (name == "title") current.title = readTextQ();
                else if (name == "creator") current.artist = readTextQ();
                else if (name == "album") current.album = readTextQ();
                else if (name == "annotation") current.comment = readTextQ();
                else if (name == "duration") {
                    const qint64 ms = readTextQ().toLongLong();
                    if (ms > 0) current.durationMs = ms;
                }
            }
        } else if (token == muzaiten::native::XmlReader::Token::EndElement) {
            const std::string name = muzaiten::native::toLowerAscii(xml.name());
            if (name == "track" && inTrack) {
                inTrack = false;
                if (!current.directPath.isEmpty() || !current.title.isEmpty()) {
                    if (current.title.isEmpty() && !current.directPath.isEmpty()) {
                        const auto guessed = PlaylistImport::parseLine(completeBaseNameQ(current.directPath));
                        current.title = guessed.title;
                        if (current.artist.isEmpty()) current.artist = guessed.artist;
                    }
                    if (current.rawLine.isEmpty()) {
                        current.rawLine = !current.directPath.isEmpty() ? current.directPath : current.title;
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

QJsonObject playlistSummaryToJson(const Playlist &pl, qint64 totalDurationMs, bool isCore)
{
    QJsonObject obj{
        {QStringLiteral("id"), pl.id},
        {QStringLiteral("name"), pl.name},
        {QStringLiteral("comment"), pl.comment},
        {QStringLiteral("track_count"), pl.itemCount},
        {QStringLiteral("total_duration_ms"), totalDurationMs},
        {QStringLiteral("created_at"), pl.createdAt},
        {QStringLiteral("updated_at"), pl.updatedAt},
        {QStringLiteral("is_core"), isCore},
    };
    if (!pl.coreId.isEmpty()) obj.insert(QStringLiteral("core_id"), pl.coreId);
    return obj;
}

PlaylistItem playlistItemFromTrack(const Track &track)
{
    PlaylistItem item;
    item.trackPath = track.path;
    item.titleSnapshot = track.title.isEmpty() ? track.filename : track.title;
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
    } else if (!track.extensionListingId.isEmpty()) {
        item.boundSourceId = track.extensionListingId;
    }
    if (!track.localFile && !track.isPublicExtensionListing() && !track.extensionConnectionId.isEmpty()) {
        item.connectionId = track.extensionConnectionId;
    }
    return item;
}

QJsonArray playlistCandidates(const QStringList &paths, const QHash<QString, Search::SearchRecord> &records = {})
{
    QJsonArray candidates;
    for (const QString &path : paths) {
        QJsonObject candidate{{QStringLiteral("path"), path}};
        if (const auto it = records.constFind(path); it != records.cend()) {
            candidate.insert(QStringLiteral("title"), it->title);
            candidate.insert(QStringLiteral("artist"), it->artistName);
            candidate.insert(QStringLiteral("album"), it->albumTitle);
            candidate.insert(QStringLiteral("label"), it->artistName.isEmpty()
                ? it->title : QStringLiteral("%1 - %2").arg(it->artistName, it->title));
        } else {
            candidate.insert(QStringLiteral("label"), fileNameQ(path));
        }
        candidates.append(candidate);
    }
    return candidates;
}

QJsonObject playlistTrackJson(const PlaylistItem &item, const QJsonObject &track)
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
    QJsonObject route;
    if (!kind.isEmpty())
        route = {{QStringLiteral("kind"), kind}, {QStringLiteral("message"), item.routeIssue.message}};
    QJsonObject trackObj = track;
    if (!item.recordingId.isEmpty() && trackObj.value(QStringLiteral("recording_id")).toString().isEmpty()) {
        trackObj.insert(QStringLiteral("recording_id"), item.recordingId);
    }
    const QString releaseId = item.localCatalogue ? item.localCatalogue->release : QString{};
    if (!releaseId.isEmpty() && trackObj.value(QStringLiteral("release_id")).toString().isEmpty()) {
        trackObj.insert(QStringLiteral("release_id"), releaseId);
    }
    QJsonObject out{
        {QStringLiteral("item_id"), item.id},
        {QStringLiteral("occurrence_id"), item.occurrenceId},
        {QStringLiteral("ordinal"), item.ordinal},
        {QStringLiteral("added_at"), item.addedAt},
        {QStringLiteral("status"), playlistItemStatusName(item.status)},
        {QStringLiteral("source_text"), item.sourceText},
        {QStringLiteral("comment"), item.comment},
        {QStringLiteral("recording_id"), item.recordingId},
        {QStringLiteral("candidates"), playlistCandidates(item.candidatePaths)},
        {QStringLiteral("route_issue"), route},
        {QStringLiteral("track"), trackObj},
    };
    if (!releaseId.isEmpty()) out.insert(QStringLiteral("release_id"), releaseId);
    return out;
}

muzaiten::domain::PlaylistOccurrenceInput reviewedPlaylistInput(const PlaylistItem &item, bool replace = false)
{
    auto input = LocalCatalogue::playlistInput(item, replace, false);
    auto &meta = *input.privateMetadata;
    meta.reviewStatus = playlistItemStatusName(item.status).toStdString();
    meta.candidatePaths.emplace();
    for (const auto &path : item.candidatePaths)
        meta.candidatePaths->push_back(path.toStdString());
    return input;
}

void assignPlaylistMatch(PlaylistItem &item, const Track &track, PlaylistItemStatus status)
{
    const auto match = playlistItemFromTrack(track);
    item.trackPath = match.trackPath;
    if (!track.path.isEmpty()) {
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
    for (const auto &row : live) byId.insert(row.queueOccurrenceId, &row);

    QueueSession::PlaylistLinks projected;
    for (Track &row : tracks) {
        const auto playlistId = row.queueOccurrenceId;
        QString queueId = queueByPlaylist.take(playlistId);
        const auto *prior = byId.value(queueId);
        if (queueId.isEmpty() || (prior && (prior->path != row.path
                || queuePlaylistCanonicalKey(*prior) != queuePlaylistCanonicalKey(row)
                || prior->localFile != row.localFile || prior->extensionConnectionId != row.extensionConnectionId))) {
            queueId = QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format());
        }
        row.queueOccurrenceId = queueId;
        if (!playlistId.isEmpty()) projected.insert(queueId, playlistId);
    }
    return projected;
}

QJsonObject diffTrackSummaryJson(const Track &track, const QString &op = {})
{
    const QString path = TrackJson::publicPath(track.path);
    const QString title = track.title.isEmpty() && !path.isEmpty()
        ? (track.filename.isEmpty() ? completeBaseNameQ(path) : track.filename)
        : track.title;
    const QString artist = track.artistName.isEmpty() ? track.albumArtistName : track.artistName;
    QJsonObject obj{
        {QStringLiteral("title"), title},
        {QStringLiteral("artist"), artist},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("path"), path},
    };
    if (!op.isEmpty()) {
        obj.insert(QStringLiteral("op"), op);
    }
    return obj;
}

QJsonObject buildQueuePlaylistDiffReply(qint64 playlistId, const QString &coreId, const QString &playlistName,
                                        const QVector<Track> &liveQueue,
                                        const QueuePlaylistDiffResult &diff)
{
    const auto &liveToBase = diff.liveToBase;

    QHash<int, const QueuePlaylistDiffHunk *> removedByBase;
    QHash<int, const QueuePlaylistDiffHunk *> movedByLive;
    QHash<int, const QueuePlaylistDiffHunk *> addedByLive;
    QVector<int> removedBases;
    QJsonArray addedArr;
    QJsonArray removedArr;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            removedByBase.insert(hunk.baseIndex, &hunk);
            removedBases.push_back(hunk.baseIndex);
            removedArr.append(diffTrackSummaryJson(hunk.track));
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            movedByLive.insert(hunk.liveIndex, &hunk);
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            addedByLive.insert(hunk.liveIndex, &hunk);
            addedArr.append(diffTrackSummaryJson(hunk.track));
            break;
        }
    }
    std::sort(removedBases.begin(), removedBases.end());

    const auto entryFor = [](const QueuePlaylistDiffHunk &hunk, const QString &kind) {
        auto json = diffTrackSummaryJson(hunk.track, kind);
        json.insert(QStringLiteral("hunk_id"), hunk.id);
        json.insert(QStringLiteral("old_index"), hunk.baseIndex);
        json.insert(QStringLiteral("new_index"), hunk.liveIndex);
        json.insert(QStringLiteral("ephemeral"), hunk.ephemeralDetour);
        return json;
    };
    QJsonArray entriesArr;
    int nextRemovedPos = 0;
    for (int j = 0; j < static_cast<int>(liveQueue.size()); ++j) {
        if (const auto *added = addedByLive.value(j, nullptr)) {
            entriesArr.append(entryFor(*added, QStringLiteral("add")));
        } else if (const auto *moved = movedByLive.value(j, nullptr)) {
            entriesArr.append(entryFor(*moved, QStringLiteral("move")));
        } else if (liveToBase.at(j) >= 0) {
            const int baseIdx = liveToBase.at(j);
            while (nextRemovedPos < removedBases.size() && removedBases.at(nextRemovedPos) < baseIdx) {
                const int remBase = removedBases.at(nextRemovedPos++);
                if (const auto *rem = removedByBase.value(remBase, nullptr)) {
                    entriesArr.append(entryFor(*rem, QStringLiteral("remove")));
                }
            }
            entriesArr.append(diffTrackSummaryJson(liveQueue.at(j), QStringLiteral("keep")));
        }
    }
    while (nextRemovedPos < removedBases.size()) {
        const int remBase = removedBases.at(nextRemovedPos++);
        if (const auto *rem = removedByBase.value(remBase, nullptr)) {
            entriesArr.append(entryFor(*rem, QStringLiteral("remove")));
        }
    }

    const bool hasDiff = diff.hasSubstantiveChanges();
    const QString summary = hasDiff ? diff.compactSummary() : QStringLiteral("In sync");

    QJsonObject out{
        {QStringLiteral("playlist_id"), playlistId},
        {QStringLiteral("playlist_name"), playlistName},
        {QStringLiteral("has_diff"), hasDiff},
        {QStringLiteral("added_count"), diff.addedCount},
        {QStringLiteral("removed_count"), diff.removedCount},
        {QStringLiteral("moved_count"), diff.movedCount},
        {QStringLiteral("ephemeral_count"), diff.ephemeralCount},
        {QStringLiteral("reordered"), diff.movedCount > 0},
        {QStringLiteral("summary"), summary},
        {QStringLiteral("added"), addedArr},
        {QStringLiteral("removed"), removedArr},
        {QStringLiteral("entries"), entriesArr},
    };
    if (!coreId.isEmpty()) {
        out.insert(QStringLiteral("core_id"), coreId);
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
    const auto service = playlist ? playlist->service : status.primaryService();
    if (service.isEmpty()) return {};
    std::optional<PlaylistAccount> result;
    for (const auto &conn : status.connections) {
        if (conn.ref.id != route->activeConnectionId || conn.retired) continue;
        if (conn.ref.generation <= 0 || result) return {};
        result = PlaylistAccount{status.id, service, route->activeAccountId, conn.ref, status.currentFingerprint};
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

QJsonObject playlistDestination(const PlaylistAccount &account, const ExtensionStatus &status)
{
    QString label = status.name;
    for (const auto &conn : status.connections) {
        if (conn.ref == account.connection && !conn.accountLabel.isEmpty())
            label += u" (%1)"_s.arg(conn.accountLabel);
    }
    return {{u"extension"_s, account.extension}, {u"connection"_s, account.connection.id}, {u"label"_s, label}};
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
            return done({}, {u"stale-precondition"_s, u"The account or page sequence changed."_s});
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
            return done({}, {u"stale-precondition"_s, u"Inconsistent playlist pages. Read the playlist again."_s});
        }
        if (full.playlistId.isEmpty()) full = std::move(page);
        else {
            full.items.append(std::move(page.items));
            full.nextCursor = page.nextCursor;
            full.complete = page.complete;
            if (page.totalCount >= 0) full.totalCount = page.totalCount;
        }
        if (full.items.size() > 50000 || (full.totalCount >= 0 && full.items.size() > full.totalCount))
            return done({}, {u"invalid_playlist_detail"_s, u"Playlist exceeds the review limit or reported size."_s});
        if (!full.nextCursor.isEmpty()) return next(full.nextCursor);
        if (!RemotePlaylist::complete(full))
            return done({}, {u"incomplete-playlist"_s, u"A complete playlist with exact entry keys is required."_s});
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
    QJsonValue requestId;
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

qsizetype playlistBaseReplyEncodedBytes(QJsonObject baseReply, const PlaylistPageEnvelope &env)
{
    baseReply.insert(QStringLiteral("ok"), true);
    if (env.hasRequestId) {
        baseReply.insert(QStringLiteral("request_id"), env.requestId);
    }
    return QJsonDocument(baseReply).toJson(QJsonDocument::Compact).size() + 1;
}

template <typename BuildFn>
void fillBoundedPlaylistReplyArray(QJsonObject &baseReply, const QString &arrayKey,
                                   int total, int start, int maxEnd,
                                   const PlaylistPageEnvelope &env, BuildFn &&buildElement)
{
    // Measure exact compact UTF-8 JSON bytes (including JSON escapes and framing)
    // against the active IPC cap while always admitting one entry for progress.
    baseReply.insert(QStringLiteral("has_more"), false);
    baseReply.insert(arrayKey, QJsonArray{});
    qsizetype usedBytes = playlistBaseReplyEncodedBytes(baseReply, env);

    QJsonArray arr;
    for (int i = start; i < maxEnd; ++i) {
        QJsonObject elem = buildElement(i);
        const qsizetype elemBytes = QJsonDocument(elem).toJson(QJsonDocument::Compact).size();
        const qsizetype delta = elemBytes + (arr.isEmpty() ? 0 : 1);
        if (!arr.isEmpty() && usedBytes + delta > env.byteBudget) {
            break;
        }
        arr.append(std::move(elem));
        usedBytes += delta;
    }

    const int actualEnd = start + static_cast<int>(arr.size());
    baseReply.insert(QStringLiteral("has_more"), actualEnd < total);
    baseReply.insert(arrayKey, std::move(arr));
}


} // namespace

QJsonObject RuntimeIpcV2::handleObservedDiff(const QJsonObject &args, const QString &actor)
{
    if (!m_core.m_queueSession) return makeError(QStringLiteral("Queue is unavailable"));
    const QJsonObject effective = enrichObservedAddArgs(args);
    return m_core.m_queueSession->observedDiff(ObservedPlaylists(m_core.m_stores.profile()), effective, actor);
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistDiff(const QJsonObject &args, const QString &actor, bool edit)
{
    qint64 playlistId = args.value(QStringLiteral("playlist_id")).toInteger(0);
    QString coreId = args.value(QStringLiteral("core_id")).toString().trimmed();
    const bool includeEphemeral = args.value(QStringLiteral("include_ephemeral")).toBool(false);

    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return {
            {QStringLiteral("error"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("code"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("message"),
             QStringLiteral("Queue is not linked to a playlist and no playlist_id was provided")},
        };
    }

    const QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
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
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto token = args.value(QStringLiteral("diff_token")).toString();
    const auto selected = args.value(QStringLiteral("hunk_ids")).toArray();
    const auto name = args.value(QStringLiteral("name")).toString().trimmed();
    if (edit && (!isLinkedTarget || token.isEmpty()
        || (action != QLatin1String("apply") && action != QLatin1String("revert") && action != QLatin1String("fork")
            && action != QLatin1String("reset"))
        || ((action == QLatin1String("apply") || action == QLatin1String("revert")) && selected.isEmpty())
        || (action == QLatin1String("fork") && name.isEmpty()))) {
        return makeError(QStringLiteral("Choose a linked playlist diff and a valid action"), QStringLiteral("invalid-request"));
    }
    const bool argsRemote = args.value(QStringLiteral("remote_options")).toBool();
    const auto complete = [this, liveQueue, ephemeralIds, playNextBegin, playNextEnd, includeEphemeral, argsRemote,
                           queueRevision, playlistRevision, isLinkedTarget, edit, action, token, selected, name, actor]
        (const Playlist &pl, QVector<Track> baseTracks) -> QJsonObject {
        QJsonArray basis{pl.id, pl.coreId, static_cast<qint64>(queueRevision), static_cast<qint64>(playlistRevision),
                         includeEphemeral, playNextBegin, playNextEnd};
        for (const auto &track : baseTracks) {
            basis.append(QJsonArray{track.queueOccurrenceId, queuePlaylistCanonicalKey(track)});
        }
        const auto diffToken = sha256HexQ(QJsonDocument(basis).toJson(QJsonDocument::Compact));
        auto *session = m_core.m_queueSession;
        const bool linked = isLinkedTarget && session && pl.coreId == session->sourcePlaylistCoreId()
            && (!pl.coreId.isEmpty() || !session->playlistLinks().isEmpty());
        QueueSession::PlaylistLinks links;
        if (linked) links = projectPlaylistRows(baseTracks, session->playlistLinks(), liveQueue);
        const auto diff = computeQueuePlaylistDiff(baseTracks, liveQueue, ephemeralIds, playNextBegin,
                                                  playNextEnd, includeEphemeral, linked);
        if (!edit) {
            auto out = buildQueuePlaylistDiffReply(pl.id, pl.coreId, pl.name, liveQueue, diff);
            if (isLinkedTarget) {
                out.insert(QStringLiteral("diff_token"), diffToken);
                if (argsRemote) out.insert(QStringLiteral("can_push_remote"), !queueRemoteDestinations(liveQueue).isEmpty());
            }
            return out;
        }
        auto *player = m_core.m_player;
        if (!session || !player || session->sourceKind() != QLatin1String("playlist")
            || (pl.coreId.isEmpty() ? session->sourcePlaylistId() != pl.id : session->sourcePlaylistCoreId() != pl.coreId)
            || token != diffToken || queueRevision != player->queueRevision()
            || playlistRevision != session->playlistRevision()) {
            return makeError(QStringLiteral("The queue or backing playlist changed. Reopen the diff."),
                             QStringLiteral("stale-precondition"));
        }
        if (action == QLatin1String("fork")) {
            if (!session->forkQueueAsNewPlaylist(name, liveQueue)) {
                return makeError(QStringLiteral("Could not fork the queue"), QStringLiteral("playlist-error"));
            }
            return {{QStringLiteral("accepted"), true}};
        }
        QSet<int> hunks, valid;
        for (const auto &hunk : diff.hunks) {
            if (includeEphemeral || !hunk.ephemeralDetour) valid.insert(hunk.id);
        }
        for (const auto &id : selected) {
            if (!id.isDouble() || !valid.contains(id.toInt(-1))) {
                return makeError(QStringLiteral("A selected change is no longer in the diff"),
                                 QStringLiteral("stale-precondition"));
            }
            hunks.insert(id.toInt());
        }
        if (linked && session->playlistLinks().isEmpty() && !baseTracks.isEmpty() && !liveQueue.isEmpty())
            return makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition"));
        if (action == QLatin1String("apply")) {
            const auto priorLinks = session->playlistLinks();
            if (linked) session->setPlaylistLinks(std::move(links));
            const auto target = applySelectedDiffHunks(baseTracks, liveQueue, diff, hunks);
            if (session->applyTracksToBackingPlaylistFenced(target, {queueRevision, playlistRevision})
                != QueueSession::PreconditionStatus::Ok) {
                if (linked) session->setPlaylistLinks(priorLinks);
                return makeError(QStringLiteral("Could not apply the selected queue changes"), QStringLiteral("playlist-error"));
            }
        } else {
            if (linked) session->setPlaylistLinks(std::move(links));
            auto target = action == QLatin1String("reset") ? baseTracks : revertSelectedDiffHunks(baseTracks, liveQueue, diff, hunks);
            const auto current = player->currentOccurrenceId();
            int index = -1;
            if (!current.isEmpty()) {
                for (int row = 0; row < target.size(); ++row) {
                    if (target.at(row).queueOccurrenceId == current) { index = row; break; }
                }
            }
            player->resetQueue(target, index, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor, /*recordUndo=*/true);
            player->prepareNext();
            session->scheduleQueueStateSave();
        }
        return {{QStringLiteral("applied"), true}, {QStringLiteral("status"), m_core.ipcStatus()}};
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [ctx, playlistId, coreId, complete, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (playlistId > 0 && pl.id == playlistId)) {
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
                    Track track = res.value->tracks.value(it.occurrenceId);
                    if (track.path.isEmpty()) {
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
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database != nullptr ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    QVector<Track> baseTracks;
    baseTracks.reserve(items.size());
    for (qsizetype i = 0; i < items.size(); ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (track.path.isEmpty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
        }
        track.queueOccurrenceId = QString::number(it.id);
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
    QJsonArray explicitItems;
    bool hasExplicitItems = false;
    QJsonObject preview;
    QJsonObject basis, projection;
    QVector<RemotePlaylist::Row> rows;
    int skipped = 0;
    ExtensionPlaylistDetail before;
    RemotePlaylist::Plan plan;
};

QJsonArray RuntimeIpcV2::writableRemoteDestinations() const
{
    QJsonArray result;
    if (!m_core.m_extensions) return result;
    const auto routing = m_core.m_extensions->serviceRouting();
    for (const auto &status : m_core.m_extensions->extensions()) {
        if (const auto account = playlistAccount(status, *routing)) result.append(playlistDestination(*account, status));
    }
    return result;
}

QJsonArray RuntimeIpcV2::queueRemoteDestinations(const QVector<Track> &tracks) const
{
    QJsonArray result;
    if (!m_core.m_extensions) return result;
    const auto routing = m_core.m_extensions->serviceRouting();
    QSet<QString> eligible;
    for (const auto &track : tracks) {
        if (!track.hasServiceSource()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) eligible.insert(route.extensionId);
    }
    for (const auto &status : m_core.m_extensions->extensions()) {
        if (!eligible.contains(status.id)) continue;
        if (const auto account = playlistAccount(status, *routing)) result.append(playlistDestination(*account, status));
    }
    return result;
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistRemote(const QJsonObject &args)
{
    using namespace Qt::StringLiterals;
    using SourceKind = RemoteReview::SourceKind;
    auto *host = m_core.m_extensions;
    auto *session = m_core.m_queueSession;
    auto *player = m_core.m_player;
    if (!host || !session || !player) return makeError(u"Queue is unavailable."_s, u"not-found"_s);
    const auto action = args.value(u"action"_s).toString(u"destinations"_s);
    const bool commit = action == u"commit";
    const auto stale = makeError(u"The queue, playlist or account changed. Review again."_s, u"stale-precondition"_s);
    const auto invalid = makeError(u"Choose and confirm an editable remote playlist."_s, u"invalid-request"_s);
    if (action != u"destinations" && action != u"list" && action != u"review" && !commit) return invalid;
    if (!m_remoteRequest.expired()) return makeError(u"A playlist request is in progress."_s, u"busy"_s);

    const auto revision = player->queueRevision();
    const auto store = ObservedPlaylists(m_core.m_stores.profile());
    const auto observedId = args.value(u"observed_id"_s).toString();
    const QString corePlaylistId = args.contains(u"core_playlist_id"_s)
        ? args.value(u"core_playlist_id"_s).toString().trimmed()
        : args.value(u"core_id"_s).toString().trimmed();
    const qint64 legacyPlaylistId = args.value(u"playlist_id"_s).toInteger(0);
    const bool hasCoreParam = args.contains(u"core_playlist_id"_s) || args.contains(u"core_id"_s)
        || args.contains(u"playlist_id"_s);
    const bool hasCoreSource = !corePlaylistId.isEmpty() || legacyPlaylistId > 0;
    const bool hasExplicitItems = args.contains(u"items"_s);
    const bool standaloneFlag = args.value(u"standalone"_s).toBool();
    const auto requestedMode = args.value(u"mode"_s).toString(u"add"_s);

    if (!commit) {
        if (observedId.isEmpty() && (args.contains(u"observed_id"_s) || args.contains(u"diff_token"_s)
            || args.contains(u"hunk_ids"_s))) return invalid;
        if (hasCoreParam && !hasCoreSource) return invalid;
        if (!observedId.isEmpty() && hasCoreSource) return invalid;
        if (hasExplicitItems && (!args.value(u"items"_s).isArray() || !observedId.isEmpty() || hasCoreSource))
            return invalid;
        if (standaloneFlag && (!observedId.isEmpty() || hasCoreSource)) return invalid;
    }

    const SourceKind sourceKind = !observedId.isEmpty() ? SourceKind::Observed
        : hasCoreSource ? SourceKind::CorePlaylist
        : (hasExplicitItems || standaloneFlag) ? SourceKind::Standalone
        : SourceKind::Queue;

    QJsonArray destinations;
    QString only;
    QJsonObject observedSource;
    bool observedIndependent = false;
    if (!commit && sourceKind == SourceKind::Observed) {
        observedSource = store.read(observedId);
        if (observedSource.isEmpty() || observedSource.value(u"collection_kind"_s) != u"finite"_s) return stale;
        observedIndependent = observedSource.value(u"independent"_s).toBool();
        only = observedIndependent ? QString{} : observedSource.value(u"key"_s).toString();
        if (!observedIndependent && only.isEmpty()) return stale;
        if (observedIndependent) {
            destinations = writableRemoteDestinations();
        } else {
            const auto routing = host->serviceRouting();
            for (const auto &status : host->extensions()) {
                if (observedSource.value(u"extension"_s) != status.id) continue;
                const auto account = playlistAccount(status, *routing);
                if (account && observedSource.value(u"account"_s) == account->account
                    && observedSource.value(u"service"_s) == account->service)
                    destinations.append(playlistDestination(*account, status));
            }
        }
    } else if (!commit && (sourceKind == SourceKind::CorePlaylist || sourceKind == SourceKind::Standalone
                           || (action == u"destinations" && requestedMode == u"create"))) {
        destinations = writableRemoteDestinations();
    } else if (!commit) {
        destinations = queueRemoteDestinations(player->queue());
    }

    if (action == u"destinations") {
        if (sourceKind == SourceKind::CorePlaylist) {
            if (m_core.m_selectedHistory) {
                auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
                if (!reply) {
                    if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                            return reply(makeError(res.error.message.isEmpty() ? u"Playlist read failed"_s : res.error.message));
                        const Playlist *found = nullptr;
                        for (const Playlist &pl : res.value->playlists) {
                            if ((!corePlaylistId.isEmpty() && pl.coreId == corePlaylistId)
                                || (legacyPlaylistId > 0 && pl.id == legacyPlaylistId)) {
                                found = &pl;
                                break;
                            }
                        }
                        if (!found) return reply(makeError(u"Playlist not found"_s, u"not-found"_s));
                        reply({{u"destinations"_s, destinations},
                               {u"queue_revision"_s, static_cast<qint64>(revision)},
                               {u"queue_bound"_s, false},
                               {u"source_title"_s, found->name},
                               {u"source_complete"_s, true}});
                    });
                return {};
            }
            if (!m_core.m_playlistDb) return makeError(u"Playlist store is unavailable"_s);
            const Playlist pl = m_core.m_playlistDb->playlist(legacyPlaylistId);
            if (pl.id <= 0) return makeError(u"Playlist not found"_s, u"not-found"_s);
            return {{u"destinations"_s, destinations},
                    {u"queue_revision"_s, static_cast<qint64>(revision)},
                    {u"queue_bound"_s, false},
                    {u"source_title"_s, pl.name},
                    {u"source_complete"_s, true}};
        }
        QJsonObject out{{u"destinations"_s, destinations},
                        {u"queue_revision"_s, static_cast<qint64>(revision)},
                        {u"queue_bound"_s, sourceKind == SourceKind::Queue && requestedMode != u"create"}};
        if (sourceKind == SourceKind::Observed) {
            out.insert(u"source_title"_s, observedSource.value(u"title"_s).toString());
            out.insert(u"source_complete"_s, observedSource.value(u"complete"_s).toBool());
            out.insert(u"source_independent"_s, observedIndependent);
            out.insert(u"source_revision"_s, observedSource.value(u"revision"_s).toString());
        } else if (sourceKind == SourceKind::Standalone || requestedMode == u"create") {
            out.insert(u"source_complete"_s, true);
        }
        return out;
    }

    auto review = std::make_shared<RemoteReview>();
    if (commit) {
        if (!m_remoteReview) return stale;
        const QString reqId = args.value(u"review_id"_s).toString();
        const QString reqToken = args.value(u"review_token"_s).toString();
        if (reqId.isEmpty() && reqToken.isEmpty()) return stale;
        if (!reqId.isEmpty() && reqId != m_remoteReview->id) return stale;
        if (!reqToken.isEmpty() && reqToken != m_remoteReview->reviewToken) return stale;
        if (!m_remoteReview->plan.confirmed(args)) return invalid;
        review = std::exchange(m_remoteReview, {});
    } else {
        const auto extension = args.value(u"extension"_s).toString();
        const auto account = playlistAccount(host, extension);
        const bool checkQueueRevision = sourceKind == SourceKind::Queue;
        const bool isCreate = action == u"review" && requestedMode == u"create";
        const auto &allowedDests = isCreate ? writableRemoteDestinations() : destinations;
        if (!account || args.value(u"connection"_s) != account->connection.id
            || (checkQueueRevision && args.value(u"expected_queue_revision"_s).toInteger(-1) != static_cast<qint64>(revision))
            || !std::ranges::any_of(allowedDests, [&](const QJsonValue &row) {
                return row.toObject().value(u"extension"_s) == extension;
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
        review->playlist = args.value(u"remote_playlist"_s).toString();
        review->includeRecommendations = args.value(u"include_ephemeral"_s).toBool();
        review->desiredTitle = args.value(u"title"_s).toString();
        review->desiredDescription = args.value(u"description"_s).toString();
        review->hasExplicitItems = hasExplicitItems;
        if (hasExplicitItems) review->explicitItems = args.value(u"items"_s).toArray();
        if (action == u"review") {
            if (review->mode == u"create") {
                if (!review->playlist.trimmed().isEmpty()) return invalid;
                if (review->desiredTitle.trimmed().isEmpty() || review->desiredTitle.contains(QChar::Null)
                    || review->desiredDescription.contains(QChar::Null)) return invalid;
            } else {
                if (review->mode == u"selected" && (observedId.isEmpty() || observedIndependent
                    || review->includeRecommendations || args.value(u"hunk_ids"_s).toArray().isEmpty()
                    || args.value(u"diff_token"_s).toString().isEmpty())) return invalid;
                if (review->playlist.trimmed().isEmpty() || review->playlist.contains(QChar::Null)
                    || review->playlist.toUtf8().size() > 512 || (!only.isEmpty() && only != review->playlist)) return invalid;
            }
            if (sourceKind == SourceKind::Observed) {
                const bool hasToken = !args.value(u"diff_token"_s).toString().isEmpty();
                const bool hasHunks = args.contains(u"hunk_ids"_s);
                if (hasToken || hasHunks) {
                    if (!hasToken || !args.value(u"hunk_ids"_s).isArray()) return invalid;
                    review->preview = {{u"action"_s, u"preview"_s}, {u"id"_s, observedId},
                        {u"diff_token"_s, args.value(u"diff_token"_s)}, {u"hunk_ids"_s, args.value(u"hunk_ids"_s)}};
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
        QJsonArray items;
        for (const auto &row : r.rows) items.append(QJsonArray{row.item, row.key});
        const QJsonArray basis{
            r.account.extension, r.account.connection.id, r.account.account, r.account.service,
            r.mode, r.playlist, r.before.revision, r.desiredTitle, r.desiredDescription,
            items, r.sourceFingerprint,
        };
        return sha256HexQ(QJsonDocument(basis).toJson(QJsonDocument::Compact));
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
            QJsonArray fpBasis{u"standalone"_s};
            for (const auto &v : review->explicitItems) {
                if (v.isString()) {
                    const QString raw = v.toString().trimmed();
                    if (isExtensionMedia(raw)) {
                        const auto ref = MediaRef::fromUri(raw);
                        if (ref && ref->extensionId == account.extension && !ref->item.isEmpty()) {
                            rows.append({ref->item, {}, ref->item, {}});
                            fpBasis.append(ref->item);
                        } else {
                            ++skipped;
                        }
                    } else if (!raw.isEmpty()) {
                        rows.append({raw, {}, raw, {}});
                        fpBasis.append(raw);
                    } else {
                        ++skipped;
                    }
                } else if (v.isObject()) {
                    const auto obj = v.toObject();
                    const QString item = obj.value(u"item"_s).toString().trimmed();
                    const QString path = obj.value(u"path"_s).toString().trimmed();
                    const QString title = obj.value(u"title"_s).toString();
                    if (!item.isEmpty()) {
                        const QString ext = obj.value(u"extension"_s).toString();
                        const QString svc = obj.value(u"service"_s).toString();
                        if ((!ext.isEmpty() && ext != account.extension) || (!svc.isEmpty() && svc != account.service)) {
                            ++skipped;
                        } else {
                            rows.append({item, {}, title.isEmpty() ? item : title, {}});
                            fpBasis.append(item);
                        }
                    } else if (isExtensionMedia(path)) {
                        const auto ref = MediaRef::fromUri(path);
                        if (ref && ref->extensionId == account.extension && !ref->item.isEmpty()) {
                            rows.append({ref->item, {}, title.isEmpty() ? ref->item : title, {}});
                            fpBasis.append(ref->item);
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
            fpBasis.append(skipped);
            const QString fp = sha256HexQ(QJsonDocument(fpBasis).toJson(QJsonDocument::Compact));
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
            QVector<RemotePlaylist::Row> rows;
            int skipped = 0;
            for (qsizetype i = 0; i < queue.size(); ++i) {
                const auto &track = queue[i];
                const bool generated = session->generatedOccurrenceIds().contains(track.queueOccurrenceId);
                const bool temporary = session->ephemeralOccurrenceIds().contains(track.queueOccurrenceId)
                    || (i > player->queueIndex() && i < player->playNextInsertIndex());
                if (!track.hasServiceSource() || (generated ? !review->includeRecommendations : temporary)) {
                    ++skipped;
                    continue;
                }
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                const auto ref = MediaRef::fromUri(route.uri);
                if (route.status != ServiceRouteResult::Status::Routed || !ref || ref->extensionId != account.extension
                    || route.extensionId != account.extension || route.service != account.service
                    || (!route.connectionId.isEmpty() && route.connectionId != account.connection.id)) {
                    ++skipped;
                    continue;
                }
                rows.append({ref->item, {}, track.title, {}});
            }
            const QString fp = u"queue:%1:%2:%3"_s.arg(review->queue).arg(review->revision).arg(review->playlistRevision);
            finish(std::move(rows), skipped, {}, true, fp);
            return;
        }

        if (review->sourceKind == SourceKind::Observed) {
            auto extractObserved = [&](const QJsonObject &source, const QString &tag) -> bool {
                const bool indep = source.value(u"independent"_s).toBool();
                const bool comp = source.value(u"complete"_s).toBool();
                if (source.value(u"id"_s) != review->observedId || source.value(u"collection_kind"_s) != u"finite"_s)
                    return false;
                if (!indep) {
                    if (source.value(u"extension"_s) != account.extension || source.value(u"account"_s) != account.account
                        || source.value(u"service"_s) != account.service)
                        return false;
                    if (review->mode != u"create" && source.value(u"key"_s) != review->playlist) return false;
                }
                QVector<RemotePlaylist::Row> rows;
                int skipped = 0;
                QJsonArray fpItems;
                for (const auto &value : source.value(u"items"_s).toArray()) {
                    const auto row = value.toObject();
                    const auto listing = row.value(u"listing"_s).toObject();
                    const auto ref = listing.isEmpty() ? row.value(u"source"_s).toObject() : listing;
                    const QString rowExt = row.value(u"source_extension"_s).toString();
                    const QString rowAcct = row.value(u"source_account"_s).toString();
                    const QString key = ref.value(u"key"_s).toString();
                    const bool eligible = ref.value(u"service"_s) == account.service && !key.isEmpty()
                        && (rowExt.isEmpty() || rowExt == account.extension)
                        && (rowAcct.isEmpty() || rowAcct == account.account);
                    if (!eligible) {
                        if (!indep && !row.value(u"occurrence_key"_s).toString().isEmpty()) return false;
                        ++skipped;
                        continue;
                    }
                    const QString occKey = (indep || review->mode == u"create")
                        ? QString{} : row.value(u"occurrence_key"_s).toString();
                    rows.append({key, occKey, row.value(u"title"_s).toString(), {}});
                    fpItems.append(QJsonArray{key, occKey});
                }
                const QString title = source.value(u"title"_s).toString();
                const QJsonArray fpBasis{tag, review->observedId, source.value(u"revision"_s),
                                         source.value(u"diff_token"_s), title, comp, indep, fpItems, skipped};
                const QString fp = sha256HexQ(QJsonDocument(fpBasis).toJson(QJsonDocument::Compact));
                if (capture) review->independent = indep;
                finish(std::move(rows), skipped, title, comp, fp);
                return true;
            };

            if (!review->preview.isEmpty()) {
                auto projection = handleObservedDiff(review->preview);
                if (projection.contains(u"error"_s) || projection.value(u"stale"_s).toBool()) {
                    done(false);
                    return;
                }
                if (review->mode == u"selected") {
                    const auto sameSource = [&](const QJsonObject &source) {
                        return source.value(u"complete"_s).toBool() && !source.value(u"independent"_s).toBool()
                            && source.value(u"id"_s) == review->observedId
                            && source.value(u"extension"_s) == account.extension && source.value(u"account"_s) == account.account
                            && source.value(u"service"_s) == account.service && source.value(u"key"_s) == review->playlist;
                    };
                    const auto basis = store.read(review->observedId);
                    if (basis.isEmpty() || !sameSource(projection)
                        || projection.value(u"diff_token"_s) != review->preview.value(u"diff_token"_s)) {
                        done(false);
                        return;
                    }
                    projection.remove(u"latest_observation"_s);
                    if (capture) {
                        if (!sameSource(basis) || basis.value(u"collection_kind"_s) != u"finite"_s
                            || basis.value(u"latest_observation"_s).toString().isEmpty()) {
                            done(false);
                            return;
                        }
                        review->basis = basis;
                        review->projection = projection;
                        review->sourceTitle = projection.value(u"title"_s).toString();
                        review->sourceComplete = true;
                        review->sourceFingerprint = projection.value(u"diff_token"_s).toString();
                    }
                    done(basis == review->basis && projection == review->projection);
                    return;
                }
                if (!extractObserved(projection, u"observed-draft"_s)) done(false);
                return;
            }
            const auto saved = store.read(review->observedId);
            if (saved.isEmpty() || !extractObserved(saved, u"observed-head"_s)) done(false);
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
            QJsonArray fpBasis{pl.id, pl.coreId, pl.name};
            for (const auto &track : tracks) {
                fpBasis.append(QJsonArray{track.queueOccurrenceId, track.path, track.title,
                                          track.extensionConnectionId, track.extensionListingId});
                if (!track.hasServiceSource()) {
                    ++skipped;
                    continue;
                }
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                const auto ref = MediaRef::fromUri(route.uri);
                if (route.status != ServiceRouteResult::Status::Routed || !ref || ref->extensionId != acct.extension
                    || route.extensionId != acct.extension || route.service != acct.service
                    || (!route.connectionId.isEmpty() && route.connectionId != acct.connection.id)) {
                    ++skipped;
                    continue;
                }
                rows.append({ref->item, {}, track.title, {}});
            }
            const QString fp = sha256HexQ(QJsonDocument(fpBasis).toJson(QJsonDocument::Compact));
            if (capture) {
                review->rows = std::move(rows);
                review->skipped = skipped;
                review->sourceTitle = pl.name;
                review->sourceComplete = true;
                review->sourceFingerprint = fp;
                done(true);
            } else {
                done(rows == review->rows && skipped == review->skipped
                     && pl.name == review->sourceTitle && fp == review->sourceFingerprint);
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
                    const Playlist *found = nullptr;
                    for (const Playlist &pl : res.value->playlists) {
                        if ((!review->corePlaylistId.isEmpty() && pl.coreId == review->corePlaylistId)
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
                        Track track = res.value->tracks.value(it.occurrenceId);
                        if (track.path.isEmpty()) {
                            track.path = it.trackPath;
                            track.title = it.titleSnapshot;
                            track.artistName = it.artistSnapshot;
                            track.albumTitle = it.albumSnapshot;
                            track.durationMs = it.durationMs;
                            if (it.extensionListing) track.extensionListing = it.extensionListing;
                            if (!it.connectionId.isEmpty()) track.extensionConnectionId = it.connectionId;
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
        const QVector<PlaylistItem> items = self->m_core.m_playlistDb->items(review->legacyPlaylistId);
        QStringList paths;
        paths.reserve(items.size());
        for (const PlaylistItem &it : items) paths.push_back(it.trackPath);
        const QVector<Track> resolved = self->m_core.m_database
            ? self->m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
        QVector<Track> tracks;
        tracks.reserve(items.size());
        for (qsizetype i = 0; i < items.size(); ++i) {
            const PlaylistItem &it = items.at(i);
            Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
            if (track.path.isEmpty()) {
                track.path = it.trackPath;
                track.title = it.titleSnapshot;
                track.artistName = it.artistSnapshot;
                track.albumTitle = it.albumSnapshot;
                track.durationMs = it.durationMs;
            }
            track.queueOccurrenceId = QString::number(it.id);
            tracks.push_back(std::move(track));
        }
        finishTracks(pl, std::move(tracks));
    };

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(u"Deferred IPC reply is unavailable."_s);
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_remoteRequest = send;
    const auto &account = review->account;

    if (action == u"list") {
        const auto cursor = args.value(u"cursor"_s).toString();
        host->listExtensionPlaylists(account.extension, cursor, [send, bound, only, cursor, stale, review, self]
            (Async::Result<ExtensionPlaylistList> result) {
                if (!bound() || (review->sourceKind == SourceKind::Queue
                    && (!self->m_core.m_player || self->m_core.m_player->queueRevision() != review->revision)))
                    return (*send)(stale);
                if (!result.ok() || !result.value) return (*send)(makeError(result.error.message, result.error.code));
                if (!cursor.isEmpty() && result.value->nextCursor == cursor) return (*send)(stale);
                (*send)({{u"playlists"_s, RemotePlaylist::editableTargets(*result.value, only)},
                         {u"next_cursor"_s, result.value->nextCursor},
                         {u"can_create"_s, true}});
            }, account.connection.id);
        return {};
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
                auto out = review->plan.createPreview(review->skipped);
                out.insert(u"review_id"_s, review->id);
                out.insert(u"review_token"_s, review->reviewToken);
                out.insert(u"queue_revision"_s, static_cast<qint64>(review->revision));
                out.insert(u"queue_bound"_s, review->sourceKind == SourceKind::Queue);
                out.insert(u"source_fingerprint"_s, review->sourceFingerprint);
                return (*send)(out);
            }
            const auto &target = review->account;
            if (!bound() || host->activeConnectionId(target.extension) != target.connection.id)
                return (*send)(stale);
            host->applyExtensionPlaylistDiff(target.extension, {}, {}, review->plan.ops,
                [self, host, review, store, bound, send](Async::Result<ExtensionPlaylistApplyResult> applied) {
                    auto uncertain = makeError(u"Could not verify the created playlist. Check the service before retrying."_s,
                                               u"playlist_edit_uncertain"_s);
                    if (!bound()) return (*send)(uncertain);
                    if (!applied.ok() || !applied.value) {
                        if (!applied.error.code.isEmpty() && applied.error.code != u"timeout")
                            return (*send)(makeError(applied.error.message.isEmpty()
                                ? u"Could not create the playlist on the service."_s : applied.error.message,
                                applied.error.code));
                        return (*send)(uncertain);
                    }
                    const QString createdId = applied.value->playlistId;
                    readRemotePlaylist(host, review->account, createdId,
                        [self, review, store, bound, send, applied = std::move(applied), uncertain, createdId]
                        (ExtensionPlaylistDetail after, Async::Error failure) {
                            if (!bound() || !failure.isEmpty()
                                || !RemotePlaylist::verifiedCreate(review->plan, *applied.value, after)) {
                                auto outcome = uncertain;
                                outcome.insert(u"remote_playlist"_s, createdId);
                                return (*send)(outcome);
                            }
                            const auto &owner = review->account;
                            const auto saved = store.preserveRemote(owner.extension, owner.account,
                                owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                            if (!saved.isEmpty()) self->notifyPlaylistsChanged();
                            const auto summary = saved.isEmpty()
                                ? u"Created and verified on the service. Reload to save the service version."_s
                                : u"Created playlist on the service and saved it locally."_s;
                            (*send)({{u"verified"_s, true}, {u"create"_s, true}, {u"created"_s, true},
                                {u"mode"_s, u"create"_s}, {u"revision"_s, after.revision}, {u"ordering"_s, after.ordering},
                                {u"remote_playlist"_s, after.playlistId}, {u"playlist_id"_s, after.playlistId},
                                {u"title"_s, after.title}, {u"description"_s, review->plan.description},
                                {u"queue_revision"_s, static_cast<qint64>(review->revision)},
                                {u"review_id"_s, review->id}, {u"review_token"_s, review->reviewToken},
                                {u"extension"_s, owner.extension}, {u"connection"_s, owner.connection.id},
                                {u"generation"_s, owner.connection.generation}, {u"service"_s, owner.service},
                                {u"complete"_s, true}, {u"count"_s, after.items.size()},
                                {u"added"_s, review->plan.added}, {u"add_count"_s, review->plan.added},
                                {u"moved"_s, 0}, {u"readded"_s, 0}, {u"removed"_s, 0},
                                {u"skipped"_s, review->skipped}, {u"skipped_count"_s, review->skipped},
                                {u"observed_id"_s, saved.value(u"id"_s)},
                                {u"verified_observation"_s, saved.value(u"revision"_s)},
                                {u"summary"_s, summary}});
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
                    if (!error.isEmpty()) return (*send)(makeError(error.message, error.code));
                    if (!commit) {
                        if (review->mode == u"selected") {
                            review->plan = RemotePlaylist::planSelected(full, review->basis, review->projection,
                                                                        review->preview.value(u"hunk_ids"_s).toArray());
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
                        auto out = review->plan.preview(full);
                        if (!review->plan.ops.isEmpty()) {
                            review->id = mintUuidString();
                            review->before = std::move(full);
                            review->reviewToken = computeReviewToken(*review);
                            self->m_remoteReview = review;
                        }
                        out.insert(u"review_id"_s, review->id);
                        out.insert(u"review_token"_s, review->reviewToken);
                        out.insert(u"queue_revision"_s, static_cast<qint64>(review->revision));
                        out.insert(u"queue_bound"_s, review->sourceKind == SourceKind::Queue);
                        out.insert(u"source_fingerprint"_s, review->sourceFingerprint);
                        out.insert(u"skipped"_s, review->skipped);
                        out.insert(u"skipped_count"_s, review->skipped);
                        return (*send)(out);
                    }
                    if (!RemotePlaylist::sameSnapshot(review->before, full)) return (*send)(stale);
                    const auto &target = review->account;
                    const auto saved = store.preserveRemote(target.extension, target.account, target.connection.generation,
                                                            target.service, full);
                    const auto recoveryId = saved.value(u"id"_s).toString();
                    const auto recoveryRevision = saved.value(u"revision"_s).toString();
                    if (recoveryId.isEmpty() || recoveryRevision.isEmpty() || !saved.value(u"complete"_s).toBool()
                        || (review->mode == u"selected" && recoveryId != review->basis.value(u"id"_s).toString()))
                        return (*send)(makeError(u"Could not save a full recovery copy. No changes sent."_s, u"recovery-failed"_s));
                    if (review->mode == u"selected") review->basis.insert(u"latest_observation"_s, recoveryRevision);
                    if (!bound() || host->activeConnectionId(target.extension) != target.connection.id)
                        return (*send)(stale);
                    host->applyExtensionPlaylistDiff(target.extension, review->playlist, full.revision, review->plan.ops,
                        [self, host, review, resolveSource, store, bound, send, recoveryId, recoveryRevision]
                        (Async::Result<ExtensionPlaylistApplyResult> applied) {
                            auto uncertain = makeError(u"Could not verify the remote edit. Check the playlist and local recovery copy before reviewing again."_s,
                                                       u"playlist_edit_uncertain"_s);
                            uncertain.insert(u"recovery_id"_s, recoveryId);
                            uncertain.insert(u"recovery_revision"_s, recoveryRevision);
                            if (!bound()) return (*send)(uncertain);
                            readRemotePlaylist(host, review->account, review->playlist,
                                [self, review, resolveSource, store, bound, send, applied = std::move(applied),
                                 uncertain, recoveryId, recoveryRevision]
                                (ExtensionPlaylistDetail after, Async::Error failure) {
                                    if (!bound() || !failure.isEmpty()) return (*send)(uncertain);
                                    const auto &plan = review->plan;
                                    if (!applied.ok() || !applied.value
                                        || !RemotePlaylist::verified(review->before, plan, *applied.value, after)) {
                                        if (applied.error.code == u"revision_conflict")
                                            return (*send)(makeError(u"Playlist revision changed. Review again."_s, applied.error.code));
                                        auto outcome = uncertain;
                                        outcome.insert(u"revision"_s, after.revision);
                                        if (RemotePlaylist::matchesEffects(review->before, plan, after))
                                            outcome.insert(u"error"_s, u"The service now shows the requested changes, but acknowledgement failed. Do not resend."_s);
                                        else if (RemotePlaylist::sameSnapshot(review->before, after))
                                            outcome.insert(u"error"_s, u"The playlist still looks unchanged. Check the service before reviewing again."_s);
                                        else
                                            outcome.insert(u"error"_s, u"The playlist changed, but differs from the plan. Check the service and local recovery copy."_s);
                                        return (*send)(outcome);
                                    }
                                    auto finishReply = [self, review, store, send, after = std::move(after),
                                                        recoveryId, recoveryRevision](bool canReconcile) mutable {
                                        const auto &appliedPlan = review->plan;
                                        const bool selected = appliedPlan.mode == u"selected";
                                        const bool sync = appliedPlan.mode == u"sync";
                                        bool reconciled = false;
                                        if (selected && canReconcile) {
                                            auto local = review->preview;
                                            local.insert(u"action"_s, u"apply"_s);
                                            const auto savedDraft = self->handleObservedDiff(local);
                                            reconciled = !savedDraft.contains(u"error"_s) && savedDraft.contains(u"diff_token"_s);
                                        }
                                        const auto &owner = review->account;
                                        const auto verified = store.preserveRemote(owner.extension, owner.account,
                                            owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                                        if (sync && canReconcile && review->sourceKind == SourceKind::Observed
                                            && !review->independent && review->skipped == 0 && review->sourceComplete
                                            && !verified.isEmpty() && verified.value(u"id"_s).toString() == review->observedId) {
                                            const auto verifiedRev = verified.value(u"revision"_s).toString();
                                            if (!review->preview.isEmpty()
                                                && !review->preview.value(u"hunk_ids"_s).toArray().isEmpty()) {
                                                auto local = review->preview;
                                                local.insert(u"action"_s, u"apply"_s);
                                                (void)self->handleObservedDiff(local);
                                            }
                                            if (!verifiedRev.isEmpty()) {
                                                const auto fresh = self->handleObservedDiff({{u"id"_s, review->observedId}});
                                                if (!fresh.contains(u"error"_s)
                                                    && fresh.value(u"follow_observation"_s).toString() == verifiedRev) {
                                                    const auto followed = self->handleObservedDiff({
                                                        {u"action"_s, u"follow"_s},
                                                        {u"id"_s, review->observedId},
                                                        {u"diff_token"_s, fresh.value(u"diff_token"_s)},
                                                        {u"observation"_s, verifiedRev},
                                                    });
                                                    if (!followed.contains(u"error"_s)) reconciled = true;
                                                }
                                            }
                                        }
                                        if (!verified.isEmpty()) self->notifyPlaylistsChanged();
                                        const auto summary = verified.isEmpty()
                                            ? u"Verified on the service. Reload to save the service version. Do not resend."_s
                                            : selected && !reconciled
                                            ? u"Verified on the service. The local draft needs review. Do not resend."_s
                                            : appliedPlan.switchOnly() ? u"Verified Manual order. Review again to plan moves."_s
                                            : selected ? u"Verified and saved the selected changes locally."_s
                                            : sync ? u"Verified and synced playlist changes on the service."_s
                                            : u"Verified the updated playlist on the service."_s;
                                        (*send)({{u"verified"_s, true}, {u"revision"_s, after.revision}, {u"ordering"_s, after.ordering},
                                            {u"remote_playlist"_s, review->playlist}, {u"remote_revision"_s, review->before.revision},
                                            {u"queue_revision"_s, static_cast<qint64>(review->revision)}, {u"review_id"_s, review->id},
                                            {u"review_token"_s, review->reviewToken},
                                            {u"extension"_s, review->account.extension}, {u"connection"_s, review->account.connection.id},
                                            {u"generation"_s, review->account.connection.generation}, {u"service"_s, review->account.service},
                                            {u"complete"_s, true}, {u"count"_s, after.items.size()},
                                            {u"added"_s, appliedPlan.added}, {u"moved"_s, appliedPlan.moved},
                                            {u"readded"_s, appliedPlan.readded}, {u"removed"_s, appliedPlan.removed},
                                            {u"title"_s, after.title},
                                            {u"recovery_id"_s, recoveryId}, {u"recovery_revision"_s, recoveryRevision},
                                            {u"replan_required"_s, appliedPlan.switchOnly()},
                                            {u"verified_observation"_s, verified.value(u"revision"_s)},
                                            {u"draft_reconciled"_s, reconciled}, {u"summary"_s, summary}});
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
    return {};
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistSync(const QJsonObject &args, const QString &effectiveActor)
{
    const QString direction = args.value(QStringLiteral("direction")).toString().trimmed().toLower();
    if (direction != QLatin1String("queue_to_playlist") && direction != QLatin1String("playlist_to_queue")) {
        return makeError(
            QStringLiteral("queue-playlist-sync \"direction\" must be queue_to_playlist or playlist_to_queue"),
            QStringLiteral("invalid-request"));
    }

    qint64 playlistId = args.value(QStringLiteral("playlist_id")).toInteger(0);
    QString coreId = args.value(QStringLiteral("core_id")).toString().trimmed();
    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return {
            {QStringLiteral("error"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("code"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("message"),
             QStringLiteral("Queue is not linked to a playlist and no playlist_id was provided")},
        };
    }

    const auto queueRevision = m_core.m_player ? m_core.m_player->queueRevision() : 0;
    const auto playlistRevision = m_core.m_queueSession ? m_core.m_queueSession->playlistRevision() : 0;
    const auto stale = [this, queueRevision, playlistRevision, revision = m_playlistsRevision] {
        return !m_core.m_player || !m_core.m_queueSession || revision != m_playlistsRevision
            || m_core.m_player->queueRevision() != queueRevision
            || m_core.m_queueSession->playlistRevision() != playlistRevision;
    };
    if (args.contains(QStringLiteral("expected_playlist_revision"))
        && args.value(QStringLiteral("expected_playlist_revision")).toInteger(-1) != static_cast<qint64>(m_playlistsRevision))
        return makeError(QStringLiteral("The playlist changed"), QStringLiteral("stale-precondition"));
    if (args.contains(QStringLiteral("expected_queue_revision"))
        && args.value(QStringLiteral("expected_queue_revision")).toInteger(-1) != static_cast<qint64>(queueRevision))
        return makeError(QStringLiteral("The queue changed"), QStringLiteral("stale-precondition"));

    auto applyPlaylistToQueue = [this, effectiveActor, stale](const Playlist &pl, QVector<Track> tracks,
                                                       bool deferred) -> QJsonObject {
        if (m_core.m_queueSession == nullptr || m_core.m_player == nullptr) {
            return makeError(QStringLiteral("Queue session is unavailable"));
        }
        if (pl.itemCount > 0 && tracks.isEmpty()) {
            return makeError(QStringLiteral("No playlist tracks are available. Queue unchanged."),
                             QStringLiteral("unplayable-playlist"));
        }
        m_core.hydrateExtensionTracks(tracks);
        if (stale()) return makeError(QStringLiteral("The queue or playlist changed"), QStringLiteral("stale-precondition"));
        const bool alreadyLinked = m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
            && (pl.coreId.isEmpty() ? m_core.m_queueSession->sourcePlaylistId() == pl.id
                                    : m_core.m_queueSession->sourcePlaylistCoreId() == pl.coreId);
        if (!alreadyLinked) {
            m_core.m_queueSession->setQueueIdentity(
                mintUuidString(),
                QStringLiteral("playlist"), pl.id, pl.name, pl.coreId);
        }
        if (alreadyLinked && !pl.coreId.isEmpty() && m_core.m_queueSession->playlistLinks().isEmpty()
            && !tracks.isEmpty() && !m_core.m_player->queue().isEmpty())
            return makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition"));
        m_core.m_queueSession->setPlaylistLinks(projectPlaylistRows(
            tracks, m_core.m_queueSession->playlistLinks(), m_core.m_player->queue()));
        m_core.m_queueSession->setBasePlaylistTracks(tracks);
        const quint64 revBefore = m_core.m_player->queueRevision();
        m_core.m_queueSession->resetQueueToBasePlaylistFenced({}, effectiveActor);
        if (!tracks.isEmpty()) {
            m_core.m_queueSession->setBasePlaylistTracks(m_core.m_player->queue());
        }
        if (deferred && !m_core.m_inIpcCommand && m_core.m_player->queueRevision() == revBefore) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(
                QStringLiteral("queue"),
                {QStringLiteral("queue-playlist-sync"), QStringLiteral("queue")},
                effectiveActor);
        }
        QJsonObject out{
            {QStringLiteral("playlist_id"), pl.id},
            {QStringLiteral("direction"), QStringLiteral("playlist_to_queue")},
            {QStringLiteral("track_count"), static_cast<int>(tracks.size())},
            {QStringLiteral("status"), m_core.ipcStatus()},
        };
        if (!pl.coreId.isEmpty()) out.insert(QStringLiteral("core_id"), pl.coreId);
        return out;
    };

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                    (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (playlistId > 0 && pl.id == playlistId)) {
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
                        Track track = res.value->tracks.value(it.occurrenceId);
                        if (track.path.isEmpty()) {
                            track.path = it.trackPath;
                            track.title = it.titleSnapshot;
                            track.artistName = it.artistSnapshot;
                            track.albumTitle = it.albumSnapshot;
                            track.durationMs = it.durationMs;
                        }
                        if (!track.path.isEmpty()) {
                            track.queueOccurrenceId = it.occurrenceId;
                            tracks.push_back(std::move(track));
                        }
                    }
                    (*sharedReply)(applyPlaylistToQueue(targetPlaylist, std::move(tracks), /*deferred=*/true));
                    return;
                }

                // queue_to_playlist on Core store.
                QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
                auto runCoreSync = [this, targetPlaylist, existingItems, sharedReply, stale](QVector<Track> tracks) mutable {
                    if (stale()) {
                        (*sharedReply)(makeError(QStringLiteral("The queue or playlist changed"), QStringLiteral("stale-precondition")));
                        return;
                    }
                    using namespace muzaiten::domain;
                    const bool linked = m_core.m_queueSession->sourcePlaylistCoreId() == targetPlaylist.coreId;
                    if (linked && !existingItems.isEmpty() && m_core.m_queueSession->playlistLinks().isEmpty()) {
                        (*sharedReply)(makeError(QStringLiteral("Reopen the playlist to identify its queue rows"), QStringLiteral("stale-precondition")));
                        return;
                    }
                    const std::string playlistCore = targetPlaylist.coreId.toStdString();

                    QHash<QString, std::string> existingByOcc;
                    QHash<QString, QVector<std::string>> existingByRec;
                    QHash<QString, QVector<std::string>> existingByBound;
                    QHash<QString, QVector<std::string>> existingByPath;
                    std::vector<std::string> allExistingOrder;
                    allExistingOrder.reserve(static_cast<std::size_t>(existingItems.size()));
                    for (const PlaylistItem &it : existingItems) {
                        if (it.occurrenceId.isEmpty()) continue;
                        const std::string occ = it.occurrenceId.toStdString();
                        allExistingOrder.push_back(occ);
                        existingByOcc.insert(it.occurrenceId, occ);
                        if (!it.recordingId.isEmpty()) existingByRec[it.recordingId].push_back(occ);
                        if (!it.boundSourceId.isEmpty()) existingByBound[it.boundSourceId].push_back(occ);
                        if (!it.trackPath.isEmpty()) existingByPath[it.trackPath].push_back(occ);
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

                    QSet<QString> usedOccs;
                    const auto takeUnused = [&](const QHash<QString, QVector<std::string>> &table, const QString &key) -> std::string {
                        if (key.isEmpty()) return {};
                        const auto it = table.constFind(key);
                        if (it == table.cend()) return {};
                        for (const std::string &cand : it.value()) {
                            const QString qCand = QString::fromStdString(cand);
                            if (!usedOccs.contains(qCand)) return cand;
                        }
                        return {};
                    };

                    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
                        const Track &t = tracks.at(i);
                        std::string matched;
                        const auto id = linked ? m_core.m_queueSession->playlistLinks().value(t.queueOccurrenceId)
                                               : t.queueOccurrenceId;
                        if (existingByOcc.contains(id) && !usedOccs.contains(id)) matched = existingByOcc.value(id);
                        if (!linked && matched.empty() && t.localCatalogue && !t.localCatalogue->recording.isEmpty()) {
                            matched = takeUnused(existingByRec, t.localCatalogue->recording);
                        }
                        if (!linked && matched.empty()) {
                            const QString boundKey = t.localFile ? t.localFile->id : t.extensionListingId;
                            matched = takeUnused(existingByBound, boundKey);
                        }
                        if (!linked && matched.empty() && !t.path.isEmpty()) {
                            matched = takeUnused(existingByPath, t.path);
                        }
                        if (!matched.empty()) {
                            usedOccs.insert(QString::fromStdString(matched));
                            state->resolvedOrder.push_back(std::move(matched));
                        } else {
                            state->newTrackIndices.push_back(static_cast<int>(state->resolvedOrder.size()));
                            state->resolvedOrder.push_back({});
                            state->newInputs.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
                        }
                    }

                    for (const std::string &existingId : state->initialOrder) {
                        if (!usedOccs.contains(QString::fromStdString(existingId))) {
                            state->toRemove.push_back(existingId);
                        }
                    }

                    // Committing playlist commands advances the playlist revision.
                    auto finish = [this, state, queue = m_core.m_queueSession->queueId()]() {
                        if (m_core.m_queueSession && m_core.m_queueSession->queueId() == queue
                            && m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
                            && m_core.m_queueSession->sourcePlaylistCoreId() == state->targetPlaylist.coreId) {
                            QueueSession::PlaylistLinks links;
                            for (qsizetype i = 0; i < state->liveTracks.size(); ++i)
                                links.insert(state->liveTracks.at(i).queueOccurrenceId, QString::fromStdString(state->resolvedOrder.at(i)));
                            m_core.m_queueSession->setPlaylistLinks(std::move(links));
                            m_core.m_queueSession->setBasePlaylistTracks(state->liveTracks);
                            m_core.m_queueSession->bumpPlaylistRevision();
                        }
                        notifyPlaylistsChanged();
                        if (*state->reply) {
                            (*state->reply)({
                                {QStringLiteral("playlist_id"), state->targetPlaylist.id},
                                {QStringLiteral("core_id"), state->targetPlaylist.coreId},
                                {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
                                {QStringLiteral("track_count"), static_cast<int>(state->liveTracks.size())},
                                {QStringLiteral("status"), m_core.ipcStatus()},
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
                    if (!t.hasServiceSource() && !isExtensionMedia(t.path) && !t.path.isEmpty()
                        && (!t.localFile || !t.localCatalogue)) {
                        missingLocalPaths.push_back(t.path);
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
                                QHash<QString, Track> byPath;
                                for (const Track &t : *candRes.value) {
                                    if (!t.path.isEmpty()) byPath.insert(t.path, t);
                                }
                                for (const int idx : missingLocalIndices) {
                                    auto it = byPath.constFind(liveQueue.at(idx).path);
                                    if (it != byPath.cend()) {
                                        if (!liveQueue[idx].localFile) liveQueue[idx].localFile = it->localFile;
                                        if (!liveQueue[idx].localCatalogue) liveQueue[idx].localCatalogue = it->localCatalogue;
                                    }
                                }
                            }
                            runCoreSync(std::move(liveQueue));
                        });
                }
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }

    if (direction == QLatin1String("playlist_to_queue")) {
        const QVector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
        QStringList paths;
        paths.reserve(items.size());
        for (const PlaylistItem &it : items) {
            if (!it.trackPath.isEmpty()) paths.push_back(it.trackPath);
        }
        const QVector<Track> resolved = m_core.m_database != nullptr
            ? m_core.m_database->tracksForPaths(paths)
            : QVector<Track>{};
        QVector<Track> tracks;
        tracks.reserve(items.size());
        for (qsizetype i = 0; i < items.size(); ++i) {
            const PlaylistItem &it = items.at(i);
            Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
            if (t.path.isEmpty()) {
                t.path = it.trackPath;
                t.title = it.titleSnapshot;
                t.artistName = it.artistSnapshot;
                t.albumTitle = it.albumSnapshot;
                t.durationMs = it.durationMs;
            }
            t.queueOccurrenceId = QString::number(it.id);
            if (!t.path.isEmpty()) tracks.push_back(std::move(t));
        }
        return applyPlaylistToQueue(pl, std::move(tracks), /*deferred=*/false);
    }

    // queue_to_playlist on Legacy store.
    const QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
    const bool isLinkedTarget = hasLinked && m_core.m_queueSession->sourcePlaylistId() == playlistId;
    if (isLinkedTarget) {
        if (!m_core.m_queueSession->applyTracksToBackingPlaylist(liveQueue, QStringLiteral("IPC sync"))) {
            return makeError(QStringLiteral("Failed to update playlist from queue"));
        }
    } else {
        const QVector<PlaylistItem> currentItems = m_core.m_playlistDb->items(playlistId);
        QHash<QString, QVector<qint64>> idsByPath;
        QSet<qint64> allCurrentIds;
        for (const PlaylistItem &item : currentItems) {
            allCurrentIds.insert(item.id);
            idsByPath[item.trackPath].push_back(item.id);
        }
        QHash<QString, int> cursorByPath;
        QSet<qint64> keptIds;
        QVector<qint64> desiredIds;
        desiredIds.reserve(liveQueue.size());
        for (const Track &t : liveQueue) {
            if (t.path.isEmpty()) continue;
            qint64 itemId = 0;
            const auto it = idsByPath.constFind(t.path);
            if (it != idsByPath.cend()) {
                int &cursor = cursorByPath[t.path];
                if (cursor < it.value().size()) {
                    itemId = it.value().at(cursor++);
                }
            }
            if (itemId <= 0) {
                itemId = m_core.m_playlistDb->addItem(playlistId, playlistItemFromTrack(t));
                if (itemId <= 0) {
                    return makeError(m_core.m_playlistDb->lastError());
                }
            }
            keptIds.insert(itemId);
            desiredIds.push_back(itemId);
        }
        for (const qint64 existingId : allCurrentIds) {
            if (!keptIds.contains(existingId)) {
                if (!m_core.m_playlistDb->removeItem(existingId)) {
                    return makeError(m_core.m_playlistDb->lastError());
                }
            }
        }
        if (!desiredIds.isEmpty() && !m_core.m_playlistDb->reorderItems(playlistId, desiredIds)) {
            return makeError(m_core.m_playlistDb->lastError());
        }
        notifyPlaylistsChanged();
    }
    return {
        {QStringLiteral("playlist_id"), pl.id},
        {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
        {QStringLiteral("track_count"), static_cast<int>(liveQueue.size())},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}


void enrichObservedReadRecord(QJsonObject &record, const ObservedPlaylists &store,
                              AppCore &core, const ServiceRoutingTable &routing,
                              const muzaiten::domain::HistoryPath *selectedHistory)
{
    const QJsonArray rawItems = record.value("items"_L1).toArray();
    if (rawItems.isEmpty()) return;

    const auto receipts = store.readArtworkReceipts(rawItems);
    const QString topExtension = record.value("extension"_L1).toString();
    const QString topAccount = record.value("account"_L1).toString();
    const QString topService = record.value("service"_L1).toString();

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

    QJsonArray enriched;
    for (qsizetype i = 0; i < rawItems.size(); ++i) {
        QJsonObject row = rawItems.at(i).toObject();
        const QString kind = row.value("kind"_L1).toString();
        const bool isTrackKind = kind.isEmpty() || kind == "track"_L1 || kind == "recording"_L1;
        QString rowExtension = row.value("source_extension"_L1).toString();
        if (rowExtension.isEmpty()) rowExtension = topExtension;
        QString rowAccount = row.value("source_account"_L1).toString();
        if (rowAccount.isEmpty()) rowAccount = topAccount;

        const QJsonObject source = row.value("source"_L1).toObject();
        const QJsonObject listing = row.value("listing"_L1).toObject();
        const QJsonObject delivery = listing.isEmpty() ? source : listing;
        const QString sourceKey = source.value("key"_L1).toString();
        const QString key = delivery.value("key"_L1).toString();
        const QString topItem = row.value("item"_L1).toString();
        const bool deliveryMatches = !listing.isEmpty() || topItem.isEmpty() || topItem == sourceKey;
        const QString mediaUri = (isTrackKind && deliveryMatches && !rowExtension.isEmpty() && !key.isEmpty()
                                  && !key.startsWith("batch:"_L1) && !sourceKey.startsWith("batch:"_L1)
                                  && !key.contains(QChar::Null))
            ? MediaRef{rowExtension, key}.toUri()
            : QString{};

        // Expose extension_connection_id only for non-public rows whose account pin matches
        // the active verified provider session.
        QString connectionId;
        const QString scope = delivery.value("scope"_L1).toString();
        if (scope != "public"_L1 && !rowExtension.isEmpty() && !rowAccount.isEmpty()) {
            const auto provider = ObservedPlayback::activeProvider(routing, rowExtension);
            QString service = delivery.value("service"_L1).toString();
            if (service.isEmpty()) service = topService;
            if (provider && rowAccount == provider->activeAccountId
                && !service.isEmpty() && provider->services.contains(service)) {
                connectionId = provider->activeConnectionId;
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
        if (i < receipts.size()) {
            const auto &receipt = receipts.at(i);
            if (recordingId.isEmpty() && !receipt.recordingId.isEmpty()) recordingId = receipt.recordingId;
            if (listingId.isEmpty() && !receipt.listingId.isEmpty()) listingId = receipt.listingId;
            if (artworkSha256.isEmpty() && !receipt.sha256.isEmpty()) artworkSha256 = receipt.sha256;
        }
        if (!recordingId.isEmpty() && releaseId.isEmpty()) {
            releaseId = resolveReleaseForRecording(recordingId);
        }

        Track track;
        track.path = mediaUri;
        track.extensionConnectionId = connectionId;
        track.extensionArtworkRef = artworkRef;
        track.extensionArtworkSha256 = artworkSha256;
        track.extensionListingId = listingId;
        if (!recordingId.isEmpty() || !releaseId.isEmpty()) {
            LocalCatalogueIdentity cat;
            cat.recording = recordingId;
            cat.release = releaseId;
            track.localCatalogue = std::move(cat);
        }
        const QString artworkKey = RuntimeIpcV2::artworkKeyForTrack(track);

        if (!mediaUri.isEmpty()) {
            row.insert("path"_L1, mediaUri);
            row.insert("extension_id"_L1, rowExtension);
        }
        if (!connectionId.isEmpty()) row.insert("extension_connection_id"_L1, connectionId);
        if (!artworkRef.isEmpty()) row.insert("extension_artwork_ref"_L1, artworkRef);
        if (!artworkSha256.isEmpty()) row.insert("extension_artwork_sha256"_L1, artworkSha256);
        if (!listingId.isEmpty()) row.insert("listing_id"_L1, listingId);
        if (!recordingId.isEmpty()) row.insert("recording_id"_L1, recordingId);
        if (!releaseId.isEmpty()) row.insert("release_id"_L1, releaseId);
        if (!artworkKey.isEmpty()) row.insert("artwork_key"_L1, artworkKey);
        enriched.append(std::move(row));
    }
    record.insert("items"_L1, std::move(enriched));
}

QJsonObject RuntimeIpcV2::handleObservedPlaylists(const QJsonObject &args, const QString &actor)
{
    using namespace Qt::StringLiterals;
    const ObservedPlaylists store(m_core.m_stores.profile());
    const auto routing = m_core.serviceRouting();
    const auto withConnection = [routing](QJsonObject record) {
        const auto provider = ObservedPlayback::activeProvider(*routing, record.value("extension"_L1).toString());
        if (provider && record.value("account"_L1) == provider->activeAccountId
            && provider->services.contains(record.value("service"_L1).toString()))
            record.insert("live_connection"_L1, provider->activeConnectionId);
        return record;
    };
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto id = args.value(QStringLiteral("id")).toString();
    const auto revision = args.value(QStringLiteral("revision")).toString();
    QString error;
    QJsonObject result;
    if (action == QLatin1String("list")) {
        QJsonArray playlists;
        for (const auto &entry : store.list(&error)) playlists.append(withConnection(entry.toObject()));
        result.insert(QStringLiteral("playlists"), playlists);
    } else if (action == QLatin1String("history") && !id.isEmpty()) {
        result.insert(QStringLiteral("playlists"), store.history(id, &error));
    } else if (action == QLatin1String("read")) {
        if (!id.isEmpty()) result = store.read(id, revision, &error);
        else if (revision.isEmpty()) {
            result = store.lookup(args.value(QStringLiteral("service")).toString(),
                                  args.value(QStringLiteral("account")).toString(),
                                  args.value(QStringLiteral("key")).toString(), &error);
        }
        if (error.isEmpty() && !result.isEmpty()) {
            result = withConnection(result);
            enrichObservedReadRecord(result, store, m_core, *routing, m_core.m_selectedHistory.get());
        }
    } else if (action == QLatin1String("recover") && !id.isEmpty() && !revision.isEmpty()) {
        const auto selected = store.read(id, revision, &error);
        if (!selected.isEmpty()) {
            result = store.fork(args.value(QStringLiteral("title")).toString(),
                                selected.value(QStringLiteral("items")).toArray(), &error);
            if (!result.isEmpty()) notifyPlaylistsChanged();
        }
    } else if (action == "save"_L1) {
        const QString routeIdStr = args.value("route_id"_L1).toString().trimmed();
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
        if (args.contains("serial"_L1)) {
            const auto serialVal = args.value("serial"_L1);
            const qint64 serialInt = serialVal.toInteger(-1);
            if (!serialVal.isDouble() || serialInt <= 0
                || static_cast<double>(serialInt) != serialVal.toDouble()
                || static_cast<quint64>(serialInt) != routeIt->lastDetailSerial) {
                return makeError(u"Playlist view changed. Reload it and try again."_s, u"stale-precondition"_s);
            }
        }
        const bool isGenerated = routeIt->lastDetailResult->detailDynamic
            || routeIt->lastDetailResult->collectionKind == "generated"_L1;
        const bool isEditable = rootItem->editable.value_or(false) && !isGenerated;
        if (args.contains("independent"_L1) && !args.value("independent"_L1).isBool())
            return makeError(u"\"independent\" must be a boolean"_s, u"invalid-request"_s);
        const bool independent = args.contains("independent"_L1)
            ? args.value("independent"_L1).toBool()
            : !isEditable;
        const auto payload = muzaiten::runtime_ipc_detail::catalogueResultToJson(
            routeId, routeIt->lastDetailSerial, *routeIt->lastDetailResult);
        if (!independent) {
            result = observeCatalogueResult(payload, &error);
            if (result.isEmpty()) {
                return makeError(error.isEmpty() ? u"Could not save playlist"_s : error,
                                 error.contains(u"matching provider"_s) ? u"stale-precondition"_s : u"playlist-archive"_s);
            }
            result = withConnection(result);
        } else {
            auto observation = payload;
            if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting()))
                return makeError(u"Open the matching provider account and refresh the playlist."_s,
                                 u"stale-precondition"_s);
            const auto session = observation.value("session"_L1).toObject();
            const QString extId = session.value("extension_id"_L1).toString();
            const qint64 generation = session.value("connection_generation"_L1).toInteger();
            const QString accountPin = observation.value("account_pin"_L1).toString();
            const auto services = routing->declaredServices(extId);
            auto items = observation.value("items"_L1).toArray();
            for (qsizetype i = 0; i < items.size(); ++i) {
                auto row = items.at(i).toObject();
                row.insert("source_extension"_L1, extId);
                row.insert("source_account"_L1, accountPin);
                row.insert("source_generation"_L1, generation);
                const auto source = row.value("source"_L1).toObject();
                const auto listing = row.value("listing"_L1).toObject();
                if (!services.contains(source.value("service"_L1).toString())
                    || (!listing.isEmpty() && !services.contains(listing.value("service"_L1).toString()))) {
                    row.insert("exclude_artwork"_L1, true);
                }
                items.replace(i, row);
            }
            QString title = args.value("title"_L1).toString().trimmed();
            if (title.isEmpty()) {
                const auto rootObj = observation.value("item"_L1).toObject();
                title = rootObj.value("title"_L1).toString().trimmed();
                if (title.isEmpty()) title = rootObj.value("name"_L1).toString().trimmed();
                if (title.isEmpty()) title = rootObj.value("source"_L1).toObject().value("key"_L1).toString().trimmed();
            }
            result = store.fork(title, items, &error, /*captureArtwork=*/true);
            if (!result.isEmpty()) {
                notifyPlaylistsChanged();
                result = withConnection(result);
            }
        }
    } else if (action == QLatin1String("export") && !id.isEmpty()) {
        const auto file = args["file"_L1].toString();
        if (args.contains("file"_L1) && (file.isEmpty() || revision.isEmpty()))
            return makeError(u"Choose a new .mzt file and a saved revision."_s);
        const auto profile = args.value("profile"_L1).toString();
        if (args.contains("profile"_L1) && profile != "private"_L1 && profile != "sharing"_L1)
            return makeError(u"Choose a private or sharing profile."_s);
        if (args.contains("include_personal"_L1) && (!args.value("include_personal"_L1).isBool()
            || profile != "sharing"_L1)) return makeError(u"Personal inclusion requires the sharing profile."_s);
        result = store.exportMzt(id, revision, &error, profile == "sharing"_L1,
                                 args.value("include_personal"_L1).toBool(), file);
    } else if (action == "play"_L1 && !id.isEmpty() && !revision.isEmpty()) {
        const auto occurrence = args["occurrence_id"_L1].toString();
        if (args.contains("occurrence_id"_L1) && occurrence.isEmpty()) return makeError(u"Invalid saved track."_s);
        if (m_core.m_shutdownStarted || !m_core.m_extensions || !m_core.m_queueSession || !m_core.m_player)
            return makeError(u"Playback is unavailable."_s);
        const auto current = store.read(id, {}, &error);
        if (current["revision"_L1] != revision)
            return makeError(u"Saved playlist changed. Reload it and try again."_s, u"stale-precondition"_s);
        const auto draft = handleObservedDiff({{"id"_L1, id}, {"action"_L1, "read"_L1}}, actor);
        if (draft["stale"_L1].toBool(true) || draft["revision"_L1] != revision)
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
        for (const auto &value : draft["hunks"_L1].toArray()) {
            const auto change = value.toObject();
            if (change["kind"_L1] == "add"_L1 && !playable.contains(change["to"_L1].toInt(-1)))
                return makeError(u"Review unavailable additions before playing this draft."_s,
                                 u"unplayable-playlist-item"_s);
        }
        if (!m_core.m_queueSession->detachObservedQueue())
            return makeError(u"Could not save the playlist draft."_s, u"playlist-error"_s);
        auto receipt = m_core.submitQueueTracks(selection->tracks, AppCore::QueuePlacement::Replace,
                                                true, selection->start, actor);
        if (!receipt.contains("error"_L1)) {
            m_core.m_queueSession->linkObserved(current, selection->occurrences, selection->rows, true);
            receipt.insert("status"_L1, m_core.ipcStatus());
        }
        return receipt;
    } else {
        return makeError(QStringLiteral("Invalid observed playlist request"), QStringLiteral("invalid-request"));
    }
    if (!error.isEmpty()) return makeError(error, QStringLiteral("playlist-archive"));
    if (result.isEmpty()) return makeError(QStringLiteral("Playlist revision unavailable"), QStringLiteral("not-found"));
    return result;
}


QJsonObject RuntimeIpcV2::handlePlaylistsList(const QJsonObject &args)
{
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 0, 0, kMaxCollectionLimit);
    const PlaylistPageEnvelope pageEnv = capturePlaylistPageEnvelope(m_core.m_ipc);

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, std::nullopt, /*includeItems=*/false,
            [revision = m_playlistsRevision, offset, limit, pageEnv, ctx,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlists read failed") : res.error.message));
                    return;
                }
                const auto &playlists = res.value->playlists;
                const int total = static_cast<int>(playlists.size());
                const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
                QJsonObject out{
                    {QStringLiteral("revision"), static_cast<qint64>(revision)},
                    {QStringLiteral("total_count"), total},
                    {QStringLiteral("offset"), start},
                    {QStringLiteral("limit"), limit},
                };
                fillBoundedPlaylistReplyArray(out, QStringLiteral("playlists"), total, start, maxEnd, pageEnv,
                                              [&playlists](int i) {
                                                  return playlistSummaryToJson(playlists.at(i), 0, /*isCore=*/true);
                                              });
                reply(std::move(out));
            });
        return {};
    }

    QVector<Playlist> pls;
    if (m_core.m_playlistDb != nullptr) {
        pls = m_core.m_playlistDb->playlists();
    }
    const int total = static_cast<int>(pls.size());
    const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
    QHash<qint64, QVector<PlaylistItem>> itemsMap;
    if (m_core.m_playlistDb != nullptr && start < maxEnd) {
        QVector<qint64> ids;
        ids.reserve(maxEnd - start);
        for (int i = start; i < maxEnd; ++i) ids.push_back(pls.at(i).id);
        itemsMap = m_core.m_playlistDb->itemsForPlaylists(ids);
    }
    QJsonObject out{
        {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
    };
    fillBoundedPlaylistReplyArray(out, QStringLiteral("playlists"), total, start, maxEnd, pageEnv,
                                  [&pls, &itemsMap](int i) {
                                      const Playlist &pl = pls.at(i);
                                      qint64 totalMs = 0;
                                      for (const PlaylistItem &item : itemsMap.value(pl.id)) {
                                          totalMs += std::max<qint64>(0, item.durationMs);
                                      }
                                      return playlistSummaryToJson(pl, totalMs, /*isCore=*/false);
                                  });
    return out;
}

// A collection revision alone cannot distinguish two orders returned across an
// asynchronous read. Bind the displayed playlist and its complete ordered IDs.
static QString playlistBasis(const Playlist &playlist, const QVector<PlaylistItem> &items)
{
    QJsonArray order{playlist.id, playlist.coreId};
    for (const auto &item : items)
        order.append(playlist.coreId.isEmpty() ? QJsonValue(item.id) : QJsonValue(item.occurrenceId));
    return sha256HexQ(QJsonDocument(order).toJson(QJsonDocument::Compact));
}

QJsonObject RuntimeIpcV2::handlePlaylistTracks(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("playlist-tracks requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);
    const PlaylistPageEnvelope pageEnv = capturePlaylistPageEnvelope(m_core.m_ipc);

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [this, ctx, id, coreId, offset, limit, pageEnv, revision = m_playlistsRevision,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (id > 0 && pl.id == id)) {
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
                QJsonObject out{
                    {QStringLiteral("revision"), static_cast<qint64>(revision)},
                    {QStringLiteral("playlist_basis"), playlistBasis(*found, items)},
                    {QStringLiteral("playlist"), playlistSummaryToJson(*found, totalMs, /*isCore=*/true)},
                    {QStringLiteral("total_count"), total},
                    {QStringLiteral("offset"), start},
                    {QStringLiteral("limit"), limit},
                };
                QVector<Track> sliceTracks;
                sliceTracks.reserve(std::max(0, maxEnd - start));
                for (int i = start; i < maxEnd; ++i) {
                    const PlaylistItem &it = items.at(i);
                    Track track = res.value->tracks.value(it.occurrenceId);
                    if (track.path.isEmpty()) {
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
                fillBoundedPlaylistReplyArray(out, QStringLiteral("items"), total, start, maxEnd, pageEnv,
                                              [this, &items, &sliceTracks, start](int i) {
                                                  return playlistTrackJson(items.at(i), serializeTrack(sliceTracks.at(i - start)));
                                              });
                reply(std::move(out));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    qint64 totalMs = 0;
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        totalMs += std::max<qint64>(0, it.durationMs);
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    const int total = static_cast<int>(items.size());
    const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
    Playlist summary = pl;
    summary.itemCount = total;
    QJsonObject out{
        {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
        {QStringLiteral("playlist_basis"), playlistBasis(pl, items)},
        {QStringLiteral("playlist"), playlistSummaryToJson(summary, totalMs, /*isCore=*/false)},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
    };
    QVector<Track> sliceTracks;
    sliceTracks.reserve(std::max(0, maxEnd - start));
    for (int i = start; i < maxEnd; ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (track.path.isEmpty()) {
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
    fillBoundedPlaylistReplyArray(out, QStringLiteral("items"), total, start, maxEnd, pageEnv,
                                  [this, &items, &sliceTracks, start](int i) {
                                      return playlistTrackJson(items.at(i), serializeTrack(sliceTracks.at(i - start)));
                                  });
    return out;
}

void RuntimeIpcV2::readPlaylistAlbums(const QJsonObject &args, bool create,
    std::function<void(const QVector<Track> &, std::optional<std::uint64_t>)> apply, IpcServer::Reply reject)
{
    using namespace Qt::StringLiterals;
    const auto current = [this, args, create] {
        return args.value(u"store_generation"_s) == QJsonValue(m_core.ipcStoreGeneration())
            && args.value(u"library_revision"_s).toInteger(-1) == static_cast<qint64>(m_libraryRevision)
            && (create || args.value(u"playlists_revision"_s).toInteger(-1) == static_cast<qint64>(m_playlistsRevision));
    };
    const auto keys = args.value(u"albums"_s).toArray();
    const auto artists = args.value(u"album_artists"_s).toArray();
    if (keys.isEmpty() || keys.size() != artists.size() || args.contains(u"paths"_s) || args.contains(u"tracks"_s)
        || args.contains(u"items"_s)) {
        reject(makeError(u"Supply complete album selections"_s, u"invalid-request"_s));
        return;
    }
    const bool core = bool(m_core.m_selectedHistory);
    QStringList albums;
    QSet<QPair<QString, QString>> seen;
    for (qsizetype i = 0; i < keys.size(); ++i) {
        const auto key = keys.at(i).toString();
        const auto artist = artists.at(i).toString();
        const auto identity = qMakePair(key, core ? QString{} : artist);
        if (key.isEmpty() || key.contains(QChar::Null) || !artists.at(i).isString() || artist.contains(QChar::Null)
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
        query.showPlaceholders = m_core.m_state->setting(u"scan.guessedPlaceholders"_s, u"0"_s) == u"1"_s;
        reader->localCatalogue(ctx->token(), 1, std::move(query), std::move(finish));
        return;
    }
    reader->read(ctx->token(), 1, [albums, artists](LibraryReader::Stores &stores) {
        LibraryReader::CatalogueRows rows;
        QHash<QPair<QString, QString>, QVector<Track>> groups;
        for (const auto &track : stores.library.allTracks(albums)) {
            if (track.path.isEmpty()) return LibraryReader::CatalogueRows{};
            groups[{track.albumTitle, track.albumArtistName}].append(track);
        }
        for (qsizetype i = 0; i < albums.size(); ++i) {
            const auto group = groups.constFind({albums.at(i), artists.at(i).toString()});
            if (group == groups.cend()) return LibraryReader::CatalogueRows{};
            rows.tracks += *group;
        }
        return rows;
    }, std::move(finish));
}

bool RuntimeIpcV2::parsePlaylistAddInputs(const QJsonObject &args, QVector<PlaylistTrackInput> &out, QString &errorOut)
{
    using namespace Qt::StringLiterals;
    out.clear();
    const bool hasPaths = args.contains(u"paths"_s);
    const bool hasItems = args.contains(u"items"_s);
    const bool hasTracks = args.contains(u"tracks"_s);
    if (hasPaths && !args.value(u"paths"_s).isArray()) {
        errorOut = u"Invalid playlist paths"_s;
        return false;
    }
    if (hasItems && !args.value(u"items"_s).isArray()) {
        errorOut = u"Invalid playlist items"_s;
        return false;
    }
    if (hasTracks && !args.value(u"tracks"_s).isArray()) {
        errorOut = u"Invalid playlist tracks"_s;
        return false;
    }
    if (hasItems && hasTracks) {
        errorOut = u"Supply either items or tracks, not both"_s;
        return false;
    }

    const auto parseStructuredArray = [&](const QJsonArray &arr) -> bool {
        out.reserve(arr.size());
        for (const auto &value : arr) {
            if (!value.isObject()) {
                errorOut = u"Each playlist item must be an object"_s;
                return false;
            }
            const QJsonObject obj = value.toObject();
            const QJsonValue pathVal = obj.value(u"path"_s);
            if (!pathVal.isString()) {
                errorOut = u"Invalid playlist path"_s;
                return false;
            }
            PlaylistTrackInput entry;
            entry.path = pathVal.toString();
            if (entry.path.isEmpty() || entry.path.contains(QChar::Null)) {
                errorOut = u"Invalid playlist path"_s;
                return false;
            }
            entry.isExtension = isExtensionMedia(entry.path);
            if (entry.isExtension && !MediaRef::fromUri(entry.path)) {
                errorOut = u"Invalid extension media URI"_s;
                return false;
            }
            entry.extensionConnectionId = obj.value(u"extension_connection_id"_s).toString();
            if (entry.extensionConnectionId.isEmpty())
                entry.extensionConnectionId = obj.value(u"connection_id"_s).toString();
            entry.recordingId = obj.value(u"recording_id"_s).toString();
            entry.listingId = obj.value(u"listing_id"_s).toString();
            entry.title = obj.value(u"title"_s).toString();
            entry.artist = obj.value(u"artist"_s).toString();
            entry.album = obj.value(u"album"_s).toString();
            if (obj.contains(u"duration_ms"_s)) {
                entry.durationMs = std::max<qint64>(0, obj.value(u"duration_ms"_s).toInteger(0));
            } else if (obj.contains(u"duration_sec"_s)) {
                entry.durationMs = std::max<qint64>(0, static_cast<qint64>(obj.value(u"duration_sec"_s).toDouble(0.0) * 1000.0));
            }
            const QJsonObject catObj = obj.value(u"catalogue"_s).isObject() ? obj.value(u"catalogue"_s).toObject() : obj;
            const QString routeText = catObj.contains(u"route_id"_s)
                ? catObj.value(u"route_id"_s).toString()
                : catObj.value(u"catalogue_route"_s).toString();
            const qint64 serialVal = catObj.contains(u"serial"_s)
                ? catObj.value(u"serial"_s).toInteger(0)
                : catObj.value(u"catalogue_serial"_s).toInteger(0);
            if (!routeText.isEmpty() && serialVal > 0) {
                const QString parsedRoute = parseCanonicalUuid(routeText);
                if (!parsedRoute.isEmpty()) {
                    entry.catalogueRouteId = parsedRoute;
                    entry.catalogueSerial = static_cast<quint64>(serialVal);
                    entry.hasCatalogueCoords = true;
                    entry.catalogueDetail = catObj.contains(u"detail"_s)
                        ? catObj.value(u"detail"_s).toBool(false)
                        : catObj.value(u"catalogue_detail"_s).toBool(false);
                    const QJsonValue rowVal = catObj.contains(u"row"_s)
                        ? catObj.value(u"row"_s)
                        : catObj.value(u"catalogue_row"_s);
                    if (rowVal.isDouble()) {
                        const qint64 rowIdx = rowVal.toInteger(-1);
                        if (rowIdx >= 0) entry.catalogueRow = static_cast<qsizetype>(rowIdx);
                    }
                }
            }
            out.push_back(std::move(entry));
        }
        return true;
    };

    if (hasItems || hasTracks) {
        const QJsonArray structured = args.value(hasItems ? u"items"_s : u"tracks"_s).toArray();
        if (!parseStructuredArray(structured)) return false;
        if (hasPaths) {
            const QJsonArray pathsArr = args.value(u"paths"_s).toArray();
            if (pathsArr.size() != out.size()) {
                errorOut = u"Playlist paths and items count mismatch"_s;
                return false;
            }
            for (qsizetype i = 0; i < pathsArr.size(); ++i) {
                if (!pathsArr.at(i).isString() || pathsArr.at(i).toString() != out.at(i).path) {
                    errorOut = u"Playlist paths and items mismatch"_s;
                    return false;
                }
            }
        }
        return true;
    }

    if (hasPaths) {
        const QJsonArray pathsArr = args.value(u"paths"_s).toArray();
        out.reserve(pathsArr.size());
        for (const auto &value : pathsArr) {
            if (!value.isString()) {
                errorOut = u"Invalid playlist paths"_s;
                return false;
            }
            const QString path = value.toString();
            if (path.isEmpty() || path.contains(QChar::Null)) {
                errorOut = u"Invalid playlist paths"_s;
                return false;
            }
            PlaylistTrackInput entry;
            entry.path = path;
            entry.isExtension = isExtensionMedia(path);
            if (entry.isExtension && !MediaRef::fromUri(path)) {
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
    const auto targetRef = MediaRef::fromUri(input.path);
    const auto routing = m_core.serviceRouting();

    auto matchesTarget = [&](const QString &candidatePath) {
        if (candidatePath == input.path) return true;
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

    if (out.track.path.isEmpty()) {
        if (auto cached = findCachedExtensionTrack(input.path, input.extensionConnectionId)) {
            out.track = std::move(*cached);
        }
    }

    if (out.track.path.isEmpty() && m_core.m_player != nullptr) {
        for (const Track &queued : m_core.m_player->queue()) {
            if (!matchesTarget(queued.path)) continue;
            if (!input.extensionConnectionId.isEmpty() && !queued.extensionConnectionId.isEmpty()
                && queued.extensionConnectionId != input.extensionConnectionId)
                continue;
            out.track = queued;
            break;
        }
    }

    if (out.track.path.isEmpty()) {
        out.track.path = input.path;
    }
    if (!input.extensionConnectionId.isEmpty() && out.track.extensionConnectionId.isEmpty()
        && !out.track.isPublicExtensionListing()) {
        out.track.extensionConnectionId = input.extensionConnectionId;
    }
    if (out.track.title.isEmpty() && !input.title.isEmpty()) out.track.title = input.title;
    if (out.track.artistName.isEmpty() && !input.artist.isEmpty()) out.track.artistName = input.artist;
    if (out.track.albumTitle.isEmpty() && !input.album.isEmpty()) out.track.albumTitle = input.album;
    if (out.track.durationMs <= 0 && input.durationMs > 0) out.track.durationMs = input.durationMs;
    if (out.track.title.isEmpty() && targetRef) out.track.title = targetRef->item;
    if (!input.recordingId.isEmpty() && (!out.track.localCatalogue || out.track.localCatalogue->recording.isEmpty())) {
        if (!out.track.localCatalogue) out.track.localCatalogue.emplace();
        out.track.localCatalogue->recording = input.recordingId;
    }
    if (!input.listingId.isEmpty() && out.track.extensionListingId.isEmpty()) {
        out.track.extensionListingId = input.listingId;
    }
    return out;
}

void RuntimeIpcV2::resolveCorePlaylistInputs(
    QVector<PlaylistTrackInput> inputs,
    std::function<void(QVector<Track>, std::optional<std::uint64_t>, bool admittedExtension)> done,
    std::function<void(QJsonObject)> reject)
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
        std::function<void(QJsonObject)> reject;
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
            if (!t.localCatalogue || t.localCatalogue->recording.isEmpty()) return false;
            if (!t.extensionListingId.startsWith(QLatin1String("listing_"))) return false;
            const auto rec = core->find(t.localCatalogue->recording.toStdString());
            const auto lst = core->find(t.extensionListingId.toStdString());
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
                if (!t.extensionListingId.startsWith(QLatin1String("listing_"))) {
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
                        || entry.track.localCatalogue->recording.isEmpty()
                        || !entry.track.extensionListingId.startsWith(QLatin1String("listing_"))) {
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
                            || resItem.track->localCatalogue->recording.isEmpty()
                            || !resItem.track->extensionListingId.startsWith(QLatin1String("listing_"))) {
                            state->reject(makeError(resItem.error.isEmpty()
                                ? QStringLiteral("Could not admit extension track for playlist")
                                : resItem.error));
                            return;
                        }
                        Track merged = (*extEntries)[fallbackIndices.at(i)].track;
                        merged.localCatalogue = resItem.track->localCatalogue;
                        merged.extensionListingId = resItem.track->extensionListingId;
                        if (resItem.track->extensionListing) merged.extensionListing = resItem.track->extensionListing;
                        if (merged.extensionConnectionId.isEmpty() && !resItem.track->extensionConnectionId.isEmpty()) {
                            merged.extensionConnectionId = resItem.track->extensionConnectionId;
                        }
                        rehydrate.push_back(std::move(merged));
                    }
                    m_core.hydrateExtensionTracks(rehydrate, /*fresherLive=*/false, /*patchLiveQueue=*/false);
                    for (qsizetype i = 0; i < fallbackIndices.size(); ++i) {
                        auto &dst = (*extEntries)[fallbackIndices.at(i)];
                        dst.track = std::move(rehydrate[i]);
                        dst.ready = dst.track.localCatalogue
                            && !dst.track.localCatalogue->recording.isEmpty()
                            && dst.track.extensionListingId.startsWith(QLatin1String("listing_"));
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
                        dst.track.localCatalogue->recording = QString::fromStdString(outcome->observation->subject);
                        dst.track.localCatalogue->observedRecording = dst.track.localCatalogue->recording;
                        dst.track.extensionListingId = QString::fromStdString(outcome->observation->listing);
                        QVector<Track> one{dst.track};
                        m_core.hydrateExtensionTracks(one, /*fresherLive=*/false, /*patchLiveQueue=*/false);
                        dst.track = std::move(one.front());
                        dst.ready = dst.track.localCatalogue
                            && !dst.track.localCatalogue->recording.isEmpty()
                            && dst.track.extensionListingId.startsWith(QLatin1String("listing_"));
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
                state->reject(makeError(res.error.message.isEmpty()
                    ? QStringLiteral("Invalid playlist paths") : res.error.message));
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
        const QVector<Track> dbTracks = m_core.m_database ? m_core.m_database->tracksForPaths(localPaths) : QVector<Track>{};
        for (qsizetype i = 0; i < localIndices.size(); ++i) {
            const qsizetype outIdx = localIndices.at(i);
            const auto &in = inputs.at(outIdx);
            if (strictLocalFiles) {
                if (!in.path.startsWith(u'/') || !pathIsFileQ(in.path) || !pathIsReadableQ(in.path)) {
                    errorOut = QStringLiteral("Playlist track is unavailable");
                    return false;
                }
                Track t = m_core.ipcPathTrack(sources, in.path);
                if (t.path != in.path) {
                    errorOut = QStringLiteral("Playlist track is unavailable");
                    return false;
                }
                out[outIdx] = std::move(t);
            } else {
                Track t = (i < dbTracks.size() && !dbTracks.at(i).path.isEmpty()) ? dbTracks.at(i) : Track{};
                if (t.path.isEmpty()) {
                    t.path = absoluteFilePathQ(in.path);
                    t.title = in.title.isEmpty() ? completeBaseNameQ(t.path) : in.title;
                    t.artistName = in.artist;
                    t.albumTitle = in.album;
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

QJsonObject RuntimeIpcV2::enrichObservedAddArgs(const QJsonObject &args) const
{
    using namespace Qt::StringLiterals;
    if (args.value(u"action"_s).toString() != u"add"_s
        || args.contains(u"queue_index"_s) || args.contains(u"source_id"_s)) {
        return args;
    }
    const bool hasDirect = args.contains(u"items"_s) || args.contains(u"tracks"_s)
        || args.contains(u"paths"_s) || args.contains(u"track"_s) || args.contains(u"path"_s);
    if (!hasDirect) return args;

    QJsonObject normalized = args;
    if (args.contains(u"track"_s) && !args.contains(u"items"_s) && !args.contains(u"tracks"_s)) {
        normalized.insert(u"items"_s, QJsonArray{args.value(u"track"_s)});
        normalized.remove(u"track"_s);
    } else if (args.contains(u"path"_s) && !args.contains(u"paths"_s)
               && !args.contains(u"items"_s) && !args.contains(u"tracks"_s)) {
        normalized.insert(u"paths"_s, QJsonArray{args.value(u"path"_s)});
        normalized.remove(u"path"_s);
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
            if (t.path.isEmpty()) {
                t.path = in.path;
                t.title = in.title.isEmpty() ? completeBaseNameQ(in.path) : in.title;
                t.artistName = in.artist;
                t.albumTitle = in.album;
                t.durationMs = in.durationMs;
            }
            resolved[idx] = std::move(t);
        }
    }

    QJsonArray enriched;
    for (const Track &t : resolved) {
        QJsonObject obj{
            {u"path"_s, t.path},
            {u"title"_s, t.title},
            {u"artist"_s, t.artistName},
            {u"album"_s, t.albumTitle},
            {u"duration_ms"_s, t.durationMs},
        };
        if (!t.extensionConnectionId.isEmpty()) obj.insert(u"extension_connection_id"_s, t.extensionConnectionId);
        if (t.localCatalogue && !t.localCatalogue->recording.isEmpty())
            obj.insert(u"recording_id"_s, t.localCatalogue->recording);
        if (!t.extensionListingId.isEmpty()) obj.insert(u"listing_id"_s, t.extensionListingId);
        if (t.extensionListing) {
            obj.insert(u"extension_service"_s, t.extensionListing->service);
            obj.insert(u"extension_key"_s, t.extensionListing->key);
            obj.insert(u"extension_owner"_s, t.extensionListing->ownerExtension);
            obj.insert(u"extension_account_scoped"_s, t.extensionListing->accountScoped);
        }
        enriched.append(std::move(obj));
    }
    QJsonObject out = args;
    out.remove(u"tracks"_s);
    out.remove(u"paths"_s);
    out.remove(u"track"_s);
    out.remove(u"path"_s);
    out.insert(u"items"_s, std::move(enriched));
    return out;
}

QJsonObject RuntimeIpcV2::handlePlaylistCreate(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-create needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    const QString comment = args.value(QStringLiteral("comment")).toString();
    const bool editions = args.contains(QStringLiteral("albums")) || args.contains(QStringLiteral("album_artists"));
    if (editions && !m_core.m_selectedHistory) {
        if (!m_core.m_playlistDb) return makeError(QStringLiteral("Playlist store is unavailable"));
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        readPlaylistAlbums(args, true, [this, permit, name, comment, reply](const QVector<Track> &tracks, auto) {
            if (!*permit) return;
            auto &db = *m_core.m_playlistDb;
            QVector<PlaylistItem> items;
            for (const auto &track : tracks) items.append(playlistItemFromTrack(track));
            if (!db.beginBatch()) {
                reply(makeError(db.lastError()));
                return;
            }
            const auto id = db.createPlaylist(name, comment);
            if (!id || db.appendItems(id, items).size() != items.size() || !db.commitBatch()) {
                const auto error = db.lastError();
                db.rollbackBatch();
                reply(makeError(error));
                return;
            }
            notifyPlaylistsChanged();
            reply({{QStringLiteral("id"), id}, {QStringLiteral("name"), name}, {QStringLiteral("comment"), comment},
                   {QStringLiteral("added"), tracks.size()}, {QStringLiteral("is_core"), false}});
        }, reply);
        return {};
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
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                    (*sharedReply)({
                        {QStringLiteral("core_id"), QString::fromStdString(out->playlistId.value_or(""))},
                        {QStringLiteral("name"), name},
                        {QStringLiteral("comment"), comment},
                        {QStringLiteral("added"), static_cast<int>(out->occurrenceIds.size())},
                        {QStringLiteral("is_core"), true},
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
                [sharedReply](QJsonObject err) mutable {
                    if (*sharedReply) (*sharedReply)(std::move(err));
                });
        }
        return {};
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
    const qint64 id = m_core.m_playlistDb->createPlaylist(name, comment);
    if (id == 0) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    int added = 0;
    if (!resolvedTracks.isEmpty()) {
        QVector<PlaylistItem> items;
        items.reserve(resolvedTracks.size());
        for (const Track &t : resolvedTracks) {
            items.push_back(playlistItemFromTrack(t));
        }
        added = static_cast<int>(m_core.m_playlistDb->appendItems(id, items).size());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("comment"), comment},
        {QStringLiteral("added"), added},
        {QStringLiteral("is_core"), false},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistRename(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-rename needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    if (args.contains(QStringLiteral("comment")) && args.value(QStringLiteral("truncated")).toBool(false)) {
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
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.name = name.toStdString();
        if (args.contains(QStringLiteral("comment"))) {
            cmd.description = args.value(QStringLiteral("comment")).toString().toStdString();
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
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("name"), name},
                    {QStringLiteral("renamed"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-rename requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->renamePlaylist(id, name)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    if (args.contains(QStringLiteral("comment"))) {
        m_core.m_playlistDb->setPlaylistComment(id, args.value(QStringLiteral("comment")).toString());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("renamed"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistDelete(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-delete in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("deleted"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-delete requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->deletePlaylist(id)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("deleted"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistEdit(const QString &command, const QJsonObject &args, const QString &actor)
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
    const auto id = args.value(QStringLiteral("id")).toInteger();
    const auto coreId = args.value(QStringLiteral("core_id")).toString();
    const bool core = bool(m_core.m_selectedHistory);
    if ((core && !m_core.m_catalogueOwner) || (!core && !m_core.m_playlistDb))
        return makeError(QStringLiteral("Playlist store is unavailable"));
    if (id <= 0 && (!core || coreId.isEmpty()))
        return makeError(QStringLiteral("A playlist id is required"), QStringLiteral("invalid-request"));

    const auto itemId = args.value(QStringLiteral("item_id")).toInteger(-1);
    const auto occurrence = args.value(QStringLiteral("occurrence_id")).toString();
    const auto index = args.value(QStringLiteral("index")).toInteger(-1);
    const auto path = args.value(QStringLiteral("path")).toString();
    const bool clear = args.value(QStringLiteral("clear")).toBool();
    const auto comment = args.value(QStringLiteral("comment"));
    const bool hasItem = args.contains(QStringLiteral("item_id")) || args.contains(QStringLiteral("occurrence_id"))
        || args.contains(QStringLiteral("index"));
    if ((action == Action::Match && (!hasItem || clear == !path.isEmpty()))
        || (action == Action::Comment && !comment.isString()))
        return makeError(QStringLiteral("Supply an item and a replacement or clear flag, or a comment to edit"), QStringLiteral("invalid-request"));
    if (action == Action::Comment && args.value(QStringLiteral("truncated")).toBool(false))
        return makeError(QStringLiteral("Refusing to overwrite a comment from a truncated copy"),
                         QStringLiteral("truncated-comment"));

    const bool editions = action == Action::Add
        && (args.contains(QStringLiteral("albums")) || args.contains(QStringLiteral("album_artists")));
    using namespace Qt::StringLiterals;
    const bool insert = command == u"playlist-insert-items"_s;
    const bool guarded = insert || command == u"playlist-move-items"_s;
    const auto anchorKey = core ? u"after_occurrence_id"_s : u"after_item_id"_s;
    const auto otherAnchor = core ? u"after_item_id"_s : u"after_occurrence_id"_s;
    if (args.contains(otherAnchor) || args.contains(anchorKey) != insert ||
        (guarded && (editions || hasItem || core != !coreId.isEmpty() ||
                     args.contains(core ? u"item_ids"_s : u"occurrence_ids"_s))))
        return makeError(u"Invalid playlist edit target"_s, u"invalid-request"_s);
    const auto current = [this, args, guarded] {
        const auto revision = static_cast<qint64>(m_playlistsRevision);
        return ((!guarded && !args.contains(u"expected_playlist_revision"_s)) ||
                args.value(u"expected_playlist_revision"_s).toInteger(-1) == revision)
            && (!args.contains(u"revision"_s) || args.value(u"revision"_s).toInteger(-1) == revision)
            && ((!guarded && !args.contains(u"store_generation"_s)) ||
                args.value(u"store_generation"_s) == QJsonValue(m_core.ipcStoreGeneration()));
    };
    if (editions && (id <= 0 || core != !coreId.isEmpty()))
        return makeError(QStringLiteral("Invalid playlist selection"), QStringLiteral("invalid-request"));
    auto permit = std::make_shared<bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto edit = [=, this](PlaylistUndoState before, std::optional<std::uint64_t> frontier) mutable {
        const auto &playlist = before.playlist;
        if (!*permit || !current() || ((editions || (guarded && args.contains(u"id"_s))) && playlist.id != id)
            || ((guarded || args.contains(u"playlist_basis"_s))
                && args.value(u"playlist_basis"_s).toString() != playlistBasis(playlist, before.items))) {
            reply(makeError(QStringLiteral("Playlist changed"), QStringLiteral("stale-playlist")));
            return;
        }
        const QString key = core ? playlist.coreId : QString::number(playlist.id);
        if (action == Action::Export) {
            auto format = args.value(QStringLiteral("format")).toString().toLower();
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
            muzaiten::native::ThreadPool::global().submitTo(
                *m_loop, m_alive.token(),
                [path, items = std::move(before.items), encoding] {
                    return PlaylistExport::write(path, items, encoding);
                },
                [reply](const QString &error) {
                    reply(error.isEmpty() ? QJsonObject{{QStringLiteral("written"), true}} : makeError(error));
                });
            return;
        }

        if (m_playlistEditsPending.contains(key)) {
            reply(makeError(QStringLiteral("Another edit to this playlist is in progress"), QStringLiteral("busy")));
            return;
        }
        const auto target = std::ranges::find_if(before.items, [&](const auto &item) {
            if (!occurrence.isEmpty()) return occurrence == item.occurrenceId;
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
            const auto anchor = args.value(anchorKey);
            if (before.items.isEmpty()) {
                if (!anchor.isNull()) {
                    reply(makeError(u"Playlist anchor is unavailable"_s, u"stale-playlist"_s));
                    return;
                }
            } else {
                qsizetype matches = 0;
                for (qsizetype i = 0; i < before.items.size(); ++i) {
                    const auto &item = before.items.at(i);
                    if (core ? (!item.occurrenceId.isEmpty() && anchor == QJsonValue(item.occurrenceId))
                             : (item.id > 0 && anchor == QJsonValue(item.id))) {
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
                if (item.status == PlaylistItemStatus::MultiMatch && !item.candidatePaths.isEmpty())
                    paths.push_back(item.candidatePaths.first());
        }

        m_playlistEditsPending.insert(key);
        auto finish = [this, key, reply](const QJsonObject &response) {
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
            const auto nativeId = pl.coreId.toStdString();
            const auto legacyId = pl.id;
            QHash<QString, Track> found;
            if (action == Action::Match || action == Action::Resolve) {
                for (const auto &track : tracks)
                    if (!track.path.isEmpty()) found.insert(track.path, track);
            }
            PlaylistUndoState after = before;
            QJsonObject response = core ? QJsonObject{{QStringLiteral("core_id"), pl.coreId}}
                                        : QJsonObject{{QStringLiteral("id"), legacyId}};
            const bool undo = action == Action::Undo;
            const bool redo = action == Action::Redo;
            const auto order = [](const PlaylistUndoState &state) {
                std::vector<std::string> ids;
                for (const auto &item : state.items) ids.push_back(item.occurrenceId.toStdString());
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
                if (core && insert) append.afterOccurrence = args.value(anchorKey).toString().toStdString();
                after.items.reserve(before.items.size() + added.size());
                for (const auto &track : added) {
                    auto item = playlistItemFromTrack(track);
                    if (core) append.occurrences.push_back(LocalCatalogue::playlistInput(item));
                    after.items.push_back(std::move(item));
                }
                if (insertion < before.items.size())
                    std::rotate(after.items.begin() + insertion, after.items.begin() + before.items.size(), after.items.end());
                if (core) operation = PlaylistCommand{std::move(append)};
                response.insert(QStringLiteral("added"), added.size());
            } else if (action == Action::Match) {
                if (!clear && !found.contains(path)) {
                    finish(makeError(QStringLiteral("Replacement track is unavailable"), QStringLiteral("not-found")));
                    return;
                }
                assignPlaylistMatch(after.items[targetIndex], found.value(path),
                    clear ? PlaylistItemStatus::Pending : PlaylistItemStatus::Matched);
                response.insert(QStringLiteral("updated"), 1);
            } else if (action == Action::Comment) {
                if (hasItem) after.items[targetIndex].comment = comment.toString();
                else after.playlist.comment = comment.toString();
                response.insert(QStringLiteral("updated"), 1);
            } else if (action == Action::Resolve) {
                int resolved = 0;
                for (auto &item : after.items) {
                    const auto chosen = found.constFind(item.candidatePaths.value(0));
                    if (item.status == PlaylistItemStatus::MultiMatch && chosen != found.cend()) {
                        assignPlaylistMatch(item, *chosen, PlaylistItemStatus::Approximate);
                        ++resolved;
                    }
                }
                response.insert(QStringLiteral("resolved"), resolved);
            } else {
                const auto requested = args.value(core ? QStringLiteral("occurrence_ids") : QStringLiteral("item_ids")).toArray();
                const auto identity = [&](const PlaylistItem &item) {
                    return core ? item.occurrenceId : QString::number(item.id);
                };
                QHash<QString, PlaylistItem> byId;
                for (const auto &item : before.items) byId.insert(identity(item), item);
                QSet<QString> selected;
                QVector<PlaylistItem> reordered;
                if (action == Action::Reorder || action == Action::Remove) {
                    for (const auto &value : requested) {
                        const auto itemKey = core ? value.toString() : QString::number(value.toInteger());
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
                    response.insert(QStringLiteral("reordered"), true);
                } else {
                    QSet<QString> seen;
                    std::vector<std::string> removed;
                    after.items.removeIf([&](const auto &item) {
                        bool remove = false;
                        if (action == Action::Remove) {
                            remove = selected.contains(identity(item));
                        } else if (action == Action::Missing) {
                            remove = item.status == PlaylistItemStatus::Missing;
                        } else {
                            const auto duplicateKey = !item.recordingId.isEmpty()
                                ? QStringLiteral("rec:") + item.recordingId
                                : !item.trackPath.isEmpty() ? QStringLiteral("path:") + item.trackPath
                                  : QStringLiteral("meta:") + item.titleSnapshot + QLatin1Char('|') + item.artistSnapshot;
                            remove = seen.contains(duplicateKey);
                            seen.insert(duplicateKey);
                        }
                        if (remove) removed.push_back(item.occurrenceId.toStdString());
                        return remove;
                    });
                    response.insert(QStringLiteral("removed"), static_cast<qint64>(removed.size()));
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
            if (undo || redo) response.insert(undo ? QStringLiteral("undone") : QStringLiteral("redone"), true);
            if (core) {
                if (!operation && before.playlist.comment != after.playlist.comment) {
                    operation = PlaylistCommand{UpdatePlaylist{nativeId, {}, after.playlist.comment.toStdString(), false}};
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
                        if (replace) item.coreBody = QByteArray(reinterpret_cast<const char *>(input.body.data()),
                                                               static_cast<qsizetype>(input.body.size()));
                        updates.updates.push_back({nativeId, item.occurrenceId.toStdString(), std::move(input)});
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
                            QJsonArray ids;
                            qsizetype row = insertion;
                            for (const auto &value : outcome->occurrenceIds) {
                                if (row < after.items.size()) after.items[row++].occurrenceId = QString::fromStdString(value);
                                ids.append(QString::fromStdString(value));
                            }
                            response.insert(QStringLiteral("occurrence_ids"), ids);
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
                finish(makeError(db.lastError()));
                return;
            }
            if (!sameItems(before, {db.playlist(legacyId), db.items(legacyId)})) {
                db.rollbackBatch();
                finish(makeError(QStringLiteral("Playlist changed during the edit"), QStringLiteral("stale-playlist")));
                return;
            }
            QHash<qint64, PlaylistItem> oldItems;
            for (const auto &item : before.items) oldItems.insert(item.id, item);
            bool ok = true;
            QVector<qint64> desired;
            QJsonArray added;
            for (auto &item : after.items) {
                const auto old = oldItems.constFind(item.id);
                if (old == oldItems.cend()) {
                    const auto rows = db.appendItemsWithRows(legacyId, {item}, item.id > 0);
                    if (rows.isEmpty()) { ok = false; break; }
                    item = rows.first();
                    added.append(item.id);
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
                finish(makeError(error.isEmpty() ? QStringLiteral("Playlist edit failed") : error));
                return;
            }
            if (action == Action::Add) response.insert(QStringLiteral("item_ids"), added);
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
                    if (!result.ok() || !result.value) finish(makeError(result.error.message));
                    else apply(*result.value, frontier);
                });
        } else {
            if (!paths.isEmpty() && m_core.m_database) legacyAdd = m_core.m_database->tracksForPaths(paths);
            apply(legacyAdd, frontier);
        }
    };

    if (core) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(ctx->token(), 1, coreId.isEmpty() ? std::nullopt : std::optional(coreId), true,
            [ctx, coreId, id, reply, edit = std::move(edit)](Async::Result<LibraryReader::PlaylistSnapshot> result) mutable {
                if (!result.ok() || !result.value) {
                    reply(makeError(result.error.message));
                    return;
                }
                const auto &playlists = result.value->playlists;
                const auto found = std::ranges::find_if(playlists, [&](const Playlist &item) {
                    return coreId.isEmpty() ? item.id == id : item.coreId == coreId;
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
        else edit({playlist, m_core.m_playlistDb->items(id)}, std::nullopt);
    }
    return {};
}

QJsonObject RuntimeIpcV2::handlePlaylistPlayOrEnqueue(const QJsonObject &args, bool play, const QString &effectiveActor)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    const bool activateRow = play && args.contains(QStringLiteral("index"));
    const int ordinal = args.value(QStringLiteral("index")).toInt(-1);
    if (activateRow && ordinal < 0) {
        return makeError(QStringLiteral("Invalid playlist row"), QStringLiteral("invalid-request"));
    }
    const bool playNext = args.value(QStringLiteral("play_next")).toBool(false);
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (args.contains(QStringLiteral("placement"))) {
        if (!args.value(QStringLiteral("placement")).isString()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(args.value(QStringLiteral("placement")).toString());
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
                           const Playlist &pl, QVector<Track> tracks, int startIndex) -> QJsonObject {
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
                QJsonObject receipt = m_core.submitQueueTracks(
                    tracks, AppCore::QueuePlacement::Replace, true, activateRow ? startIndex : 0, effectiveActor);
                if (!receipt.contains(QStringLiteral("error")) && m_core.m_queueSession != nullptr) {
                    m_core.m_queueSession->setQueueIdentity(
                        mintUuidString(),
                        QStringLiteral("playlist"), pl.id, pl.name, pl.coreId);
                    m_core.m_queueSession->setPlaylistLinks(links);
                    m_core.m_queueSession->setBasePlaylistTracks(
                        m_core.m_player != nullptr ? m_core.m_player->queue() : tracks);
                    receipt.insert(QStringLiteral("status"), m_core.ipcStatus());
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
            QJsonObject receipt = m_core.submitQueueTracks(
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
        if (track.path.isEmpty()
            || (item.status != PlaylistItemStatus::Matched && item.status != PlaylistItemStatus::Approximate)) return;
        if (item.ordinal == ordinal) startIndex = static_cast<int>(tracks.size());
        if (play) track.queueOccurrenceId = item.occurrenceId.isEmpty() ? QString::number(item.id) : item.occurrenceId;
        tracks.push_back(std::move(track));
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [ctx, id, coreId, appendPlayable, applyTracks = std::move(applyTracks), reply = std::move(reply)](
                Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (id > 0 && pl.id == id)) {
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
                    appendPlayable(it, res.value->tracks.value(it.occurrenceId), tracks, startIndex);
                }
                reply(applyTracks(*found, std::move(tracks), startIndex));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) return makeError(QStringLiteral("Playlist store is unavailable"));
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    QVector<Track> playable;
    int startIndex = -1;
    for (qsizetype i = 0; i < items.size(); ++i) {
        Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (t.path.isEmpty() && isExtensionMedia(paths.at(i))) {
            t.path = items.at(i).trackPath;
            t.title = items.at(i).titleSnapshot;
            t.artistName = items.at(i).artistSnapshot;
            t.albumTitle = items.at(i).albumSnapshot;
            t.durationMs = items.at(i).durationMs;
        } else if (t.path.isEmpty() && pathExistsQ(paths.at(i))) {
            t.path = paths.at(i);
            t.title = completeBaseNameQ(t.path);
        }
        appendPlayable(items.at(i), std::move(t), playable, startIndex);
    }
    return applyTracks(pl, std::move(playable), startIndex);
}

QJsonObject RuntimeIpcV2::handlePlaylistImportFile(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    const QString text = args.value(QStringLiteral("text")).toString();
    const QString url = args.value(QStringLiteral("url")).toString().trimmed();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    const QString token = args.value(QStringLiteral("preview_token")).toString();
    const bool dryRun = args.value(QStringLiteral("dry_run")).toBool();
    const bool exactOnly = args.value(QStringLiteral("exact_only")).toBool();
    const auto overridesValue = args.value(QStringLiteral("overrides"));
    if (args.contains(QStringLiteral("overrides")) && (!overridesValue.isArray() || dryRun))
        return makeError(QStringLiteral("Overrides require an import commit"), QStringLiteral("invalid-request"));
    const QJsonArray overrides = overridesValue.toArray();
    if (token.isEmpty()
        && (int(!path.isEmpty()) + int(!text.trimmed().isEmpty()) + int(!url.isEmpty())) != 1)
        return makeError(QStringLiteral("Supply one playlist file, pasted tracklist, or URL"), QStringLiteral("invalid-request"));
    if (token.isEmpty() && !path.isEmpty() && !pathIsFileQ(path))
        return makeError(QStringLiteral("Playlist file does not exist"), QStringLiteral("not-found"));
    constexpr qint64 maxInputBytes = 8 * 1024 * 1024;
    if (text.size() > maxInputBytes || (!path.isEmpty() && pathFileSizeQ(path) > maxInputBytes))
        return makeError(QStringLiteral("Playlist input is too large"), QStringLiteral("invalid-request"));
    if (!url.isEmpty() && !YouTubePlaylistFetcher::looksLikePlaylistUrl(url))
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
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
        return {};
    }

    struct WorkResult {
        PlaylistImportPreview preview;
        QString error;
    };
    const QString filePath = path.isEmpty() ? QString{} : absoluteFilePathQ(path);
    auto start = [this, requester, disconnected, cancelHook, reply, filePath, text, name, exactOnly, dryRun, overrides](
                     QVector<PlaylistImport::ImportEntry> fetched, QString fetchedName) {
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
                    entries = PlaylistImport::parse(text, PlaylistImport::Format::Auto, &header);
                } else if (ext == QLatin1String("pls")) {
                    entries = parsePlsFile(filePath, &result.error);
                } else if (ext == QLatin1String("xspf")) {
                    entries = parseXspfFile(filePath, &sourceName, &result.error);
                } else if (!filePath.isEmpty()) {
                    entries = PlaylistImport::parseFile(filePath, &result.error, &header);
                }
                if (!result.error.isEmpty()) return result;
                if (entries.isEmpty()) {
                    result.error = QStringLiteral("No playlist entries found");
                    return result;
                }
                if (entries.size() > 10000) {
                    result.error = QStringLiteral("Too many playlist entries");
                    return result;
                }

                out.name = name.isEmpty() ? header.name.trimmed() : name;
                if (out.name.isEmpty()) out.name = sourceName;
                if (out.name.isEmpty()) out.name = completeBaseNameQ(filePath);
                if (out.name.isEmpty()) out.name = QStringLiteral("Imported Playlist");
                out.comment = header.comment;

                Search::SearchIndex index;
                if (stores.selectedCatalogue) {
                    Search::SelectedSearchSource source(stores.library, *stores.selectedCatalogue);
                    auto records = source.read([] { return false; });
                    const auto rank = Search::RankConfig::fromJsonString(
                        stores.library.setting(QStringLiteral("search.ranking")));
                    const auto excludes = Search::compileExcludes(rank.excludes);
                    records.removeIf([&](const auto &record) {
                        return std::ranges::any_of(excludes, [&](const auto &exclude) { return exclude.matches(record); });
                    });
                    index.build(std::move(records));
                } else {
                    index = PlaylistImport::buildMatchIndex(stores.library);
                }

                QHash<QString, Search::SearchRecord> byPath;
                for (const auto &record : index.records()) {
                    if (record.path.isEmpty()) continue;
                    byPath.insert(record.path, record);
                    const auto canonical = canonicalFilePathQ(record.path);
                    if (!canonical.isEmpty()) byPath.insert(canonical, record);
                }
                const QString base = filePath.isEmpty() ? QString{} : absoluteParentDirQ(filePath);
                for (auto &entry : entries) {
                    if (!entry.directPath.isEmpty() && (!filePath.isEmpty() || entry.directPath.startsWith(u'/')))
                        entry.directPath = resolvePlaylistEntryPath(entry.directPath, base);
                    auto outcome = PlaylistMatcher::match(index, entry, exactOnly);
                    if (outcome.decision != PlaylistMatcher::Decision::Matched
                        && outcome.decision != PlaylistMatcher::Decision::Approximate && !entry.directPath.isEmpty()) {
                        auto it = byPath.constFind(cleanPathQ(entry.directPath));
                        if (it == byPath.cend()) it = byPath.constFind(canonicalFilePathQ(entry.directPath));
                        if (it != byPath.cend())
                            outcome = {PlaylistMatcher::Decision::Matched, *it, {}, outcome.queryUsed, 100};
                    }

                    PlaylistItem item;
                    item.candidatePaths = outcome.candidatePaths;
                    item.query = outcome.queryUsed;
                    item.externalId = entry.externalId;
                    item.addedAt = entry.addedAt;
                    item.sourceText = entry.artist.isEmpty() ? entry.title
                        : QStringLiteral("%1 - %2").arg(entry.artist, entry.title);
                    if (item.sourceText.isEmpty()) item.sourceText = entry.rawLine;
                    if (!entry.album.isEmpty()) item.sourceText += QStringLiteral(" / %1").arg(entry.album);
                    item.comment = entry.comment;
                    item.titleSnapshot = entry.title.isEmpty() ? completeBaseNameQ(entry.directPath) : entry.title;
                    item.artistSnapshot = entry.artist;
                    item.albumSnapshot = entry.album;
                    item.durationMs = entry.durationMs;
                    const QString originalTitle = item.titleSnapshot;
                    const QString originalArtist = item.artistSnapshot;
                    QString resolved;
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
                            if (!item.candidatePaths.contains(best.path)) item.candidatePaths.prepend(best.path);
                            if (item.comment.isEmpty()) item.comment = entry.rawLine;
                        }
                        resolved = best.artistName.isEmpty() ? best.title
                            : QStringLiteral("%1 - %2").arg(best.artistName, best.title);
                        if (resolved.isEmpty()) resolved = best.path;
                    } else {
                        item.status = outcome.decision == PlaylistMatcher::Decision::MultiMatch
                            ? PlaylistItemStatus::MultiMatch : PlaylistItemStatus::Pending;
                        if (item.comment.isEmpty()) item.comment = entry.rawLine;
                    }
                    out.rows.append(QJsonObject{
                        {QStringLiteral("status"), playlistItemStatusName(item.status)},
                        {QStringLiteral("title"), originalTitle.isEmpty() ? item.titleSnapshot : originalTitle},
                        {QStringLiteral("artist"), originalArtist.isEmpty() ? item.artistSnapshot : originalArtist},
                        {QStringLiteral("album"), entry.album},
                        {QStringLiteral("duration_ms"), entry.durationMs},
                        {QStringLiteral("resolved"), resolved},
                        {QStringLiteral("score"), outcome.confidence0To100},
                        {QStringLiteral("candidates"), playlistCandidates(item.candidatePaths, byPath)},
                    });
                    out.items.push_back(std::move(item));
                }
                return result;
            },
            [this, ctx, requester, disconnected, reply, dryRun, overrides](Async::Result<WorkResult> result) mutable {
                if (*disconnected) return;
                if (!result.ok() || !result.value || !result.value->error.isEmpty()) {
                    const auto error = result.value ? result.value->error : result.error.message;
                    reply(makeError(error.isEmpty() ? QStringLiteral("Playlist import failed") : error));
                    return;
                }
                auto preview = std::move(result.value->preview);
                if (!dryRun) {
                    commitPlaylistImport(std::move(preview), overrides, std::move(reply));
                    return;
                }
                const auto matched = std::ranges::count_if(preview.items, [](const auto &item) { return !item.trackPath.isEmpty(); });
                preview.token = mintUuidString();
                const QJsonObject response{
                    {QStringLiteral("dry_run"), true},
                    {QStringLiteral("exact_only"), preview.exactOnly},
                    {QStringLiteral("preview_token"), preview.token},
                    {QStringLiteral("name"), preview.name},
                    {QStringLiteral("matched_count"), matched},
                    {QStringLiteral("imported_count"), matched},
                    {QStringLiteral("unmatched_count"), preview.items.size() - matched},
                    {QStringLiteral("total_entries"), preview.items.size()},
                    {QStringLiteral("entries"), preview.rows},
                    {QStringLiteral("message"), QStringLiteral("Matched %1 of %2 tracks. All entries can be imported.")
                        .arg(matched).arg(preview.items.size())},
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
            [holder, loop, start = std::move(start)](QVector<PlaylistImport::ImportEntry> entries, QString title) mutable {
                auto owned = std::exchange(*holder, nullptr);
                loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
                start(std::move(entries), std::move(title));
            });
        fetcher->error.connect(alive, [holder, loop, reply](const QString &message) {
            auto owned = std::exchange(*holder, nullptr);
            loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
            reply(makeError(message));
        });
        fetcher->fetch(url);
    }
    return {};
}

void RuntimeIpcV2::commitPlaylistImport(PlaylistImportPreview preview, const QJsonArray &overrides, IpcServer::Reply reply)
{
    QSet<qsizetype> overridden;
    for (const auto &value : overrides) {
        const auto spec = value.toObject();
        const auto index = spec.value(QStringLiteral("index")).toInteger(-1);
        const auto action = spec.value(QStringLiteral("action")).toString();
        const auto path = spec.value(QStringLiteral("path")).toString();
        if (index < 0 || index >= preview.items.size() || overridden.contains(index)
            || (action != QLatin1String("keep") && action != QLatin1String("clear") && action != QLatin1String("select"))
            || (action == QLatin1String("select") && path.isEmpty())) {
            reply(makeError(QStringLiteral("Invalid candidate override"), QStringLiteral("invalid-request")));
            return;
        }
        overridden.insert(index);
        auto &item = preview.items[index];
        if (action != QLatin1String("keep") && item.comment.isEmpty()) item.comment = item.sourceText;
        if (action == QLatin1String("select")) {
            item.trackPath = path;
            item.status = PlaylistItemStatus::Matched;
        } else if (action == QLatin1String("clear")) {
            const auto row = preview.rows.at(index).toObject();
            item.trackPath.clear();
            item.titleSnapshot = row.value(QStringLiteral("title")).toString();
            item.artistSnapshot = row.value(QStringLiteral("artist")).toString();
            item.albumSnapshot = row.value(QStringLiteral("album")).toString();
            item.durationMs = row.value(QStringLiteral("duration_ms")).toInteger();
            item.status = PlaylistItemStatus::Pending;
        }
    }

    QStringList paths;
    QSet<QString> externalIds;
    auto &items = preview.items;
    items.removeIf([&](const PlaylistItem &item) {
        if (!item.externalId.isEmpty() && externalIds.contains(item.externalId)) return true;
        if (!item.externalId.isEmpty()) externalIds.insert(item.externalId);
        if (!item.trackPath.isEmpty()) paths.push_back(item.trackPath);
        return false;
    });

    const bool selected = bool(m_core.m_selectedHistory);
    auto finish = [this, preview = std::move(preview), paths, selected, reply](const QVector<Track> &tracks) mutable {
        QHash<QString, Track> byPath;
        for (const auto &track : tracks)
            if (!track.path.isEmpty()) byPath.insert(track.path, track);
        for (auto &item : preview.items) {
            if (item.trackPath.isEmpty()) continue;
            if (const auto track = byPath.constFind(item.trackPath); track != byPath.cend()) {
                assignPlaylistMatch(item, *track, item.status);
            } else {
                reply(makeError(QStringLiteral("A playlist match changed. Preview the playlist again."), QStringLiteral("stale-preview")));
                return;
            }
        }

        QJsonObject response{
            {QStringLiteral("dry_run"), false},
            {QStringLiteral("exact_only"), preview.exactOnly},
            {QStringLiteral("name"), preview.name},
            {QStringLiteral("is_core"), selected},
            {QStringLiteral("matched_count"), paths.size()},
            {QStringLiteral("imported_count"), preview.items.size()},
            {QStringLiteral("unmatched_count"), preview.items.size() - paths.size()},
            {QStringLiteral("total_entries"), preview.rows.size()},
            {QStringLiteral("entries"), preview.rows},
            {QStringLiteral("message"), QStringLiteral("Imported %1 tracks into \"%2\" (%3 unresolved).")
                 .arg(preview.items.size()).arg(preview.name).arg(preview.items.size() - paths.size())},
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
                    response.insert(QStringLiteral("playlist_id"), 0);
                    response.insert(QStringLiteral("core_id"), QString::fromStdString(outcome->playlistId.value_or("")));
                    notifyPlaylistsChanged();
                    reply(response);
                });
            if (!sent) reply(makeError(QString::fromStdString(sent.error().detail)));
            return;
        }

        auto *db = m_core.m_playlistDb.get();
        if (!db || !db->beginBatch()) {
            reply(makeError(db ? db->lastError() : QStringLiteral("Playlist store is unavailable")));
            return;
        }
        const qint64 id = db->createPlaylist(preview.name, preview.comment);
        if (id <= 0 || db->appendItems(id, preview.items).size() != preview.items.size() || !db->commitBatch()) {
            const QString error = db->lastError();
            db->rollbackBatch();
            reply(makeError(error));
            return;
        }
        response.insert(QStringLiteral("playlist_id"), id);
        notifyPlaylistsChanged();
        reply(response);
    };
    if (selected && !paths.isEmpty()) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->localPlaylistCandidates(ctx->token(), 1, paths,
            [ctx, finish = std::move(finish), reply](Async::Result<QVector<Track>> result) mutable {
                if (!result.ok() || !result.value) {
                    reply(makeError(result.error.message));
                    return;
                }
                finish(*result.value);
            });
    } else {
        finish(m_core.m_database && !paths.isEmpty() ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{});
    }
}

