#include "runtime/RuntimeIpcV2Internal.h"
#include <cassert>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <format>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Utf8.h"
#include "native/Json.h"

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {

using muzaiten::runtime_ipc_detail::absoluteFilePath;
using muzaiten::runtime_ipc_detail::absoluteParentDir;
using muzaiten::runtime_ipc_detail::canonicalFilePath;
using muzaiten::runtime_ipc_detail::cleanPath;
using muzaiten::runtime_ipc_detail::completeBaseName;
using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::fileName;
using muzaiten::runtime_ipc_detail::joinPath;
using muzaiten::runtime_ipc_detail::kDefaultListLimit;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mapTake;
using muzaiten::runtime_ipc_detail::mapValue;
using muzaiten::runtime_ipc_detail::mintUuidString;
using muzaiten::runtime_ipc_detail::parseCanonicalUuid;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseInt64Or;
using muzaiten::runtime_ipc_detail::parseIntOr;
using muzaiten::runtime_ipc_detail::pathExists;
using muzaiten::runtime_ipc_detail::pathFileSize;
using muzaiten::runtime_ipc_detail::pathIsDir;
using muzaiten::runtime_ipc_detail::pathIsFile;
using muzaiten::runtime_ipc_detail::pathIsReadable;
using muzaiten::runtime_ipc_detail::sha256HexStr;
using muzaiten::runtime_ipc_detail::suffixLower;
using muzaiten::runtime_ipc_detail::toFsPath;
using muzaiten::runtime_ipc_detail::vecContains;

std::string resolvePlaylistEntryPath(const std::string &rawPath, const std::string &baseDir)
{
    std::string p = muzaiten::native::trimUnicode(rawPath);
    if (p.empty()) return {};
    if (p.size() >= 7 && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(p).substr(0, 7), "file://")) {
        if (const auto local = muzaiten::native::localPathFromFileUrl(p);
            local && !local->empty()) {
            p = *local;
        }
    }
    if (p.contains("://")) {
        return p;
    }
    if (p.starts_with('/')) {
        return cleanPath(p);
    }
    return cleanPath(joinPath(baseDir, p));
}

std::vector<PlaylistImport::ImportEntry> parsePlsFile(const std::string &filePath, std::string *errorOut)
{
    const auto textOpt = muzaiten::native::readFileText(toFsPath(filePath));
    if (!textOpt) {
        if (errorOut) *errorOut = std::format("Could not open playlist file: {}", filePath);
        return {};
    }
    std::map<int, std::string> files;
    std::map<int, std::string> titles;
    std::map<int, std::int64_t> lengths;
    for (const std::string_view rawLine : muzaiten::native::split(*textOpt, '\n')) {
        const std::string line = muzaiten::native::trimUnicode(rawLine);
        const auto eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        const std::string key = line.substr(0, eq);
        const std::string val = muzaiten::native::trimUnicode(line.substr(eq + 1));
        std::string kind;
        std::size_t digitsStart = 0;
        if (key.size() >= 4 && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(key).substr(0, 4), "file")) {
            kind = "file";
            digitsStart = 4;
        } else if (key.size() >= 5 && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(key).substr(0, 5), "title")) {
            kind = "title";
            digitsStart = 5;
        } else if (key.size() >= 6 && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(key).substr(0, 6), "length")) {
            kind = "length";
            digitsStart = 6;
        } else {
            continue;
        }
        if (digitsStart >= key.size()) continue;
        bool allDigits = true;
        for (std::size_t i = digitsStart; i < key.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(key.at(i)))) {
                allDigits = false;
                break;
            }
        }
        if (!allDigits) continue;
        const int idx = parseIntOr(std::string_view(key).substr(digitsStart), 0);
        if (idx <= 0) continue;
        if (kind == "file") files.insert_or_assign(idx, val);
        else if (kind == "title") titles.insert_or_assign(idx, val);
        else if (kind == "length") lengths.insert_or_assign(idx, parseInt64Or(val, 0));
    }
    std::vector<PlaylistImport::ImportEntry> entries;
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        const int idx = it->first;
        const std::string titleText = mapValue(titles, idx);
        PlaylistImport::ImportEntry entry = !titleText.empty()
            ? PlaylistImport::parseLine(titleText)
            : PlaylistImport::parseLine(completeBaseName(it->second));
        entry.directPath = it->second;
        if (entry.rawLine.empty()) entry.rawLine = it->second;
        const std::int64_t secs = mapValue(lengths, idx, std::int64_t{0});
        if (secs > 0) entry.durationMs = secs * 1000;
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<PlaylistImport::ImportEntry> parseXspfFile(const std::string &filePath, std::string *playlistTitleOut,
                                                       std::string *errorOut)
{
    const auto bytesOpt = muzaiten::native::readFileText(toFsPath(filePath));
    if (!bytesOpt) {
        if (errorOut) *errorOut = std::format("Could not open playlist file: {}", filePath);
        return {};
    }
    muzaiten::native::XmlReader xml(*bytesOpt);
    auto readTextQ = [&xml]() {
        const std::string text = xml.readElementText(true);
        return muzaiten::native::trimUnicode(text);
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
                const std::string title = readTextQ();
                if (playlistTitleOut && playlistTitleOut->empty()) *playlistTitleOut = title;
            } else if (inTrack) {
                if (name == "location") current.directPath = readTextQ();
                else if (name == "title") current.title = readTextQ();
                else if (name == "creator") current.artist = readTextQ();
                else if (name == "album") current.album = readTextQ();
                else if (name == "annotation") current.comment = readTextQ();
                else if (name == "duration") {
                    const std::int64_t ms = parseInt64Or(readTextQ(), 0);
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
                            completeBaseName(current.directPath));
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
        *errorOut = std::format("Invalid XSPF playlist XML: {}", xml.errorString());
        return {};
    }
    return entries;
}

std::string playlistItemStatusName(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched: return "matched";
    case PlaylistItemStatus::Missing: return "missing";
    case PlaylistItemStatus::Pending: return "pending";
    case PlaylistItemStatus::MultiMatch: return "multi_match";
    case PlaylistItemStatus::Approximate: return "approximate";
    }
    return "matched";
}

Json playlistSummaryToJson(const Playlist &pl, std::int64_t totalDurationMs, bool isCore)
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

Json playlistCandidates(const std::vector<std::string> &paths, const std::unordered_map<std::string, Search::SearchRecord> &records = {})
{
    Json candidates = Json::array();
    for (const std::string &pathStd : paths) {
        const std::string path = pathStd;
        Json candidate{{"path", pathStd}};
        if (const auto it = records.find(path); it != records.cend()) {
            candidate["title"] = it->second.title;
            candidate["artist"] = it->second.artistName;
            candidate["album"] = it->second.albumTitle;
            candidate["label"] = it->second.artistName.empty()
                ? it->second.title : (it->second.artistName + " - " + it->second.title);
        } else {
            candidate["label"] = fileName(path);
        }
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

Json playlistTrackJson(const PlaylistItem &item, const Json &track)
{
    std::string kind;
    switch (item.routeIssue.kind) {
    case ListingRouteFailure::Kind::None: break;
    case ListingRouteFailure::Kind::Ambiguous: kind = "ambiguous"; break;
    case ListingRouteFailure::Kind::ExtensionDisabled: kind = "extension_disabled"; break;
    case ListingRouteFailure::Kind::AccountNotSignedIn: kind = "account_not_signed_in"; break;
    case ListingRouteFailure::Kind::ChooseAccount: kind = "choose_account"; break;
    case ListingRouteFailure::Kind::NoProvider: kind = "no_provider"; break;
    }
    Json route = Json::object();
    if (!kind.empty())
        route = Json{{"kind", kind}, {"message", item.routeIssue.message}};
    Json trackObj = track.is_object() ? track : Json::object();
    if (!item.recordingId.empty() && nj::getString(trackObj, "recording_id").empty()) {
        trackObj["recording_id"] = item.recordingId;
    }
    const std::string releaseId = item.localCatalogue ? item.localCatalogue->release : std::string{};
    if (!releaseId.empty() && nj::getString(trackObj, "release_id").empty()) {
        trackObj["release_id"] = releaseId;
    }
    Json out{
        {"item_id", item.id},
        {"occurrence_id", item.occurrenceId},
        {"ordinal", item.ordinal},
        {"added_at", item.addedAt},
        {"status", playlistItemStatusName(item.status)},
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
    meta.reviewStatus = playlistItemStatusName(item.status);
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
QueueSession::PlaylistLinks projectPlaylistRows(std::vector<Track> &tracks,
                                                const QueueSession::PlaylistLinks &links = {},
                                                const std::vector<Track> &live = {})
{
    std::unordered_map<std::string, std::string> queueByPlaylist;
    for (auto it = links.cbegin(); it != links.cend(); ++it)
        queueByPlaylist.insert_or_assign(it->second, it->first);
    std::unordered_map<std::string, const Track *> byId;
    for (const auto &row : live) byId.insert_or_assign(row.queueOccurrenceId, &row);

    QueueSession::PlaylistLinks projected;
    for (Track &row : tracks) {
        const std::string playlistId = row.queueOccurrenceId;
        std::string queueId = mapTake(queueByPlaylist, playlistId);
        const auto *prior = mapValue(byId, queueId, static_cast<const Track *>(nullptr));
        if (queueId.empty() || (prior && (prior->path != row.path
                || queuePlaylistCanonicalKey(*prior) != queuePlaylistCanonicalKey(row)
                || prior->localFile != row.localFile || prior->extensionConnectionId != row.extensionConnectionId))) {
            queueId = muzaiten::musicdata::TypeId::mint("occurrence").format();
        }
        row.queueOccurrenceId = queueId;
        if (!playlistId.empty()) projected.insert_or_assign(queueId, playlistId);
    }
    return projected;
}

bool playableStatus(const PlaylistItem &item)
{
    return item.status == PlaylistItemStatus::Matched || item.status == PlaylistItemStatus::Approximate;
}

// The older storage gives a playlist no revision. What a listener sees of it stands for one.
std::string playlistContents(const Playlist &playlist, const std::vector<PlaylistItem> &items)
{
    Json contents = Json::array({playlist.name, playlist.comment});
    for (const auto &item : items) {
        contents.push_back(Json::array({item.id, item.trackPath, item.comment, static_cast<int>(item.status),
            item.titleSnapshot, item.artistSnapshot, item.albumSnapshot, item.durationMs}));
        for (const auto &path : item.candidatePaths) contents.push_back(path);
    }
    return sha256HexStr(muzaiten::native::dumpJsonSafe(contents));
}

// Entries of an older playlist without a song to play. `resolved` holds the library row of each entry.
std::unordered_set<std::string> entriesWithoutSong(const std::vector<PlaylistItem> &items, const std::vector<Track> &resolved)
{
    std::unordered_set<std::string> out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string &path = items[i].trackPath;
        const bool found = (i < resolved.size() && !resolved[i].path.empty()) || isExtensionMedia(path)
            || (!path.empty() && pathExists(path));
        if (!found || !playableStatus(items[i])) out.insert(std::to_string(items[i].id));
    }
    return out;
}

std::unordered_set<std::string> entriesWithoutSong(const std::vector<PlaylistItem> &items,
                                                   const std::unordered_map<std::string, Track> &tracks)
{
    std::unordered_set<std::string> out;
    for (const auto &item : items) {
        const auto track = tracks.find(item.occurrenceId);
        if (track == tracks.end() || track->second.path.empty() || !playableStatus(item)) out.insert(item.occurrenceId);
    }
    return out;
}

// The entries whose absence from the queue is no removal. `linked` is the session of a queue that was
// loaded from this playlist. An entry that it knows to have been in the queue counts as removed.
std::set<std::string> entriesLeftOut(const QueueSession *linked, const std::unordered_set<std::string> &withoutSong)
{
    std::set<std::string> out(withoutSong.begin(), withoutSong.end());
    if (!linked) return out;
    for (const auto &[queued, entry] : linked->playlistLinks()) out.erase(entry);
    out.insert(linked->playlistLeftOut().begin(), linked->playlistLeftOut().end());
    return out;
}

// The entries that no row of the queue stands for.
std::set<std::string> entriesNotQueued(const std::vector<std::string> &entries, const QueueSession::PlaylistLinks &links,
                                       const std::vector<Track> &queue)
{
    std::set<std::string> out(entries.begin(), entries.end());
    for (const Track &track : queue) out.erase(mapValue(links, track.queueOccurrenceId, track.queueOccurrenceId));
    return out;
}

std::vector<std::string> entryIds(const std::vector<PlaylistItem> &items)
{
    std::vector<std::string> out;
    for (const auto &item : items) out.push_back(item.occurrenceId.empty() ? std::to_string(item.id) : item.occurrenceId);
    return out;
}

Json diffTrackSummaryJson(const Track &track, const std::string &op = {})
{
    const std::string path = TrackJson::publicPath(track.path);
    const std::string title = track.title.empty() && !path.empty()
        ? (track.filename.empty() ? completeBaseName(path) : track.filename)
        : track.title;
    const std::string &artist = track.artistName.empty() ? track.albumArtistName : track.artistName;
    Json obj{
        {"title", title},
        {"artist", artist},
        {"album", track.albumTitle},
        {"path", path},
    };
    if (!op.empty()) {
        obj["op"] = op;
    }
    return obj;
}

Json buildQueuePlaylistDiffReply(std::int64_t playlistId, const std::string &coreId, const std::string &playlistName,
                                 const std::vector<Track> &liveQueue,
                                 const QueuePlaylistDiffResult &diff)
{
    const auto &liveToBase = diff.liveToBase;

    std::unordered_map<int, const QueuePlaylistDiffHunk *> removedByBase;
    std::unordered_map<int, const QueuePlaylistDiffHunk *> movedByLive;
    std::unordered_map<int, const QueuePlaylistDiffHunk *> addedByLive;
    std::vector<int> removedBases;
    Json addedArr = Json::array();
    Json removedArr = Json::array();

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            removedByBase.insert_or_assign(hunk.baseIndex, &hunk);
            removedBases.push_back(hunk.baseIndex);
            removedArr.push_back(diffTrackSummaryJson(hunk.track));
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            movedByLive.insert_or_assign(hunk.liveIndex, &hunk);
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            addedByLive.insert_or_assign(hunk.liveIndex, &hunk);
            addedArr.push_back(diffTrackSummaryJson(hunk.track));
            break;
        }
    }
    std::sort(removedBases.begin(), removedBases.end());

    const auto entryFor = [](const QueuePlaylistDiffHunk &hunk, const std::string &kind) {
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
        if (const auto *added = mapValue(addedByLive, j, static_cast<const QueuePlaylistDiffHunk *>(nullptr))) {
            entriesArr.push_back(entryFor(*added, "add"));
        } else if (const auto *moved = mapValue(movedByLive, j, static_cast<const QueuePlaylistDiffHunk *>(nullptr))) {
            entriesArr.push_back(entryFor(*moved, "move"));
        } else if (liveToBase.at(j) >= 0) {
            const int baseIdx = liveToBase.at(j);
            while (nextRemovedPos < static_cast<int>(removedBases.size()) && removedBases.at(nextRemovedPos) < baseIdx) {
                const int remBase = removedBases.at(nextRemovedPos++);
                if (const auto *rem = mapValue(removedByBase, remBase, static_cast<const QueuePlaylistDiffHunk *>(nullptr))) {
                    entriesArr.push_back(entryFor(*rem, "remove"));
                }
            }
            entriesArr.push_back(diffTrackSummaryJson(liveQueue.at(j), "keep"));
        }
    }
    while (nextRemovedPos < static_cast<int>(removedBases.size())) {
        const int remBase = removedBases.at(nextRemovedPos++);
        if (const auto *rem = mapValue(removedByBase, remBase, static_cast<const QueuePlaylistDiffHunk *>(nullptr))) {
            entriesArr.push_back(entryFor(*rem, "remove"));
        }
    }

    const bool hasDiff = diff.hasSubstantiveChanges();
    const std::string summary = hasDiff ? diff.compactSummary() : "In sync";

    Json out{
        {"playlist_id", playlistId},
        {"playlist_name", playlistName},
        {"has_diff", hasDiff},
        {"added_count", diff.addedCount},
        {"removed_count", diff.removedCount},
        {"moved_count", diff.movedCount},
        {"ephemeral_count", diff.ephemeralCount},
        {"reordered", diff.movedCount > 0},
        {"summary", summary},
        {"added", std::move(addedArr)},
        {"removed", std::move(removedArr)},
        {"entries", std::move(entriesArr)},
    };
    if (!coreId.empty()) {
        out["core_id"] = coreId;
    }
    return out;
}


struct PlaylistAccount {
    std::string extension, service, account;
    ExtensionConnectionRef connection;
    std::string fingerprint;
    bool operator==(const PlaylistAccount &) const = default;
};

std::optional<PlaylistAccount> playlistAccount(const ExtensionStatus &status, const ServiceRoutingTable &routing)
{
    const auto route = ObservedPlayback::activeProvider(routing, status.id);
    if (!route || !extensionCanInvokeActions(status.state) || !vecContains(status.granted, "playlists.write")
        || status.currentFingerprint.empty() || status.currentFingerprint != status.approvedFingerprint)
        return {};
    const auto playlist = status.serviceItemFor("playlist");
    for (const auto &readiness : status.readiness) {
        if (readiness.capability == "playlists.write" && readiness.state != ExtensionReadiness::State::Ready
            && (!readiness.connection || readiness.connection->id == route->activeConnectionId)) return {};
    }
    const auto service = playlist ? playlist->service : status.primaryService();
    if (service.empty()) return {};
    std::optional<PlaylistAccount> result;
    for (const auto &conn : status.connections) {
        if (conn.ref.id != route->activeConnectionId || conn.retired) continue;
        if (conn.ref.generation <= 0 || result) return {};
        result = PlaylistAccount{status.id, service, route->activeAccountId, conn.ref, status.currentFingerprint};
    }
    return result;
}

std::optional<PlaylistAccount> playlistAccount(ExtensionHost *host, const std::string &extension)
{
    const auto routing = host->serviceRouting();
    for (const auto &status : host->extensions())
        if (status.id == extension) return playlistAccount(status, *routing);
    return {};
}

Json playlistDestination(const PlaylistAccount &account, const ExtensionStatus &status)
{
    std::string label = status.name;
    for (const auto &conn : status.connections) {
        if (conn.ref == account.connection && !conn.accountLabel.empty())
            label += std::format(" ({})", conn.accountLabel);
    }
    return Json{{"extension", account.extension}, {"connection", account.connection.id}, {"label", label}};
}

struct PlaylistRead : std::enable_shared_from_this<PlaylistRead> {
    ExtensionHost *host = nullptr;
    muzaiten::native::AliveToken hostAlive;
    PlaylistAccount account;
    std::string playlist;
    ExtensionPlaylistDetail full;
    std::unordered_set<std::string> cursors;
    std::function<void(ExtensionPlaylistDetail, Async::Error)> done;

    void next(const std::string &cursor)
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
        if (page.playlistId != playlist || page.collectionKind != "finite"
            || (!page.nextCursor.empty() && (page.items.empty() || page.complete))
            || (!full.playlistId.empty() && (page.revision != full.revision || page.title != full.title
                || page.editable != full.editable || page.ordering != full.ordering
                || page.availableOrderings != full.availableOrderings
                || (page.totalCount >= 0 && full.totalCount >= 0 && page.totalCount != full.totalCount)))) {
            return done({}, {"stale-precondition", "Inconsistent playlist pages. Read the playlist again."});
        }
        if (full.playlistId.empty()) full = std::move(page);
        else {
            full.items.insert(full.items.end(),
                              std::make_move_iterator(page.items.begin()),
                              std::make_move_iterator(page.items.end()));
            full.nextCursor = page.nextCursor;
            full.complete = page.complete;
            if (page.totalCount >= 0) full.totalCount = page.totalCount;
        }
        if (full.items.size() > 50000 || (full.totalCount >= 0 && full.items.size() > static_cast<std::size_t>(full.totalCount)))
            return done({}, {"invalid_playlist_detail", "Playlist exceeds the review limit or reported size."});
        if (!full.nextCursor.empty()) return next(full.nextCursor);
        if (!RemotePlaylist::complete(full))
            return done({}, {"incomplete-playlist", "A complete playlist with exact entry keys is required."});
        done(std::move(full), {});
    }
};

void readRemotePlaylist(ExtensionHost *host, const PlaylistAccount &account, const std::string &playlist,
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


constexpr std::ptrdiff_t kPlaylistReplyEnvelopeMargin = 4096;

std::ptrdiff_t playlistReplyByteBudget(std::ptrdiff_t hardCap) noexcept
{
    const std::ptrdiff_t safeHardCap = std::max<std::ptrdiff_t>(1024, hardCap);
    const std::ptrdiff_t halfCap = safeHardCap / 2;
    if (halfCap > kPlaylistReplyEnvelopeMargin + 1024) {
        return halfCap - kPlaylistReplyEnvelopeMargin;
    }
    return std::max<std::ptrdiff_t>(1024, safeHardCap - std::min<std::ptrdiff_t>(kPlaylistReplyEnvelopeMargin, safeHardCap / 4));
}

struct PlaylistPageEnvelope {
    std::ptrdiff_t byteBudget = 0;
    bool hasRequestId = false;
    Json requestId;
};

PlaylistPageEnvelope capturePlaylistPageEnvelope(const IpcServer *ipc)
{
    const IpcServer::ClientLimits limits = ipc != nullptr ? ipc->limits() : IpcServer::ClientLimits{};
    const std::ptrdiff_t hardCap = std::min(limits.maxOutboundBytes, limits.maxReadyReplyBytes);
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

std::ptrdiff_t playlistBaseReplyEncodedBytes(Json baseReply, const PlaylistPageEnvelope &env)
{
    baseReply["ok"] = true;
    if (env.hasRequestId) {
        baseReply["request_id"] = env.requestId;
    }
    return static_cast<std::ptrdiff_t>(muzaiten::native::dumpJsonSafe(baseReply).size()) + 1;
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
    std::ptrdiff_t usedBytes = playlistBaseReplyEncodedBytes(baseReply, env);

    Json arr = Json::array();
    for (int i = start; i < maxEnd; ++i) {
        Json elem = buildElement(i);
        const std::ptrdiff_t elemBytes = static_cast<std::ptrdiff_t>(muzaiten::native::dumpJsonSafe(elem).size());
        const std::ptrdiff_t delta = elemBytes + (arr.empty() ? 0 : 1);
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

Json RuntimeIpcV2::handleObservedDiff(const Json &args, const std::string &actor)
{
    if (!m_core.m_queueSession) return makeError("Queue is unavailable");
    const Json effective = enrichObservedAddArgs(args);
    return m_core.m_queueSession->observedDiff(ObservedPlaylists(m_core.m_stores.profile()), effective, actor);
}

Json RuntimeIpcV2::handleQueuePlaylistDiff(const Json &args, const std::string &actor, bool edit)
{
    std::int64_t playlistId = nj::getInt64(args, "playlist_id", 0);
    std::string coreId = muzaiten::native::trimUnicode(nj::getString(args, "core_id"));
    const bool includeEphemeral = nj::getBool(args, "include_ephemeral", false);

    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == "playlist";
    if (playlistId <= 0 && coreId.empty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.empty()) {
        return Json{
            {"error", "no-linked-playlist"},
            {"code", "no-linked-playlist"},
            {"message", "Queue is not linked to a playlist and no playlist_id was provided"},
        };
    }

    const std::vector<Track> liveQueue = m_core.m_player != nullptr
        ? std::vector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
        : std::vector<Track>{};
    const bool isLinkedTarget = hasLinked
        && ((!coreId.empty() && coreId == m_core.m_queueSession->sourcePlaylistCoreId())
            || (playlistId > 0 && playlistId == m_core.m_queueSession->sourcePlaylistId()));
    const std::unordered_set<std::string> ephemeralIds = isLinkedTarget
        ? m_core.m_queueSession->ephemeralOccurrenceIds()
        : std::unordered_set<std::string>{};
    const int playNextBegin = (isLinkedTarget && m_core.m_player != nullptr && m_core.m_player->queueIndex() >= 0)
        ? m_core.m_player->queueIndex() + 1
        : -1;
    const int playNextEnd = (isLinkedTarget && m_core.m_player != nullptr)
        ? m_core.m_player->playNextInsertIndex()
        : -1;

    const std::uint64_t queueRevision = m_core.m_player ? m_core.m_player->queueRevision() : 0;
    const Async::Revision playlistRevision = hasLinked ? m_core.m_queueSession->playlistRevision() : 0;
    const std::string action = nj::getString(args, "action");
    const std::string token = nj::getString(args, "diff_token");
    const Json selected = nj::getArrayOrEmpty(args, "hunk_ids");
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    if (edit && (!isLinkedTarget || token.empty()
        || (action != "apply" && action != "revert" && action != "fork"
            && action != "reset")
        || ((action == "apply" || action == "revert") && selected.empty())
        || (action == "fork" && name.empty()))) {
        return makeError("Choose a linked playlist diff and a valid action", "invalid-request");
    }
    const bool argsRemote = nj::getBool(args, "remote_options", false);
    const auto complete = [this, liveQueue, ephemeralIds, playNextBegin, playNextEnd, includeEphemeral, argsRemote,
                           queueRevision, playlistRevision, isLinkedTarget, edit, action, token, selected, name, actor]
        (const Playlist &pl, const std::vector<PlaylistItem> &items, std::vector<Track> baseTracks,
         const std::unordered_set<std::string> &withoutSong, IpcServer::Reply later) -> std::optional<Json> {
        auto *session = m_core.m_queueSession;
        auto leftOutEntries = entriesLeftOut(isLinkedTarget ? session : nullptr, withoutSong);
        Json basis = Json::array({pl.id, pl.coreId, pl.revision, static_cast<std::int64_t>(queueRevision),
                                  static_cast<std::int64_t>(playlistRevision), includeEphemeral, playNextBegin, playNextEnd});
        for (const auto &track : baseTracks) {
            basis.push_back(Json::array({track.queueOccurrenceId, queuePlaylistCanonicalKey(track),
                                         leftOutEntries.contains(track.queueOccurrenceId)}));
        }
        const auto diffToken = sha256HexStr(muzaiten::native::dumpJsonSafe(basis));
        const std::string plCoreIdQ = pl.coreId;
        const bool linked = isLinkedTarget && session && plCoreIdQ == session->sourcePlaylistCoreId()
            && (!pl.coreId.empty() || !session->playlistLinks().empty());
        QueueSession::PlaylistLinks links;
        std::vector<std::string> entries;
        for (const auto &track : baseTracks) entries.push_back(track.queueOccurrenceId);
        if (linked) links = projectPlaylistRows(baseTracks, session->playlistLinks(), liveQueue);
        const std::vector<Track> baseVec(baseTracks.begin(), baseTracks.end());
        const std::vector<Track> liveVec(liveQueue.begin(), liveQueue.end());
        std::unordered_set<std::string> ephemeralSet;
        for (const std::string &eid : ephemeralIds) ephemeralSet.insert(eid);
        std::unordered_set<std::string> leftOut;
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (leftOutEntries.contains(entries[i])) leftOut.insert(baseVec[i].queueOccurrenceId);
        const auto diff = computeQueuePlaylistDiff(baseVec, liveVec, ephemeralSet, playNextBegin,
                                                  playNextEnd, includeEphemeral, linked, leftOut);
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (diff.baseToLive[i] < 0) continue;
            leftOutEntries.erase(entries[i]);
            leftOut.erase(baseVec[i].queueOccurrenceId);
        }
        if (!edit) {
            Json out = buildQueuePlaylistDiffReply(pl.id, plCoreIdQ, pl.name, liveQueue, diff);
            if (isLinkedTarget) {
                out["diff_token"] = diffToken;
                if (argsRemote) out["can_push_remote"] = !queueRemoteDestinations(liveQueue).empty();
            }
            return out;
        }
        auto *player = m_core.m_player;
        if (!session || !player || session->sourceKind() != "playlist"
            || (pl.coreId.empty() ? session->sourcePlaylistId() != pl.id : session->sourcePlaylistCoreId() != plCoreIdQ)
            || token != diffToken || queueRevision != player->queueRevision()
            || playlistRevision != session->playlistRevision()) {
            return makeError("The queue or backing playlist changed. Reopen the diff.",
                             "stale-precondition");
        }
        if (action == "fork") {
            if (!session->forkQueueAsNewPlaylist(name, liveQueue)) {
                return makeError("Could not fork the queue", "playlist-error");
            }
            return Json{{"accepted", true}};
        }
        std::unordered_set<int> hunks;
        std::unordered_set<int> valid;
        for (const auto &hunk : diff.hunks) {
            if (includeEphemeral || !hunk.ephemeralDetour) valid.insert(hunk.id);
        }
        for (const auto &id : selected) {
            if (!id.is_number() || !valid.contains(nj::getIntOr(id, -1))) {
                return makeError("A selected change is no longer in the diff",
                                 "stale-precondition");
            }
            hunks.insert(nj::getIntOr(id));
        }
        if (linked && session->playlistLinks().empty() && !baseTracks.empty() && !liveQueue.empty())
            return makeError("Reopen the playlist to identify its queue rows", "stale-precondition");
        if (action == "apply") {
            if (m_playlistEditsPending.contains(pl.coreId))
                return makeError("Another edit to this playlist is in progress", "busy");
            const auto priorLinks = session->playlistLinks();
            if (linked) session->setPlaylistLinks(std::move(links));
            // The save puts the entries that were left out of the queue back in their place.
            session->setPlaylistLeftOut(leftOutEntries);
            auto target = applySelectedDiffHunks(baseVec, liveVec, diff, hunks);
            std::erase_if(target, [&](const Track &row) { return leftOut.contains(row.queueOccurrenceId); });
            const bool deferred = static_cast<bool>(later);
            PlaylistUndoState before{pl, items};
            QueueSession::PlaylistSaveDone done;
            if (deferred) {
                m_playlistEditsPending.insert(pl.coreId);
                done = [this, alive = m_alive.token(), later = std::move(later), before, actor]
                       (const std::string &error, bool outdated, const std::vector<std::string> &savedEntries) {
                    if (!alive) return;
                    m_playlistEditsPending.erase(before.playlist.coreId);
                    if (error.empty()) recordQueueSave(actor, before, savedEntries);
                    later(error.empty() ? Json{{"applied", true}, {"status", m_core.ipcStatus()}}
                                        : makeError(error, outdated ? "stale-precondition" : "playlist-error"));
                };
            }
            const auto stored = pl.coreId.empty() ? std::nullopt : std::optional(pl.revision);
            if (session->applyTracksToBackingPlaylistFenced(target, {queueRevision, playlistRevision, stored}, {}, std::move(done))
                != QueueSession::PreconditionStatus::Ok) {
                if (linked) session->setPlaylistLinks(priorLinks);
                m_playlistEditsPending.erase(pl.coreId);
                return makeError("Could not apply the selected queue changes", "playlist-error");
            }
            if (deferred) return std::nullopt;
            recordQueueSave(actor, std::move(before));
        } else {
            if (linked) session->setPlaylistLinks(std::move(links));
            auto target = action == "reset" ? baseVec : revertSelectedDiffHunks(baseVec, liveVec, diff, hunks);
            const auto current = player->currentOccurrenceId();
            int index = -1;
            if (!current.empty()) {
                for (std::size_t row = 0; row < target.size(); ++row) {
                    if (target.at(row).queueOccurrenceId == current) { index = static_cast<int>(row); break; }
                }
            }
            player->resetQueue(target, index, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor, /*recordUndo=*/true);
            session->setPlaylistLeftOut(action == "reset"
                ? entriesNotQueued(entries, session->playlistLinks(), player->queue()) : std::move(leftOutEntries));
            player->prepareNext();
            session->scheduleQueueStateSave();
        }
        return Json{{"applied", true}, {"status", m_core.ipcStatus()}};
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        const std::optional<std::string> targetCore = coreId.empty() ? std::nullopt : std::optional<std::string>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [ctx, playlistId, coreId, complete, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? "Playlist read failed" : res.error.message));
                    return;
                }
                const std::string coreIdStd = coreId;
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreIdStd.empty() && pl.coreId == coreIdStd) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError("Playlist not found", "not-found"));
                    return;
                }
                std::vector<Track> baseTracks;
                const auto items = mapValue(res.value->items, found->id);
                baseTracks.reserve(items.size());
                for (const PlaylistItem &it : items) {
                    Track track = mapValue(res.value->tracks, it.occurrenceId);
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
                if (const auto out = complete(*found, items, baseTracks, entriesWithoutSong(items, res.value->tracks), reply)) reply(*out);
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError("Playlist store is unavailable");
    }
    Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError("Playlist not found", "not-found");
    }
    const auto stored = m_core.m_playlistDb->readItems(playlistId);
    if (!stored) return makeError("The playlist could not be read", "playlist-error");
    const std::vector<PlaylistItem> &items = *stored;
    pl.revision = playlistContents(pl, items);
    std::vector<std::string> paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const std::vector<Track> resolved = m_core.m_database != nullptr ? m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
    std::vector<Track> baseTracks;
    baseTracks.reserve(static_cast<std::ptrdiff_t>(items.size()));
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
    return *complete(pl, items, baseTracks, entriesWithoutSong(items, resolved), {});
}


struct RuntimeIpcV2::RemoteReview {
    enum class SourceKind { Queue, Observed, CorePlaylist, Standalone };
    SourceKind sourceKind = SourceKind::Queue;
    std::string id, reviewToken, queue, playlist, mode;
    std::string observedId, corePlaylistId, sourceTitle, sourceFingerprint;
    std::int64_t legacyPlaylistId = 0;
    bool independent = false;
    bool sourceComplete = true;
    std::uint64_t revision = 0, playlistRevision = 0;
    PlaylistAccount account;
    bool includeRecommendations = false;
    std::string desiredTitle, desiredDescription;
    Json explicitItems = Json::array();
    bool hasExplicitItems = false;
    Json preview = Json::object();
    Json basis = Json::object();
    Json projection = Json::object();
    std::vector<RemotePlaylist::Row> rows;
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

Json RuntimeIpcV2::queueRemoteDestinations(const std::vector<Track> &tracks) const
{
    Json result = Json::array();
    if (!m_core.m_extensions) return result;
    const auto routing = m_core.m_extensions->serviceRouting();
    std::unordered_set<std::string> eligible;
    for (const auto &track : tracks) {
        if (!track.hasServiceSource()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) eligible.insert(route.extensionId);
    }
    for (const auto &status : m_core.m_extensions->extensions()) {
        if (!eligible.contains(status.id)) continue;
        if (const auto account = playlistAccount(status, *routing)) result.push_back(playlistDestination(*account, status));
    }
    return result;
}

Json RuntimeIpcV2::handleQueuePlaylistRemote(const Json &args)
{
    using SourceKind = RemoteReview::SourceKind;
    auto *host = m_core.m_extensions;
    auto *session = m_core.m_queueSession;
    auto *player = m_core.m_player;
    if (!host || !session || !player) return makeError("Queue is unavailable.", "not-found");
    const std::string action = nj::getString(args, "action", "destinations");
    const bool commit = action == "commit";
    const Json stale = makeError("The queue, playlist or account changed. Review again.", "stale-precondition");
    const Json invalid = makeError("Choose and confirm an editable remote playlist.", "invalid-request");
    if (action != "destinations" && action != "list" && action != "review" && !commit) return invalid;
    if (!m_remoteRequest.expired()) return makeError("A playlist request is in progress.", "busy");

    const auto revision = player->queueRevision();
    const auto store = ObservedPlaylists(m_core.m_stores.profile());
    const std::string observedId = nj::getString(args, "observed_id");
    const std::string corePlaylistId = nj::hasField(args, "core_playlist_id")
        ? muzaiten::native::trimUnicode(nj::getString(args, "core_playlist_id"))
        : muzaiten::native::trimUnicode(nj::getString(args, "core_id"));
    const std::int64_t legacyPlaylistId = nj::getInt64(args, "playlist_id", 0);
    const bool hasCoreParam = nj::hasField(args, "core_playlist_id") || nj::hasField(args, "core_id")
        || nj::hasField(args, "playlist_id");
    const bool hasCoreSource = !corePlaylistId.empty() || legacyPlaylistId > 0;
    const bool hasExplicitItems = nj::hasField(args, "items");
    const bool standaloneFlag = nj::getBool(args, "standalone", false);
    const std::string requestedMode = nj::getString(args, "mode", "add");

    if (!commit) {
        if (observedId.empty() && (nj::hasField(args, "observed_id") || nj::hasField(args, "diff_token")
            || nj::hasField(args, "hunk_ids"))) return invalid;
        if (hasCoreParam && !hasCoreSource) return invalid;
        if (!observedId.empty() && hasCoreSource) return invalid;
        if (hasExplicitItems && (!nj::getValue(args, "items").is_array() || !observedId.empty() || hasCoreSource))
            return invalid;
        if (standaloneFlag && (!observedId.empty() || hasCoreSource)) return invalid;
    }

    const SourceKind sourceKind = !observedId.empty() ? SourceKind::Observed
        : hasCoreSource ? SourceKind::CorePlaylist
        : (hasExplicitItems || standaloneFlag) ? SourceKind::Standalone
        : SourceKind::Queue;

    Json destinations = Json::array();
    std::string only;
    Json observedSource = Json::object();
    bool observedIndependent = false;
    if (!commit && sourceKind == SourceKind::Observed) {
        observedSource = store.read(observedId);
        if (!observedSource.is_object() || observedSource.empty() || nj::getString(observedSource, "collection_kind") != "finite") return stale;
        observedIndependent = nj::getBool(observedSource, "independent", false);
        only = observedIndependent ? std::string{} : nj::getString(observedSource, "key");
        if (!observedIndependent && only.empty()) return stale;
        if (observedIndependent) {
            destinations = writableRemoteDestinations();
        } else {
            const auto routing = host->serviceRouting();
            for (const auto &status : host->extensions()) {
                if (nj::getString(observedSource, "extension") != status.id) continue;
                const auto account = playlistAccount(status, *routing);
                if (account && nj::getString(observedSource, "account") == account->account
                    && nj::getString(observedSource, "service") == account->service)
                    destinations.push_back(playlistDestination(*account, status));
            }
        }
    } else if (!commit && (sourceKind == SourceKind::CorePlaylist || sourceKind == SourceKind::Standalone
                           || (action == "destinations" && requestedMode == "create"))) {
        destinations = writableRemoteDestinations();
    } else if (!commit) {
        const auto &q = player->queue();
        destinations = queueRemoteDestinations(std::vector<Track>(q.begin(), q.end()));
    }

    if (action == "destinations") {
        if (sourceKind == SourceKind::CorePlaylist) {
            if (m_core.m_selectedHistory) {
                auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
                if (!reply) {
                    if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                    return makeError("Deferred IPC reply is unavailable.");
                }
                const std::optional<std::string> targetCore = corePlaylistId.empty()
                    ? std::nullopt : std::optional<std::string>(corePlaylistId);
                auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
                ensureLibraryReader()->corePlaylists(
                    ctx->token(), 1, targetCore, /*includeItems=*/false,
                    [ctx, corePlaylistId, legacyPlaylistId, destinations, revision, reply = std::move(reply)]
                    (Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                        if (!res.ok() || !res.value)
                            return reply(makeError(res.error.message.empty() ? "Playlist read failed" : res.error.message));
                        const std::string corePlStd = corePlaylistId;
                        const Playlist *found = nullptr;
                        for (const Playlist &pl : res.value->playlists) {
                            if ((!corePlStd.empty() && pl.coreId == corePlStd)
                                || (legacyPlaylistId > 0 && pl.id == legacyPlaylistId)) {
                                found = &pl;
                                break;
                            }
                        }
                        if (!found) return reply(makeError("Playlist not found", "not-found"));
                        reply(Json{{"destinations", destinations},
                                   {"queue_revision", static_cast<std::int64_t>(revision)},
                                   {"queue_bound", false},
                                   {"source_title", found->name},
                                   {"source_complete", true}});
                    });
                return Json::object();
            }
            if (!m_core.m_playlistDb) return makeError("Playlist store is unavailable");
            const Playlist pl = m_core.m_playlistDb->playlist(legacyPlaylistId);
            if (pl.id <= 0) return makeError("Playlist not found", "not-found");
            return Json{{"destinations", destinations},
                        {"queue_revision", static_cast<std::int64_t>(revision)},
                        {"queue_bound", false},
                        {"source_title", pl.name},
                        {"source_complete", true}};
        }
        Json out{{"destinations", destinations},
                 {"queue_revision", static_cast<std::int64_t>(revision)},
                 {"queue_bound", sourceKind == SourceKind::Queue && requestedMode != "create"}};
        if (sourceKind == SourceKind::Observed) {
            out["source_title"] = nj::getString(observedSource, "title");
            out["source_complete"] = nj::getBool(observedSource, "complete", false);
            out["source_independent"] = observedIndependent;
            out["source_revision"] = nj::getString(observedSource, "revision");
        } else if (sourceKind == SourceKind::Standalone || requestedMode == "create") {
            out["source_complete"] = true;
        }
        return out;
    }

    auto review = std::make_shared<RemoteReview>();
    if (commit) {
        if (!m_remoteReview) return stale;
        const std::string reqId = nj::getString(args, "review_id");
        const std::string reqToken = nj::getString(args, "review_token");
        if (reqId.empty() && reqToken.empty()) return stale;
        if (!reqId.empty() && reqId != m_remoteReview->id) return stale;
        if (!reqToken.empty() && reqToken != m_remoteReview->reviewToken) return stale;
        if (!m_remoteReview->plan.confirmed(args)) return invalid;
        review = std::exchange(m_remoteReview, {});
    } else {
        const std::string extension = nj::getString(args, "extension");
        const auto account = playlistAccount(host, extension);
        const bool checkQueueRevision = sourceKind == SourceKind::Queue;
        const bool isCreate = action == "review" && requestedMode == "create";
        const Json allowedDests = isCreate ? writableRemoteDestinations() : destinations;
        if (!account || nj::getString(args, "connection") != account->connection.id
            || (checkQueueRevision && nj::getInt64(args, "expected_queue_revision", -1) != static_cast<std::int64_t>(revision))
            || !std::ranges::any_of(allowedDests, [&](const Json &row) {
                return nj::getString(row, "extension") == extension;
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
        review->playlist = nj::getString(args, "remote_playlist");
        review->includeRecommendations = nj::getBool(args, "include_ephemeral", false);
        review->desiredTitle = nj::getString(args, "title");
        review->desiredDescription = nj::getString(args, "description");
        review->hasExplicitItems = hasExplicitItems;
        if (hasExplicitItems) review->explicitItems = nj::getArrayOrEmpty(args, "items");
        if (action == "review") {
            if (review->mode == "create") {
                if (!muzaiten::native::trimUnicode(review->playlist).empty()) return invalid;
                if (muzaiten::native::trimUnicode(review->desiredTitle).empty() || review->desiredTitle.contains('\0')
                    || review->desiredDescription.contains('\0')) return invalid;
            } else {
                if (review->mode == "selected" && (observedId.empty() || observedIndependent
                    || review->includeRecommendations || nj::getArrayOrEmpty(args, "hunk_ids").empty()
                    || nj::getString(args, "diff_token").empty())) return invalid;
                if (muzaiten::native::trimUnicode(review->playlist).empty() || review->playlist.contains('\0')
                    || review->playlist.size() > 512 || (!only.empty() && only != review->playlist)) return invalid;
            }
            if (sourceKind == SourceKind::Observed) {
                const bool hasToken = !nj::getString(args, "diff_token").empty();
                const bool hasHunks = nj::hasField(args, "hunk_ids");
                if (hasToken || hasHunks) {
                    if (!hasToken || !nj::getValue(args, "hunk_ids").is_array()) return invalid;
                    review->preview = Json{{"action", "preview"}, {"id", observedId},
                        {"diff_token", nj::getValue(args, "diff_token")},
                        {"hunk_ids", nj::getValue(args, "hunk_ids")}};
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

    const auto computeReviewToken = [](const RemoteReview &r) -> std::string {
        Json items = Json::array();
        for (const auto &row : r.rows) items.push_back(Json::array({row.item, row.key}));
        const Json basis = Json::array({
            r.account.extension, r.account.connection.id,
            r.account.account, r.account.service,
            r.mode, r.playlist, r.before.revision,
            r.desiredTitle, r.desiredDescription,
            std::move(items), r.sourceFingerprint,
        });
        return sha256HexStr(muzaiten::native::dumpJsonSafe(basis));
    };

    const auto resolveSource = [this, alive, self, bound, host, session, player, review, store](bool capture, std::function<void(bool)> done) {
        if (!bound() || m_core.m_queueSession != session || m_core.m_player != player) {
            done(false);
            return;
        }
        const auto &account = review->account;
        auto finish = [&](std::vector<RemotePlaylist::Row> rows, int skipped, const std::string &title,
                          bool complete, const std::string &fingerprint) {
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
            std::vector<RemotePlaylist::Row> rows;
            int skipped = 0;
            Json fpBasis = Json::array({"standalone"});
            for (const auto &v : review->explicitItems) {
                if (v.is_string()) {
                    const std::string raw = muzaiten::native::trimUnicode(nj::getStringOr(v));
                    const std::string rawStd = raw;
                    if (isExtensionMedia(rawStd)) {
                        const auto ref = MediaRef::fromUri(rawStd);
                        if (ref && ref->extensionId == account.extension && !ref->item.empty()) {
                            const std::string itemQ = ref->item;
                            rows.push_back({itemQ, {}, itemQ, {}});
                            fpBasis.push_back(ref->item);
                        } else {
                            ++skipped;
                        }
                    } else if (!raw.empty()) {
                        rows.push_back({raw, {}, raw, {}});
                        fpBasis.push_back(rawStd);
                    } else {
                        ++skipped;
                    }
                } else if (v.is_object()) {
                    const std::string item = muzaiten::native::trimUnicode(nj::getString(v, "item"));
                    const std::string path = muzaiten::native::trimUnicode(nj::getString(v, "path"));
                    const std::string title = nj::getString(v, "title");
                    if (!item.empty()) {
                        const std::string ext = nj::getString(v, "extension");
                        const std::string svc = nj::getString(v, "service");
                        if ((!ext.empty() && ext != account.extension) || (!svc.empty() && svc != account.service)) {
                            ++skipped;
                        } else {
                            rows.push_back({item, {}, title.empty() ? item : title, {}});
                            fpBasis.push_back(item);
                        }
                    } else if (isExtensionMedia(path)) {
                        const auto ref = MediaRef::fromUri(path);
                        if (ref && ref->extensionId == account.extension && !ref->item.empty()) {
                            const std::string itemQ = ref->item;
                            rows.push_back({itemQ, {}, title.empty() ? itemQ : title, {}});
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
            const std::string fp = sha256HexStr(muzaiten::native::dumpJsonSafe(fpBasis));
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
            const std::string extStd = account.extension;
            const std::string svcStd = account.service;
            const std::string connStd = account.connection.id;
            std::vector<RemotePlaylist::Row> rows;
            int skipped = 0;
            for (std::size_t i = 0; i < queue.size(); ++i) {
                const auto &track = queue[i];
                const std::string occQ = track.queueOccurrenceId;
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
                rows.push_back({ref->item, {}, track.title, {}});
            }
            const std::string fp = std::format("queue:{}:{}:{}", review->queue, review->revision, review->playlistRevision);
            finish(std::move(rows), skipped, {}, true, fp);
            return;
        }

        if (review->sourceKind == SourceKind::Observed) {
            auto extractObserved = [&](const Json &source, const std::string &tag) -> bool {
                const bool indep = nj::getBool(source, "independent", false);
                const bool comp = nj::getBool(source, "complete", false);
                if (nj::getString(source, "id") != review->observedId || nj::getString(source, "collection_kind") != "finite")
                    return false;
                if (!indep) {
                    if (nj::getString(source, "extension") != account.extension || nj::getString(source, "account") != account.account
                        || nj::getString(source, "service") != account.service)
                        return false;
                    if (review->mode != "create" && nj::getString(source, "key") != review->playlist) return false;
                }
                std::vector<RemotePlaylist::Row> rows;
                int skipped = 0;
                Json fpItems = Json::array();
                for (const auto &row : nj::getArrayOrEmpty(source, "items")) {
                    const Json listing = nj::getObjectOrEmpty(row, "listing");
                    const Json ref = listing.empty() ? nj::getObjectOrEmpty(row, "source") : listing;
                    const std::string rowExt = nj::getString(row, "source_extension");
                    const std::string rowAcct = nj::getString(row, "source_account");
                    const std::string key = nj::getString(ref, "key");
                    const bool eligible = nj::getString(ref, "service") == account.service && !key.empty()
                        && (rowExt.empty() || rowExt == account.extension)
                        && (rowAcct.empty() || rowAcct == account.account);
                    if (!eligible) {
                        if (!indep && !nj::getString(row, "occurrence_key").empty()) return false;
                        ++skipped;
                        continue;
                    }
                    const std::string occKey = (indep || review->mode == "create")
                        ? std::string{} : nj::getString(row, "occurrence_key");
                    rows.push_back({key, occKey, nj::getString(row, "title"), {}});
                    fpItems.push_back(Json::array({key, occKey}));
                }
                const std::string title = nj::getString(source, "title");
                const Json fpBasis = Json::array({tag, review->observedId,
                                                  nj::getValue(source, "revision"),
                                                  nj::getValue(source, "diff_token"),
                                                  title, comp, indep, std::move(fpItems), skipped});
                const std::string fp = sha256HexStr(muzaiten::native::dumpJsonSafe(fpBasis));
                if (capture) review->independent = indep;
                finish(std::move(rows), skipped, title, comp, fp);
                return true;
            };

            if (!review->preview.empty()) {
                Json projection = handleObservedDiff(review->preview);
                if (nj::hasField(projection, "error") || nj::getBool(projection, "stale", false)) {
                    done(false);
                    return;
                }
                if (review->mode == "selected") {
                    const auto sameSource = [&](const Json &source) {
                        return nj::getBool(source, "complete", false) && !nj::getBool(source, "independent", false)
                            && nj::getString(source, "id") == review->observedId
                            && nj::getString(source, "extension") == account.extension
                            && nj::getString(source, "account") == account.account
                            && nj::getString(source, "service") == account.service
                            && nj::getString(source, "key") == review->playlist;
                    };
                    const Json basis = store.read(review->observedId);
                    if (!basis.is_object() || basis.empty() || !sameSource(projection)
                        || nj::getValue(projection, "diff_token") != nj::getValue(review->preview, "diff_token")) {
                        done(false);
                        return;
                    }
                    projection.erase("latest_observation");
                    if (capture) {
                        if (!sameSource(basis) || nj::getString(basis, "collection_kind") != "finite"
                            || nj::getString(basis, "latest_observation").empty()) {
                            done(false);
                            return;
                        }
                        review->basis = basis;
                        review->projection = projection;
                        review->sourceTitle = nj::getString(projection, "title");
                        review->sourceComplete = true;
                        review->sourceFingerprint = nj::getString(projection, "diff_token");
                    }
                    done(basis == review->basis && projection == review->projection);
                    return;
                }
                if (!extractObserved(projection, "observed-draft")) done(false);
                return;
            }
            const Json saved = store.read(review->observedId);
            if (!saved.is_object() || saved.empty() || !extractObserved(saved, "observed-head")) done(false);
            return;
        }

        // SourceKind::CorePlaylist
        auto finishTracks = [this, alive, host, review, capture, done](const Playlist &pl, std::vector<Track> tracks) mutable {
            if (!alive.alive() || m_core.m_extensions != host || playlistAccount(host, review->account.extension) != review->account) {
                done(false);
                return;
            }
            m_core.hydrateExtensionTracks(tracks);
            const auto routing = host->serviceRouting();
            const auto &acct = review->account;
            std::vector<RemotePlaylist::Row> rows;
            int skipped = 0;
            Json fpBasis = Json::array({pl.id, pl.coreId, pl.name});
            for (const auto &track : tracks) {
                fpBasis.push_back(Json::array({track.queueOccurrenceId, track.path,
                                               track.title, track.extensionConnectionId,
                                               track.extensionListingId}));
                if (!track.hasServiceSource()) {
                    ++skipped;
                    continue;
                }
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                const auto ref = MediaRef::fromUri(route.uri);
                if (route.status != ServiceRouteResult::Status::Routed || !ref
                    || ref->extensionId != acct.extension
                    || route.extensionId != acct.extension
                    || route.service != acct.service
                    || (!route.connectionId.empty() && route.connectionId != acct.connection.id)) {
                    ++skipped;
                    continue;
                }
                rows.push_back({ref->item, {}, track.title, {}});
            }
            const std::string fp = sha256HexStr(muzaiten::native::dumpJsonSafe(fpBasis));
            const std::string plNameQ = pl.name;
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
            const std::optional<std::string> targetCore = review->corePlaylistId.empty()
                ? std::nullopt : std::optional<std::string>(review->corePlaylistId);
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            ensureLibraryReader()->corePlaylists(
                ctx->token(), 1, targetCore, /*includeItems=*/true,
                [ctx, review, finishTracks = std::move(finishTracks), done](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                    if (!res.ok() || !res.value) return done(false);
                    const std::string targetCoreStd = review->corePlaylistId;
                    const Playlist *found = nullptr;
                    for (const Playlist &pl : res.value->playlists) {
                        if ((!targetCoreStd.empty() && pl.coreId == targetCoreStd)
                            || (review->legacyPlaylistId > 0 && pl.id == review->legacyPlaylistId)) {
                            found = &pl;
                            break;
                        }
                    }
                    if (!found) return done(false);
                    std::vector<Track> tracks;
                    const auto items = mapValue(res.value->items, found->id);
                    tracks.reserve(items.size());
                    for (const PlaylistItem &it : items) {
                        Track track = mapValue(res.value->tracks, it.occurrenceId);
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
        std::vector<Track> tracks;
        tracks.reserve(static_cast<std::ptrdiff_t>(items.size()));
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
        return makeError("Deferred IPC reply is unavailable.");
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    m_remoteRequest = send;
    const auto &account = review->account;

    if (action == "list") {
        const std::string cursor = nj::getString(args, "cursor");
        host->listExtensionPlaylists(account.extension, cursor, [send, bound, only, cursor, stale, review, self]
            (Async::Result<ExtensionPlaylistList> result) {
                if (!bound() || (review->sourceKind == SourceKind::Queue
                    && (!self->m_core.m_player || self->m_core.m_player->queueRevision() != review->revision)))
                    return (*send)(stale);
                if (!result.ok() || !result.value) {
                    return (*send)(makeError(result.error.message,
                                             result.error.code));
                }
                if (!cursor.empty() && result.value->nextCursor == cursor) return (*send)(stale);
                (*send)(Json{{"playlists", RemotePlaylist::editableTargets(*result.value, only)},
                             {"next_cursor", result.value->nextCursor},
                             {"can_create", true}});
            }, account.connection.id);
        return Json::object();
    }

    resolveSource(!commit, [self, host, review, resolveSource, computeReviewToken, bound, send, stale, commit, store](bool ok) {
        if (!ok) return (*send)(stale);

        // Upstream playlist creation (`mode: "create"`).
        if (review->mode == "create") {
            if (!commit) {
                review->plan = RemotePlaylist::planCreate(review->desiredTitle, review->desiredDescription, review->rows);
                if (!review->plan.error.empty())
                    return (*send)(makeError(review->plan.error, "unsafe-playlist-edit"));
                review->id = mintUuidString();
                review->reviewToken = computeReviewToken(*review);
                self->m_remoteReview = review;
                Json out = review->plan.createPreview(review->skipped);
                out["review_id"] = review->id;
                out["review_token"] = review->reviewToken;
                out["queue_revision"] = static_cast<std::int64_t>(review->revision);
                out["queue_bound"] = review->sourceKind == SourceKind::Queue;
                out["source_fingerprint"] = review->sourceFingerprint;
                return (*send)(out);
            }
            const auto &target = review->account;
            if (!bound() || host->activeConnectionId(target.extension) != target.connection.id)
                return (*send)(stale);
            host->applyExtensionPlaylistDiff(target.extension, {}, {}, review->plan.ops,
                [self, host, review, store, bound, send](Async::Result<ExtensionPlaylistApplyResult> applied) {
                    Json uncertain = makeError("Could not verify the created playlist. Check the service before retrying.",
                                               "playlist_edit_uncertain");
                    if (!bound()) return (*send)(uncertain);
                    if (!applied.ok() || !applied.value) {
                        // These end a request whose answer never arrived or could not be read.
                        // The service may hold the playlist by then.
                        static const std::unordered_set<std::string> unanswered{
                            "timeout", "canceled", "stale_connection", "invalid_playlist_apply",
                            "extension_exited", "extension_protocol_error", "extension_output_limit",
                            "extension_cancel_timeout", "extension_write_failed",
                        };
                        if (!applied.error.code.empty() && !unanswered.contains(applied.error.code))
                            return (*send)(makeError(applied.error.message.empty()
                                ? "Could not create the playlist on the service." : applied.error.message,
                                applied.error.code));
                        return (*send)(uncertain);
                    }
                    const std::string createdId = applied.value->playlistId;
                    readRemotePlaylist(host, review->account, createdId,
                        [self, review, store, bound, send, applied = std::move(applied), uncertain, createdId]
                        (ExtensionPlaylistDetail after, Async::Error failure) {
                            if (!bound() || !failure.isEmpty()
                                || !RemotePlaylist::verifiedCreate(review->plan, *applied.value, after)) {
                                Json outcome = uncertain;
                                outcome["remote_playlist"] = createdId;
                                return (*send)(outcome);
                            }
                            const auto &owner = review->account;
                            const Json saved = store.preserveRemote(owner.extension, owner.account,
                                owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                            const bool hasSaved = saved.is_object() && !saved.empty();
                            if (hasSaved) self->notifyPlaylistsChanged();
                            const auto summary = !hasSaved
                                ? "Created and verified on the service. Reload to save the service version."
                                : "Created playlist on the service and saved it locally.";
                            Json out{{"verified", true}, {"create", true}, {"created", true},
                                {"mode", "create"}, {"revision", after.revision},
                                {"ordering", after.ordering},
                                {"remote_playlist", after.playlistId},
                                {"playlist_id", after.playlistId},
                                {"title", after.title},
                                {"description", review->plan.description},
                                {"queue_revision", static_cast<std::int64_t>(review->revision)},
                                {"review_id", review->id},
                                {"review_token", review->reviewToken},
                                {"extension", owner.extension},
                                {"connection", owner.connection.id},
                                {"generation", owner.connection.generation},
                                {"service", owner.service},
                                {"complete", true}, {"count", after.items.size()},
                                {"added", review->plan.added}, {"add_count", review->plan.added},
                                {"moved", 0}, {"readded", 0}, {"removed", 0},
                                {"skipped", review->skipped}, {"skipped_count", review->skipped},
                                {"summary", summary}};
                            if (const Json *v = nj::findField(saved, "id")) out["observed_id"] = *v;
                            if (const Json *v = nj::findField(saved, "revision")) out["verified_observation"] = *v;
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
                        return (*send)(makeError(error.message,
                                                 error.code));
                    }
                    if (!commit) {
                        if (review->mode == "selected") {
                            review->plan = RemotePlaylist::planSelected(full, review->basis, review->projection,
                                                                        nj::getArrayOrEmpty(review->preview, "hunk_ids"));
                        } else if (review->mode == "sync") {
                            const std::string desiredTitle = !muzaiten::native::trimUnicode(review->desiredTitle).empty()
                                ? muzaiten::native::trimUnicode(review->desiredTitle) : review->sourceTitle;
                            review->plan = RemotePlaylist::planSync(full, review->rows, desiredTitle, review->sourceComplete);
                        } else {
                            review->plan = RemotePlaylist::plan(full, review->rows, review->mode);
                            if (review->mode == "add" && !review->sourceComplete)
                                review->plan.partialSource = true;
                        }
                        if (!review->plan.error.empty())
                            return (*send)(makeError(review->plan.error, "unsafe-playlist-edit"));
                        if (review->sourceKind == SourceKind::Observed
                            && (review->mode == "manual" || review->mode == "readd")
                            && (!review->sourceComplete || review->rows.size() != review->plan.expected.size()))
                            return (*send)(makeError("Some upstream entries are outside the selection. Review the full membership before reordering.",
                                                     "unsafe-playlist-edit"));
                        Json out = review->plan.preview(full);
                        if (!review->plan.ops.empty()) {
                            review->id = mintUuidString();
                            review->before = std::move(full);
                            review->reviewToken = computeReviewToken(*review);
                            self->m_remoteReview = review;
                        }
                        out["review_id"] = review->id;
                        out["review_token"] = review->reviewToken;
                        out["queue_revision"] = static_cast<std::int64_t>(review->revision);
                        out["queue_bound"] = review->sourceKind == SourceKind::Queue;
                        out["source_fingerprint"] = review->sourceFingerprint;
                        out["skipped"] = review->skipped;
                        out["skipped_count"] = review->skipped;
                        return (*send)(out);
                    }
                    if (!RemotePlaylist::sameSnapshot(review->before, full)) return (*send)(stale);
                    const auto &target = review->account;
                    const Json saved = store.preserveRemote(target.extension, target.account, target.connection.generation,
                                                            target.service, full);
                    const std::string recoveryId = nj::getString(saved, "id");
                    const std::string recoveryRevision = nj::getString(saved, "revision");
                    if (recoveryId.empty() || recoveryRevision.empty() || !nj::getBool(saved, "complete", false)
                        || (review->mode == "selected" && recoveryId != nj::getString(review->basis, "id")))
                        return (*send)(makeError("Could not save a full recovery copy. No changes sent.", "recovery-failed"));
                    if (review->mode == "selected") review->basis["latest_observation"] = recoveryRevision;
                    if (!bound() || host->activeConnectionId(target.extension) != target.connection.id)
                        return (*send)(stale);
                    host->applyExtensionPlaylistDiff(target.extension, review->playlist, full.revision, review->plan.ops,
                        [self, host, review, resolveSource, store, bound, send, recoveryId, recoveryRevision]
                        (Async::Result<ExtensionPlaylistApplyResult> applied) {
                            Json uncertain = makeError("Could not verify the remote edit. Check the playlist and local recovery copy before reviewing again.",
                                                       "playlist_edit_uncertain");
                            uncertain["recovery_id"] = recoveryId;
                            uncertain["recovery_revision"] = recoveryRevision;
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
                                            return (*send)(makeError("Playlist revision changed. Review again.",
                                                                     applied.error.code));
                                        Json outcome = uncertain;
                                        outcome["revision"] = after.revision;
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
                                        const bool selected = appliedPlan.mode == "selected";
                                        const bool sync = appliedPlan.mode == "sync";
                                        bool reconciled = false;
                                        if (selected && canReconcile) {
                                            Json local = review->preview;
                                            local["action"] = "apply";
                                            const Json savedDraft = self->handleObservedDiff(local);
                                            reconciled = !nj::hasField(savedDraft, "error") && nj::hasField(savedDraft, "diff_token");
                                        }
                                        const auto &owner = review->account;
                                        const Json verified = store.preserveRemote(owner.extension, owner.account,
                                            owner.connection.generation, owner.service, after, nullptr, owner.connection.id);
                                        const bool hasVerified = verified.is_object() && !verified.empty();
                                        if (sync && canReconcile && review->sourceKind == SourceKind::Observed
                                            && !review->independent && review->skipped == 0 && review->sourceComplete
                                            && hasVerified && nj::getString(verified, "id") == review->observedId) {
                                            const std::string verifiedRev = nj::getString(verified, "revision");
                                            if (!review->preview.empty()
                                                && !nj::getArrayOrEmpty(review->preview, "hunk_ids").empty()) {
                                                Json local = review->preview;
                                                local["action"] = "apply";
                                                (void)self->handleObservedDiff(local);
                                            }
                                            if (!verifiedRev.empty()) {
                                                const Json fresh = self->handleObservedDiff(Json{{"id", review->observedId}});
                                                if (!nj::hasField(fresh, "error")
                                                    && nj::getString(fresh, "follow_observation") == verifiedRev) {
                                                    Json followReq{
                                                        {"action", "follow"},
                                                        {"id", review->observedId},
                                                        {"observation", verifiedRev},
                                                    };
                                                    if (const Json *tok = nj::findField(fresh, "diff_token")) {
                                                        followReq["diff_token"] = *tok;
                                                    }
                                                    const Json followed = self->handleObservedDiff(followReq);
                                                    if (!nj::hasField(followed, "error")) reconciled = true;
                                                }
                                            }
                                        }
                                        if (hasVerified) self->notifyPlaylistsChanged();
                                        const auto summary = !hasVerified
                                            ? "Verified on the service. Reload to save the service version. Do not resend."
                                            : selected && !reconciled
                                            ? "Verified on the service. The local draft needs review. Do not resend."
                                            : appliedPlan.switchOnly() ? "Verified Manual order. Review again to plan moves."
                                            : selected ? "Verified and saved the selected changes locally."
                                            : sync ? "Verified and synced playlist changes on the service."
                                            : "Verified the updated playlist on the service.";
                                        Json out{{"verified", true}, {"revision", after.revision},
                                            {"ordering", after.ordering},
                                            {"remote_playlist", review->playlist},
                                            {"remote_revision", review->before.revision},
                                            {"queue_revision", static_cast<std::int64_t>(review->revision)},
                                            {"review_id", review->id},
                                            {"review_token", review->reviewToken},
                                            {"extension", review->account.extension},
                                            {"connection", review->account.connection.id},
                                            {"generation", review->account.connection.generation},
                                            {"service", review->account.service},
                                            {"complete", true}, {"count", after.items.size()},
                                            {"added", appliedPlan.added}, {"moved", appliedPlan.moved},
                                            {"readded", appliedPlan.readded}, {"removed", appliedPlan.removed},
                                            {"title", after.title},
                                            {"recovery_id", recoveryId},
                                            {"recovery_revision", recoveryRevision},
                                            {"replan_required", appliedPlan.switchOnly()},
                                            {"draft_reconciled", reconciled}, {"summary", summary}};
                                        if (const Json *v = nj::findField(verified, "revision")) out["verified_observation"] = *v;
                                        (*send)(std::move(out));
                                    };
                                    if (plan.mode == "selected" || (plan.mode == "sync"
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

Json RuntimeIpcV2::handleQueuePlaylistSync(const Json &args, const std::string &effectiveActor)
{
    const std::string direction = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "direction")));
    if (direction != "queue_to_playlist" && direction != "playlist_to_queue") {
        return makeError(
            "queue-playlist-sync \"direction\" must be queue_to_playlist or playlist_to_queue",
            "invalid-request");
    }

    std::int64_t playlistId = nj::getInt64(args, "playlist_id", 0);
    std::string coreId = muzaiten::native::trimUnicode(nj::getString(args, "core_id"));
    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == "playlist";
    if (playlistId <= 0 && coreId.empty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.empty()) {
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
    if (nj::hasField(args, "expected_playlist_revision")
        && nj::getInt64(args, "expected_playlist_revision", -1) != static_cast<std::int64_t>(m_playlistsRevision))
        return makeError("The playlist changed", "stale-precondition");
    if (nj::hasField(args, "expected_queue_revision")
        && nj::getInt64(args, "expected_queue_revision", -1) != static_cast<std::int64_t>(queueRevision))
        return makeError("The queue changed", "stale-precondition");

    auto applyPlaylistToQueue = [this, effectiveActor, stale](const Playlist &pl, std::vector<Track> tracks,
                                                       const std::vector<std::string> &entries, bool deferred) -> Json {
        if (m_core.m_queueSession == nullptr || m_core.m_player == nullptr) {
            return makeError("Queue session is unavailable");
        }
        if (pl.itemCount > 0 && tracks.empty()) {
            return makeError("No playlist tracks are available. Queue unchanged.",
                             "unplayable-playlist");
        }
        m_core.hydrateExtensionTracks(tracks);
        if (stale()) return makeError("The queue or playlist changed", "stale-precondition");
        const std::string plCoreIdQ = pl.coreId;
        const std::string plNameQ = pl.name;
        const bool alreadyLinked = m_core.m_queueSession->sourceKind() == "playlist"
            && (pl.coreId.empty() ? m_core.m_queueSession->sourcePlaylistId() == pl.id
                                  : m_core.m_queueSession->sourcePlaylistCoreId() == plCoreIdQ);
        if (!alreadyLinked) {
            m_core.m_queueSession->setQueueIdentity(
                mintUuidString(),
                "playlist", pl.id, plNameQ, plCoreIdQ);
        }
        if (alreadyLinked && !pl.coreId.empty() && m_core.m_queueSession->playlistLinks().empty()
            && !tracks.empty() && !m_core.m_player->queue().empty())
            return makeError("Reopen the playlist to identify its queue rows", "stale-precondition");
        const auto &playerQueue = m_core.m_player->queue();
        m_core.m_queueSession->setPlaylistLinks(projectPlaylistRows(
            tracks, m_core.m_queueSession->playlistLinks(), std::vector<Track>(playerQueue.begin(), playerQueue.end())));
        m_core.m_queueSession->setBasePlaylistTracks(tracks);
        const std::uint64_t revBefore = m_core.m_player->queueRevision();
        m_core.m_queueSession->resetQueueToBasePlaylistFenced({}, effectiveActor);
        m_core.m_queueSession->setPlaylistLeftOut(
            entriesNotQueued(entries, m_core.m_queueSession->playlistLinks(), m_core.m_player->queue()));
        if (!tracks.empty()) {
            const auto &afterQueue = m_core.m_player->queue();
            m_core.m_queueSession->setBasePlaylistTracks(std::vector<Track>(afterQueue.begin(), afterQueue.end()));
        }
        if (deferred && !m_core.m_inIpcCommand && m_core.m_player->queueRevision() == revBefore) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(
                "queue",
                {"queue-playlist-sync", "queue"},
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
            return makeError("Deferred IPC reply is unavailable");
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::optional<std::string> targetCore = coreId.empty() ? std::nullopt : std::optional<std::string>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [this, ctx, playlistId, coreId, direction, stale, applyPlaylistToQueue = std::move(applyPlaylistToQueue),
             sharedReply, effectiveActor](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!*sharedReply) return;
                if (!res.ok() || !res.value) {
                    (*sharedReply)(makeError(res.error.message.empty() ? "Playlist read failed" : res.error.message));
                    return;
                }
                const std::string coreIdStd = coreId;
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreIdStd.empty() && pl.coreId == coreIdStd) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    (*sharedReply)(makeError("Playlist not found", "not-found"));
                    return;
                }
                const Playlist targetPlaylist = *found;
                const std::vector<PlaylistItem> existingItems = mapValue(res.value->items, found->id);

                if (direction == "playlist_to_queue") {
                    std::vector<Track> tracks;
                    tracks.reserve(existingItems.size());
                    for (const PlaylistItem &it : existingItems) {
                        Track track = mapValue(res.value->tracks, it.occurrenceId);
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
                    (*sharedReply)(applyPlaylistToQueue(targetPlaylist, std::move(tracks), entryIds(existingItems),
                                                         /*deferred=*/true));
                    return;
                }

                // queue_to_playlist on Core store.
                std::vector<Track> liveQueue = m_core.m_player != nullptr
                    ? std::vector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
                    : std::vector<Track>{};
                auto runCoreSync = [this, targetPlaylist, existingItems, sharedReply, stale, effectiveActor,
                                    withoutSong = entriesWithoutSong(existingItems, res.value->tracks)]
                                   (std::vector<Track> tracks) mutable {
                    if (stale()) {
                        (*sharedReply)(makeError("The queue or playlist changed", "stale-precondition"));
                        return;
                    }
                    using namespace muzaiten::domain;
                    const std::string targetCoreQ = targetPlaylist.coreId;
                    const bool linked = m_core.m_queueSession->sourcePlaylistCoreId() == targetCoreQ;
                    if (linked && !existingItems.empty() && m_core.m_queueSession->playlistLinks().empty()) {
                        (*sharedReply)(makeError("Reopen the playlist to identify its queue rows", "stale-precondition"));
                        return;
                    }
                    if (m_playlistEditsPending.contains(targetCoreQ)) {
                        (*sharedReply)(makeError("Another edit to this playlist is in progress", "busy"));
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
                        std::vector<Track> liveTracks;
                        std::vector<PlaylistOccurrenceInput> newInputs;
                        std::vector<int> newTrackIndices;
                        std::vector<std::string> resolvedOrder;
                        std::vector<std::string> fullOrder; // With the entries that were left out of the queue.
                        std::vector<std::string> initialOrder;
                        std::vector<PlaylistItem> initialItems;
                        std::shared_ptr<IpcServer::Reply> reply;
                    };
                    auto state = std::make_shared<SyncState>();
                    state->targetPlaylist = targetPlaylist;
                    state->liveTracks = tracks;
                    state->initialOrder = std::move(allExistingOrder);
                    state->initialItems = existingItems;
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
                            ? mapValue(m_core.m_queueSession->playlistLinks(), t.queueOccurrenceId)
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

                    const auto leftOut = entriesLeftOut(linked ? m_core.m_queueSession : nullptr, withoutSong);
                    if (linked) m_core.m_queueSession->setPlaylistLeftOut(leftOut);
                    state->fullOrder = keepEntriesLeftOut(state->resolvedOrder, state->initialOrder,
                        [&](const std::string &entry) { return leftOut.contains(entry); });

                    // Committing playlist commands advances the playlist revision.
                    auto finish = [this, state, queue = m_core.m_queueSession->queueId()]() {
                        if (m_core.m_queueSession && m_core.m_queueSession->queueId() == queue
                            && m_core.m_queueSession->sourceKind() == "playlist"
                            && m_core.m_queueSession->sourcePlaylistCoreId() == state->targetPlaylist.coreId) {
                            QueueSession::PlaylistLinks links;
                            for (std::size_t i = 0; i < state->liveTracks.size(); ++i)
                                links.insert_or_assign(state->liveTracks.at(i).queueOccurrenceId,
                                                       state->resolvedOrder.at(i));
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

                    if (state->newInputs.empty() && state->fullOrder == state->initialOrder) {
                        finish();
                        return;
                    }
                    // All changes or none, and only on the playlist that was read above.
                    m_playlistEditsPending.insert(playlistCore);
                    const auto refused = [this, state](const CoreError &error) {
                        m_playlistEditsPending.erase(state->targetPlaylist.coreId);
                        if (*state->reply)
                            (*state->reply)(error.code == CoreErrorCode::StaleRevision
                                ? makeError(error.detail, "stale-precondition") : makeError(error.detail));
                    };
                    const auto sent = m_core.m_catalogueOwner->submit(m_alive.token(),
                        CoreCommand{mintUuidString(), PlaylistCommand{SavePlaylistOccurrences{playlistCore,
                            state->targetPlaylist.revision, state->fullOrder, std::move(state->newInputs)}}, {}},
                        [this, state, finish, refused, effectiveActor](const CoreResult<CoreCommandOutcome> &out) {
                            if (!out) return refused(out.error());
                            m_playlistEditsPending.erase(state->targetPlaylist.coreId);
                            auto added = out->occurrenceIds.begin();
                            for (auto &entry : state->fullOrder)
                                if (entry.empty() && added != out->occurrenceIds.end()) entry = *added++;
                            recordQueueSave(effectiveActor, {state->targetPlaylist, state->initialItems}, state->fullOrder);
                            for (std::size_t i = 0; i < state->newTrackIndices.size() && i < out->occurrenceIds.size(); ++i)
                                state->resolvedOrder[static_cast<std::size_t>(state->newTrackIndices[i])] = out->occurrenceIds[i];
                            finish();
                        });
                    if (!sent) refused(sent.error());
                };

                std::vector<std::string> missingLocalPaths;
                std::vector<int> missingLocalIndices;
                for (int i = 0; i < static_cast<int>(liveQueue.size()); ++i) {
                    const Track &t = liveQueue.at(i);
                    if (!t.hasServiceSource() && !isExtensionMedia(t.path) && !t.path.empty()
                        && (!t.localFile || !t.localCatalogue)) {
                        missingLocalPaths.push_back(t.path);
                        missingLocalIndices.push_back(i);
                    }
                }
                if (missingLocalPaths.empty()) {
                    runCoreSync(std::move(liveQueue));
                } else {
                    auto candCtx = std::make_shared<muzaiten::native::AliveGuard>();
                    ensureLibraryReader()->localPlaylistCandidates(
                        candCtx->token(), 1, missingLocalPaths,
                        [candCtx, liveQueue = std::move(liveQueue), missingLocalIndices = std::move(missingLocalIndices),
                         runCoreSync = std::move(runCoreSync)](Async::Result<std::vector<Track>> candRes) mutable {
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
        return makeError("Playlist store is unavailable");
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError("Playlist not found", "not-found");
    }

    if (direction == "playlist_to_queue") {
        const std::vector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
        std::vector<std::string> paths;
        paths.reserve(items.size());
        // One entry per row, so that a row without a file keeps its place below.
        for (const PlaylistItem &it : items) paths.push_back(it.trackPath);
        const std::vector<Track> resolved = m_core.m_database != nullptr
            ? m_core.m_database->tracksForPaths(paths)
            : std::vector<Track>{};
        std::vector<Track> tracks;
        tracks.reserve(static_cast<std::ptrdiff_t>(items.size()));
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
        return applyPlaylistToQueue(pl, std::move(tracks), entryIds(items), /*deferred=*/false);
    }

    // queue_to_playlist on Legacy store.
    const std::vector<Track> liveQueue = m_core.m_player != nullptr
        ? std::vector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
        : std::vector<Track>{};
    const bool isLinkedTarget = hasLinked && m_core.m_queueSession->sourcePlaylistId() == playlistId;
    const auto stored = m_core.m_playlistDb->readItems(playlistId);
    if (!stored) return makeError("The playlist could not be read", "playlist-error");
    const std::vector<PlaylistItem> &currentItems = *stored;
    std::vector<std::string> currentPaths;
    for (const PlaylistItem &item : currentItems) currentPaths.push_back(item.trackPath);
    const auto leftOut = entriesLeftOut(isLinkedTarget ? m_core.m_queueSession : nullptr,
        entriesWithoutSong(currentItems, m_core.m_database ? m_core.m_database->tracksForPaths(currentPaths)
                                                           : std::vector<Track>{}));
    PlaylistUndoState before{pl, currentItems};
    if (isLinkedTarget) {
        m_core.m_queueSession->setPlaylistLeftOut(leftOut);
        if (!m_core.m_queueSession->applyTracksToBackingPlaylist(liveQueue, "IPC sync")) {
            return makeError("Failed to update playlist from queue");
        }
    } else {
        PlaylistDatabase &db = *m_core.m_playlistDb;
        // One transaction, so a failed write leaves the playlist as it was.
        if (!db.beginBatch()) {
            return makeError(db.lastError());
        }
        const auto failed = [&db] {
            const std::string error = db.lastError();
            db.rollbackBatch();
            return makeError(error.empty() ? "Failed to update playlist from queue" : error);
        };
        std::unordered_map<std::string, std::vector<std::int64_t>> idsByPath;
        std::vector<std::int64_t> storedIds;
        for (const PlaylistItem &item : currentItems) {
            idsByPath[item.trackPath].push_back(item.id);
            storedIds.push_back(item.id);
        }
        std::unordered_map<std::string, std::size_t> cursorByPath;
        std::unordered_set<std::int64_t> keptIds;
        std::vector<std::int64_t> desiredIds;
        std::vector<std::size_t> newSlots;
        std::vector<PlaylistItem> newItems;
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
                newSlots.push_back(desiredIds.size());
                newItems.push_back(playlistItemFromTrack(t));
            } else {
                keptIds.insert(itemId);
            }
            desiredIds.push_back(itemId);
        }
        if (!newItems.empty()) {
            const std::vector<std::int64_t> newIds = db.appendItems(playlistId, newItems);
            if (newIds.size() != newItems.size()) return failed();
            for (std::size_t i = 0; i < newIds.size(); ++i) desiredIds[newSlots[i]] = newIds[i];
        }
        desiredIds = keepEntriesLeftOut(desiredIds, storedIds,
            [&](std::int64_t id) { return leftOut.contains(std::to_string(id)); });
        keptIds.insert(desiredIds.begin(), desiredIds.end());
        // Each removal renumbers every row after it. The rows to remove go to the
        // end first and leave from there, so nothing is renumbered.
        const auto kept = desiredIds.size();
        for (const PlaylistItem &item : currentItems) {
            if (!keptIds.contains(item.id)) desiredIds.push_back(item.id);
        }
        if (!db.reorderItems(playlistId, desiredIds)) return failed();
        for (auto last = desiredIds.size(); last > kept; --last) {
            if (!db.removeItem(desiredIds[last - 1])) return failed();
        }
        if (!db.commitBatch()) return failed();
        notifyPlaylistsChanged();
    }
    recordQueueSave(effectiveActor, std::move(before));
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
    const Json rawItems = nj::getArrayOrEmpty(record, "items");
    if (rawItems.empty()) return;

    const auto receipts = store.readArtworkReceipts(rawItems);
    const std::string topExtension = nj::getString(record, "extension");
    const std::string topAccount = nj::getString(record, "account");
    const std::string topService = nj::getString(record, "service");

    std::optional<muzaiten::domain::CoreStore> coreStore;
    bool coreOpenAttempted = false;
    const auto resolveReleaseForRecording = [&](const std::string &recordingId) -> std::string {
        if (!recordingId.starts_with("recording_") || selectedHistory == nullptr) return {};
        if (!coreOpenAttempted) {
            coreOpenAttempted = true;
            if (auto opened = muzaiten::domain::CoreStore::open(selectedHistory->corePath())) {
                coreStore.emplace(std::move(*opened));
            }
        }
        if (!coreStore) return {};
        if (const auto sources = coreStore->recordingSources(recordingId)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        return *binding.release;
                    }
                }
            }
        }
        return {};
    };

    Json enriched = Json::array();
    for (std::size_t i = 0; i < rawItems.size(); ++i) {
        Json row = rawItems.at(i).is_object() ? rawItems.at(i) : Json::object();
        const std::string kind = nj::getString(row, "kind");
        const bool isTrackKind = kind.empty() || kind == "track" || kind == "recording";
        std::string rowExtension = nj::getString(row, "source_extension");
        if (rowExtension.empty()) rowExtension = topExtension;
        std::string rowAccount = nj::getString(row, "source_account");
        if (rowAccount.empty()) rowAccount = topAccount;

        const Json source = nj::getObjectOrEmpty(row, "source");
        const Json listing = nj::getObjectOrEmpty(row, "listing");
        const Json &delivery = listing.empty() ? source : listing;
        const std::string sourceKey = nj::getString(source, "key");
        const std::string key = nj::getString(delivery, "key");
        const std::string topItem = nj::getString(row, "item");
        const bool deliveryMatches = !listing.empty() || topItem.empty() || topItem == sourceKey;
        const std::string mediaUri = (isTrackKind && deliveryMatches && !rowExtension.empty() && !key.empty()
                                  && !key.starts_with("batch:") && !sourceKey.starts_with("batch:")
                                  && !key.contains('\0'))
            ? MediaRef{rowExtension, key}.toUri()
            : std::string{};

        // Expose extension_connection_id only for non-public rows whose account pin matches
        // the active verified provider session.
        std::string connectionId;
        const std::string scope = nj::getString(delivery, "scope");
        if (scope != "public" && !rowExtension.empty() && !rowAccount.empty()) {
            const auto provider = ObservedPlayback::activeProvider(routing, rowExtension);
            std::string service = nj::getString(delivery, "service");
            if (service.empty()) service = topService;
            if (provider && rowAccount == provider->activeAccountId
                && !service.empty() && std::ranges::contains(provider->services, service)) {
                connectionId = provider->activeConnectionId;
            }
        }

        std::string artworkRef;
        std::string artworkSha256;
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
        if (!mediaUri.empty()) {
            if (const auto hint = core.lookupCachedExtensionArtwork(mediaUri, connectionId)) {
                artworkRef = hint->artworkRef;
                artworkSha256 = hint->artworkSha256;
                listingId = hint->listingId;
                recordingId = hint->recordingId;
                releaseId = hint->releaseId;
            }
            if (listingId.empty() || recordingId.empty() || releaseId.empty()) {
                if (const auto ids = core.lookupCachedExtensionCoreIds(mediaUri, connectionId)) {
                    if (listingId.empty()) listingId = ids->listingId;
                    if (recordingId.empty()) recordingId = ids->recordingId;
                    if (releaseId.empty()) releaseId = ids->releaseId;
                }
            }
        }
        if (i < receipts.size()) {
            const auto &receipt = receipts.at(i);
            if (recordingId.empty() && !receipt.recordingId.empty()) recordingId = receipt.recordingId;
            if (listingId.empty() && !receipt.listingId.empty()) listingId = receipt.listingId;
            if (artworkSha256.empty() && !receipt.sha256.empty()) artworkSha256 = receipt.sha256;
        }
        if (!recordingId.empty() && releaseId.empty()) {
            releaseId = resolveReleaseForRecording(recordingId);
        }

        Track track;
        track.path = mediaUri;
        track.extensionConnectionId = connectionId;
        track.extensionArtworkRef = artworkRef;
        track.extensionArtworkSha256 = artworkSha256;
        track.extensionListingId = listingId;
        if (!recordingId.empty() || !releaseId.empty()) {
            LocalCatalogueIdentity cat;
            cat.recording = recordingId;
            cat.release = releaseId;
            track.localCatalogue = std::move(cat);
        }
        const std::string artworkKey = RuntimeIpcV2::artworkKeyForTrack(track);

        if (!mediaUri.empty()) {
            row["path"] = mediaUri;
            row["extension_id"] = rowExtension;
        }
        if (!connectionId.empty()) row["extension_connection_id"] = connectionId;
        if (!artworkRef.empty()) row["extension_artwork_ref"] = artworkRef;
        if (!artworkSha256.empty()) row["extension_artwork_sha256"] = artworkSha256;
        if (!listingId.empty()) row["listing_id"] = listingId;
        if (!recordingId.empty()) row["recording_id"] = recordingId;
        if (!releaseId.empty()) row["release_id"] = releaseId;
        if (!artworkKey.empty()) row["artwork_key"] = artworkKey;
        enriched.push_back(std::move(row));
    }
    record["items"] = std::move(enriched);
}

Json RuntimeIpcV2::handleObservedPlaylists(const Json &args, const std::string &actor)
{
    const ObservedPlaylists store(m_core.m_stores.profile());
    const auto routing = m_core.serviceRouting();
    const auto withConnection = [routing](Json record) {
        if (!record.is_object()) record = Json::object();
        const auto provider = ObservedPlayback::activeProvider(*routing, nj::getString(record, "extension"));
        if (provider && nj::getString(record, "account") == provider->activeAccountId
            && std::ranges::contains(provider->services, nj::getString(record, "service")))
            record["live_connection"] = provider->activeConnectionId;
        return record;
    };
    const std::string action = nj::getString(args, "action");
    const std::string id = nj::getString(args, "id");
    const std::string revision = nj::getString(args, "revision");
    std::string error;
    Json result = Json::object();
    if (action == "list") {
        Json playlists = Json::array();
        for (const auto &entry : store.list(&error)) {
            playlists.push_back(withConnection(entry.is_object() ? entry : Json::object()));
        }
        result["playlists"] = std::move(playlists);
    } else if (action == "history" && !id.empty()) {
        result["playlists"] = store.history(id, &error);
    } else if (action == "read") {
        if (!id.empty()) result = store.read(id, revision, &error);
        else if (revision.empty()) {
            result = store.lookup(nj::getString(args, "service"),
                                  nj::getString(args, "account"),
                                  nj::getString(args, "key"), &error);
        }
        if (error.empty() && result.is_object() && !result.empty()) {
            result = withConnection(std::move(result));
            enrichObservedReadRecord(result, store, m_core, *routing, m_core.m_selectedHistory.get());
        }
    } else if (action == "recover" && !id.empty() && !revision.empty()) {
        const Json selected = store.read(id, revision, &error);
        if (selected.is_object() && !selected.empty()) {
            result = store.fork(nj::getString(args, "title"),
                                nj::getArrayOrEmpty(selected, "items"), &error);
            if (result.is_object() && !result.empty()) notifyPlaylistsChanged();
        }
    } else if (action == "save") {
        const std::string routeIdStr = muzaiten::native::trimUnicode(nj::getString(args, "route_id"));
        const std::string routeId = parseCanonicalUuid(routeIdStr);
        if (routeIdStr.empty() || routeId.empty())
            return makeError("observed-playlists save requires \"route_id\"", "invalid-request");
        const auto routeIt = m_catalogueRoutes.find(routeId);
        if (routeIt == m_catalogueRoutes.end())
            return closedCatalogueRouteError(routeId);
        if (!routeIt->second.lastDetailResult || routeIt->second.lastDetailSerial == 0)
            return makeError("Active catalogue detail is not a playlist", "invalid-request");
        const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&routeIt->second.lastDetailResult->content);
        if (!rootItem || rootItem->kind != ExtensionCatalogue::SubjectKind::Playlist)
            return makeError("Active catalogue detail is not a playlist", "invalid-request");
        if (const Json *serialVal = nj::findField(args, "serial")) {
            const auto serialOpt = muzaiten::native::getInt64(*serialVal);
            if (!serialVal->is_number() || !serialOpt || *serialOpt <= 0
                || static_cast<std::uint64_t>(*serialOpt) != routeIt->second.lastDetailSerial) {
                return makeError("Playlist view changed. Reload it and try again.", "stale-precondition");
            }
        }
        const bool isGenerated = routeIt->second.lastDetailResult->detailDynamic
            || routeIt->second.lastDetailResult->collectionKind == "generated";
        const bool isEditable = rootItem->editable.value_or(false) && !isGenerated;
        if (const Json *indVal = nj::findField(args, "independent"); indVal && !indVal->is_boolean())
            return makeError("\"independent\" must be a boolean", "invalid-request");
        const bool independent = nj::hasField(args, "independent")
            ? nj::getBool(args, "independent", false)
            : !isEditable;
        const Json payload = muzaiten::runtime_ipc_detail::catalogueResultToJson(
            routeId, routeIt->second.lastDetailSerial, *routeIt->second.lastDetailResult);
        if (!independent) {
            result = observeCatalogueResult(payload, &error);
            if (!result.is_object() || result.empty()) {
                return makeError(error.empty() ? "Could not save playlist" : error,
                                 error.contains("matching provider") ? "stale-precondition" : "playlist-archive");
            }
            result = withConnection(std::move(result));
        } else {
            Json observation = payload;
            if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting()))
                return makeError("Open the matching provider account and refresh the playlist.",
                                 "stale-precondition");
            const Json session = nj::getObjectOrEmpty(observation, "session");
            const std::string extId = nj::getString(session, "extension_id");
            const std::int64_t generation = nj::getInt64(session, "connection_generation", 0);
            const std::string accountPin = nj::getString(observation, "account_pin");
            const auto services = routing->declaredServices(extId);
            Json items = nj::getArrayOrEmpty(observation, "items");
            for (std::size_t i = 0; i < items.size(); ++i) {
                Json row = items.at(i).is_object() ? items.at(i) : Json::object();
                row["source_extension"] = extId;
                row["source_account"] = accountPin;
                row["source_generation"] = generation;
                const Json source = nj::getObjectOrEmpty(row, "source");
                const Json listing = nj::getObjectOrEmpty(row, "listing");
                if (!std::ranges::contains(services, nj::getString(source, "service"))
                    || (!listing.empty() && !std::ranges::contains(services, nj::getString(listing, "service")))) {
                    row["exclude_artwork"] = true;
                }
                items[i] = std::move(row);
            }
            std::string title = muzaiten::native::trimUnicode(nj::getString(args, "title"));
            if (title.empty()) {
                const Json rootObj = nj::getObjectOrEmpty(observation, "item");
                title = muzaiten::native::trimUnicode(nj::getString(rootObj, "title"));
                if (title.empty()) title = muzaiten::native::trimUnicode(nj::getString(rootObj, "name"));
                if (title.empty()) title = muzaiten::native::trimUnicode(nj::getString(nj::getObjectOrEmpty(rootObj, "source"), "key"));
            }
            result = store.fork(title, items, &error, /*captureArtwork=*/true);
            if (result.is_object() && !result.empty()) {
                notifyPlaylistsChanged();
                result = withConnection(std::move(result));
            }
        }
    } else if (action == "export" && !id.empty()) {
        const std::string file = nj::getString(args, "file");
        if (nj::hasField(args, "file") && (file.empty() || revision.empty()))
            return makeError("Choose a new .mzt file and a saved revision.");
        const std::string profile = nj::getString(args, "profile");
        if (nj::hasField(args, "profile") && profile != "private" && profile != "sharing")
            return makeError("Choose a private or sharing profile.");
        if (const Json *incVal = nj::findField(args, "include_personal");
            incVal && (!incVal->is_boolean() || profile != "sharing"))
            return makeError("Personal inclusion requires the sharing profile.");
        result = store.exportMzt(id, revision, &error, profile == "sharing",
                                 nj::getBool(args, "include_personal", false), file);
    } else if (action == "play" && !id.empty() && !revision.empty()) {
        const std::string occurrence = nj::getString(args, "occurrence_id");
        if (nj::hasField(args, "occurrence_id") && occurrence.empty()) return makeError("Invalid saved track.");
        if (m_core.m_shutdownStarted || !m_core.m_extensions || !m_core.m_queueSession || !m_core.m_player)
            return makeError("Playback is unavailable.");
        const Json current = store.read(id, {}, &error);
        if (nj::getString(current, "revision") != revision)
            return makeError("Saved playlist changed. Reload it and try again.", "stale-precondition");
        const Json draft = handleObservedDiff(Json{{"id", id}, {"action", "read"}}, actor);
        if (nj::getBool(draft, "stale", true) || nj::getString(draft, "revision") != revision)
            return makeError("Review the existing playlist draft before playing.", "stale-precondition");
        const auto selection = ObservedPlayback::select(draft, revision, occurrence, *m_core.serviceRouting(),
            [this](const Track &track) {
                return m_core.m_extensions->readyTrackSession(track, "media.resolve");
            });
        if (!selection)
            return makeError("Track or account unavailable. Open the matching provider and refresh the playlist.",
                             "unplayable-playlist-item");
        // Unavailable source rows can stay outside the projection. Never
        // silently skip a draft addition without an admitted playback route.
        const std::unordered_set<std::ptrdiff_t> playable(selection->rows.cbegin(), selection->rows.cend());
        for (const auto &change : nj::getArrayOrEmpty(draft, "hunks")) {
            if (nj::getString(change, "kind") == "add" && !playable.contains(nj::getInt(change, "to", -1)))
                return makeError("Review unavailable additions before playing this draft.",
                                 "unplayable-playlist-item");
        }
        if (!m_core.m_queueSession->detachObservedQueue())
            return makeError("Could not save the playlist draft.", "playlist-error");
        Json receipt = m_core.submitQueueTracks(selection->tracks, AppCore::QueuePlacement::Replace,
                                                true, selection->start, actor);
        if (!nj::hasField(receipt, "error")) {
            std::vector<std::ptrdiff_t> signedRows;
            signedRows.reserve(selection->rows.size());
            for (const auto r : selection->rows) signedRows.push_back(static_cast<std::ptrdiff_t>(r));
            m_core.m_queueSession->linkObserved(current, selection->occurrences, signedRows, true);
            receipt["status"] = m_core.ipcStatus();
        }
        return receipt;
    } else {
        return makeError("Invalid observed playlist request", "invalid-request");
    }
    if (!error.empty()) return makeError(error, "playlist-archive");
    if (!result.is_object() || result.empty()) return makeError("Playlist revision unavailable", "not-found");
    return result;
}


void RuntimeIpcV2::invalidateCorePlaylistCaches()
{
    m_corePlaylistsListCache.reset();
    m_corePlaylistTracksCache.clear();
}

void RuntimeIpcV2::invalidateCorePlaylistTracksCache()
{
    m_corePlaylistTracksCache.clear();
}

// Estimates of owned memory. They cover every field that grows with a playlist.
static std::size_t textBytes(const auto &...text)
{
    return (std::size_t{0} + ... + text.capacity());
}

static std::size_t textListBytes(const std::vector<std::string> &list)
{
    std::size_t bytes = list.capacity() * sizeof(std::string);
    for (const auto &text : list) bytes += text.capacity();
    return bytes;
}

static std::size_t catalogueIdentityBytes(const std::optional<LocalCatalogueIdentity> &identity)
{
    if (!identity) return 0;
    return textBytes(identity->artistKey, identity->albumKey, identity->release, identity->slot,
               identity->recording, identity->canonicalRecording, identity->observedRecording)
        + textListBytes(identity->albumArtists) + textListBytes(identity->sourceLinks)
        + textListBytes(identity->playLinks);
}

static std::size_t playlistItemBytes(const PlaylistItem &item)
{
    return sizeof(PlaylistItem)
        + textBytes(item.trackPath, item.titleSnapshot, item.artistSnapshot, item.albumSnapshot, item.comment,
              item.sourceText, item.externalId, item.query, item.occurrenceId, item.recordingId,
              item.boundSourceId, item.connectionId, item.routeIssue.message, item.coreBody)
        + textListBytes(item.candidatePaths) + textListBytes(item.routeIssue.candidates)
        + catalogueIdentityBytes(item.localCatalogue);
}

static std::size_t playlistTrackBytes(const Track &track)
{
    const auto &ids = track.musicBrainz;
    return sizeof(Track)
        + textBytes(track.path, track.parentDir, track.filename, track.title, track.artistName,
              track.albumArtistName, track.albumTitle, track.titleSort, track.artistSort, track.albumArtistSort,
              track.albumSort, track.date, track.originalDate, track.codec, track.fullMetadataBlob,
              track.queueOccurrenceBody, track.extensionListingId, track.extensionConnectionId)
        + textBytes(ids.artistId, ids.albumArtistId, ids.releaseId, ids.releaseGroupId, ids.recordingId,
              ids.trackId, ids.workId)
        + catalogueIdentityBytes(track.localCatalogue);
}

void RuntimeIpcV2::retainCorePlaylistTracks(CorePlaylistTracksSnapshot snapshot)
{
    snapshot.bytes = sizeof(CorePlaylistTracksSnapshot);
    for (const auto &item : snapshot.items) snapshot.bytes += playlistItemBytes(item);
    for (const auto &[occurrence, track] : snapshot.tracks)
        snapshot.bytes += occurrence.capacity() + playlistTrackBytes(track);

    std::erase_if(m_corePlaylistTracksCache, [&](const CorePlaylistTracksSnapshot &e) {
        return (!snapshot.coreId.empty() && e.coreId == snapshot.coreId)
            || (snapshot.id > 0 && e.id == snapshot.id);
    });
    m_corePlaylistTracksCache.push_back(std::move(snapshot));

    // The newest entry stays even when it alone exceeds the limit: the client
    // is paging it, and each further page would otherwise repeat the full read.
    std::size_t total = 0;
    std::size_t kept = 0;
    for (auto it = m_corePlaylistTracksCache.rbegin(); it != m_corePlaylistTracksCache.rend(); ++it) {
        total += it->bytes;
        if (kept > 0 && (kept >= kMaxCorePlaylistTrackSnapshots || total > m_corePlaylistTracksByteLimit)) break;
        ++kept;
    }
    m_corePlaylistTracksCache.erase(m_corePlaylistTracksCache.begin(),
        m_corePlaylistTracksCache.end() - static_cast<std::ptrdiff_t>(kept));
}

RuntimeIpcV2::CorePlaylistStamp RuntimeIpcV2::currentCorePlaylistStamp() const
{
    CorePlaylistStamp out;
    if (m_shuttingDown || !m_core.m_selectedHistory) return out;
    const auto fsStamp = LibraryReader::statCoreFileStamp(m_core.m_selectedHistory->corePath().filePath());
    out.mainFile = {fsStamp.mainFile.exists, fsStamp.mainFile.dev, fsStamp.mainFile.ino,
                    fsStamp.mainFile.size, fsStamp.mainFile.mtimeSec, fsStamp.mainFile.mtimeNsec};
    out.walFile = {fsStamp.walFile.exists, fsStamp.walFile.dev, fsStamp.walFile.ino,
                   fsStamp.walFile.size, fsStamp.walFile.mtimeSec, fsStamp.walFile.mtimeNsec};
    out.commitEpoch = m_core.m_catalogueOwner ? m_core.m_catalogueOwner->coreCommitEpoch() : 0;
    return out;
}

void RuntimeIpcV2::scheduleCorePlaylistCacheWarmup()
{
    if (m_shuttingDown || !m_core.m_selectedHistory) return;
    m_corePlaylistsWarmTimer.start(25);
}

void RuntimeIpcV2::warmCorePlaylistsCache()
{
    if (m_shuttingDown || !m_core.m_selectedHistory || m_corePlaylistsWarmInFlight) return;
    const std::string generation = m_core.ipcStoreGeneration();
    const std::uint64_t revision = m_playlistsRevision;
    const CorePlaylistStamp liveStamp = currentCorePlaylistStamp();
    if (m_corePlaylistsListCache
        && m_corePlaylistsListCache->generation == generation
        && m_corePlaylistsListCache->playlistsRevision == revision
        && liveStamp.valid()
        && m_corePlaylistsListCache->stamp == liveStamp) {
        return;
    }
    m_corePlaylistsWarmInFlight = true;
    m_corePlaylistsWarmGuard = std::make_shared<muzaiten::native::AliveGuard>();
    const auto guard = m_corePlaylistsWarmGuard;
    const std::uint64_t commitEpochBefore = liveStamp.commitEpoch;
    ensureLibraryReader()->corePlaylists(
        guard->token(), 1, std::nullopt, /*includeItems=*/false,
        [this, guard, generation, revision, commitEpochBefore](Async::Result<LibraryReader::PlaylistSnapshot> res) {
            if (m_corePlaylistsWarmGuard == guard) m_corePlaylistsWarmInFlight = false;
            if (m_shuttingDown || !res.ok() || !res.value || !res.value->fileStamp) return;
            if (m_core.ipcStoreGeneration() != generation || m_playlistsRevision != revision) return;
            const std::uint64_t commitEpochNow = m_core.m_catalogueOwner
                ? m_core.m_catalogueOwner->coreCommitEpoch() : 0;
            if (commitEpochNow != commitEpochBefore) return;
            const auto &fs = *res.value->fileStamp;
            CorePlaylistStamp stamp;
            stamp.mainFile = {fs.mainFile.exists, fs.mainFile.dev, fs.mainFile.ino,
                              fs.mainFile.size, fs.mainFile.mtimeSec, fs.mainFile.mtimeNsec};
            stamp.walFile = {fs.walFile.exists, fs.walFile.dev, fs.walFile.ino,
                             fs.walFile.size, fs.walFile.mtimeSec, fs.walFile.mtimeNsec};
            stamp.commitEpoch = commitEpochBefore;
            if (!stamp.valid()) return;
            m_corePlaylistsListCache = CorePlaylistsListCache{
                generation,
                stamp,
                revision,
                std::move(res.value->playlists),
            };
        });
}

Json RuntimeIpcV2::handlePlaylistsList(const Json &args)
{
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", 0, 0, kMaxCollectionLimit);
    const PlaylistPageEnvelope pageEnv = capturePlaylistPageEnvelope(m_core.m_ipc);

    if (m_core.m_selectedHistory) {
        const auto buildReply = [offset, limit, pageEnv](const std::vector<Playlist> &playlists, std::uint64_t revision) {
            const int total = static_cast<int>(playlists.size());
            const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
            Json out{
                {"revision", static_cast<std::int64_t>(revision)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
            };
            fillBoundedPlaylistReplyArray(out, "playlists", total, start, maxEnd, pageEnv,
                                          [&playlists](int i) {
                                              return playlistSummaryToJson(playlists.at(static_cast<std::size_t>(i)), 0, /*isCore=*/true);
                                          });
            return out;
        };

        const std::string generation = m_core.ipcStoreGeneration();
        const std::uint64_t revision = m_playlistsRevision;
        const CorePlaylistStamp liveStamp = currentCorePlaylistStamp();
        if (m_corePlaylistsListCache
            && m_corePlaylistsListCache->generation == generation
            && m_corePlaylistsListCache->playlistsRevision == revision) {
            if (liveStamp.valid() && m_corePlaylistsListCache->stamp == liveStamp) {
                ++m_corePlaylistsListCacheHits;
                return buildReply(m_corePlaylistsListCache->playlists, revision);
            }
            invalidateCorePlaylistCaches();
        }

        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        const std::uint64_t commitEpochBefore = liveStamp.commitEpoch;
        ++m_corePlaylistsWorkerCalls;
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, std::nullopt, /*includeItems=*/false,
            [this, generation, revision, commitEpochBefore, buildReply, ctx,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? "Playlists read failed" : res.error.message));
                    return;
                }
                const std::uint64_t commitEpochNow = m_core.m_catalogueOwner
                    ? m_core.m_catalogueOwner->coreCommitEpoch() : 0;
                if (!m_shuttingDown && res.value->fileStamp
                    && m_core.ipcStoreGeneration() == generation
                    && m_playlistsRevision == revision
                    && commitEpochNow == commitEpochBefore) {
                    const auto &fs = *res.value->fileStamp;
                    CorePlaylistStamp stamp;
                    stamp.mainFile = {fs.mainFile.exists, fs.mainFile.dev, fs.mainFile.ino,
                                      fs.mainFile.size, fs.mainFile.mtimeSec, fs.mainFile.mtimeNsec};
                    stamp.walFile = {fs.walFile.exists, fs.walFile.dev, fs.walFile.ino,
                                     fs.walFile.size, fs.walFile.mtimeSec, fs.walFile.mtimeNsec};
                    stamp.commitEpoch = commitEpochBefore;
                    if (stamp.valid()) {
                        m_corePlaylistsListCache = CorePlaylistsListCache{
                            generation,
                            stamp,
                            revision,
                            res.value->playlists,
                        };
                    }
                }
                reply(buildReply(res.value->playlists, revision));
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
        {"revision", static_cast<std::int64_t>(m_playlistsRevision)},
        {"total_count", total},
        {"offset", start},
        {"limit", limit},
    };
    fillBoundedPlaylistReplyArray(out, "playlists", total, start, maxEnd, pageEnv,
                                  [&pls, &itemsMap](int i) {
                                      const Playlist &pl = pls.at(static_cast<std::size_t>(i));
                                      std::int64_t totalMs = 0;
                                      if (const auto it = itemsMap.find(pl.id); it != itemsMap.end()) {
                                          for (const PlaylistItem &item : it->second) {
                                              totalMs += std::max<std::int64_t>(0, item.durationMs);
                                          }
                                      }
                                      return playlistSummaryToJson(pl, totalMs, /*isCore=*/false);
                                  });
    return out;
}

// A collection revision alone cannot distinguish two orders returned across an
// asynchronous read. Bind the displayed playlist and its complete ordered IDs.
static std::string playlistBasis(const Playlist &playlist, const std::vector<PlaylistItem> &items)
{
    Json order = Json::array({playlist.id, playlist.coreId});
    for (const auto &item : items)
        order.push_back(playlist.coreId.empty() ? Json(item.id) : Json(item.occurrenceId));
    return sha256HexStr(muzaiten::native::dumpJsonSafe(order));
}

Json RuntimeIpcV2::handlePlaylistTracks(const Json &args)
{
    const std::int64_t id = nj::getInt64(args, "id", 0);
    const std::string coreId = nj::getString(args, "core_id");
    if (id <= 0 && coreId.empty()) {
        return makeError("playlist-tracks requires \"id\" or \"core_id\"", "invalid-request");
    }
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", kDefaultListLimit, 0, kMaxCollectionLimit);
    const PlaylistPageEnvelope pageEnv = capturePlaylistPageEnvelope(m_core.m_ipc);

    if (m_core.m_selectedHistory) {
        const auto buildTracksReply = [this, offset, limit, pageEnv](
            const Playlist &found, const std::vector<PlaylistItem> &items,
            const std::unordered_map<std::string, Track> &tracks,
            std::int64_t totalMs, const std::string &basis, std::uint64_t revision) {
            const int total = static_cast<int>(items.size());
            const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
            Json out{
                {"revision", static_cast<std::int64_t>(revision)},
                {"playlist_basis", basis},
                {"playlist", playlistSummaryToJson(found, totalMs, /*isCore=*/true)},
                {"total_count", total},
                {"offset", start},
                {"limit", limit},
            };
            std::vector<Track> sliceTracks;
            sliceTracks.reserve(static_cast<std::size_t>(std::max(0, maxEnd - start)));
            for (int i = start; i < maxEnd; ++i) {
                const PlaylistItem &it = items.at(static_cast<std::size_t>(i));
                Track track = mapValue(tracks, it.occurrenceId);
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
            m_core.hydrateExtensionTracks(sliceTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false,
                                          {}, /*allowCoreOpen=*/false);
            TrackJsonContext trackCtx;
            trackCtx.radioPickPaths = &m_core.m_radioPickPaths;
            trackCtx.generatedOccurrenceIds = m_core.m_queueSession ? &m_core.m_queueSession->generatedOccurrenceIds() : nullptr;
            trackCtx.core = &m_core;
            fillBoundedPlaylistReplyArray(out, "items", total, start, maxEnd, pageEnv,
                                          [this, &items, &sliceTracks, &trackCtx, start](int i) {
                                              return playlistTrackJson(items.at(static_cast<std::size_t>(i)),
                                                                       trackToJson(sliceTracks.at(static_cast<std::size_t>(i - start)), -1, &trackCtx));
                                          });
            return out;
        };

        const std::string generation = m_core.ipcStoreGeneration();
        const std::uint64_t playlistsRev = m_playlistsRevision;
        const std::uint64_t libraryRev = m_libraryRevision;
        const std::uint64_t routingEpoch = m_serviceRoutingEpoch;
        const CorePlaylistStamp liveStamp = currentCorePlaylistStamp();
        if (!m_corePlaylistTracksCache.empty()) {
            if (!liveStamp.valid()) {
                m_corePlaylistTracksCache.clear();
            } else {
                for (auto it = m_corePlaylistTracksCache.begin(); it != m_corePlaylistTracksCache.end(); ++it) {
                    if (it->generation != generation || it->stamp != liveStamp
                        || it->playlistsRevision != playlistsRev
                        || it->libraryRevision != libraryRev
                        || it->routingEpoch != routingEpoch) {
                        continue;
                    }
                    const bool matchesTarget = !coreId.empty()
                        ? (it->coreId == coreId)
                        : (id > 0 && it->id == id);
                    if (matchesTarget) {
                        if (it + 1 != m_corePlaylistTracksCache.end()) {
                            std::rotate(it, it + 1, m_corePlaylistTracksCache.end());
                        }
                        const auto &entry = m_corePlaylistTracksCache.back();
                        ++m_corePlaylistTracksCacheHits;
                        return buildTracksReply(entry.playlist, entry.items, entry.tracks,
                                                entry.totalDurationMs, entry.basis, playlistsRev);
                    }
                }
                std::erase_if(m_corePlaylistTracksCache, [&](const CorePlaylistTracksSnapshot &e) {
                    return e.generation != generation || e.stamp != liveStamp
                        || e.playlistsRevision != playlistsRev
                        || e.libraryRevision != libraryRev
                        || e.routingEpoch != routingEpoch;
                });
            }
        }

        std::optional<std::string> targetCore = coreId.empty() ? std::nullopt : std::optional<std::string>(coreId);
        if (!targetCore && id > 0 && m_corePlaylistsListCache
            && m_corePlaylistsListCache->generation == generation
            && m_corePlaylistsListCache->playlistsRevision == playlistsRev) {
            if (liveStamp.valid() && m_corePlaylistsListCache->stamp == liveStamp) {
                for (const Playlist &pl : m_corePlaylistsListCache->playlists) {
                    if (pl.id == id && !pl.coreId.empty()) {
                        targetCore = pl.coreId;
                        break;
                    }
                }
            } else {
                invalidateCorePlaylistCaches();
            }
        }

        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        const std::uint64_t commitEpochBefore = liveStamp.commitEpoch;
        ++m_corePlaylistsWorkerCalls;
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [this, ctx, id, coreId, generation, playlistsRev, libraryRev, routingEpoch, commitEpochBefore,
             buildTracksReply, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? "Playlist read failed" : res.error.message));
                    return;
                }
                const std::string coreIdStd = coreId;
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    const bool matchesTarget = !coreIdStd.empty()
                        ? (pl.coreId == coreIdStd)
                        : (id > 0 && pl.id == id);
                    if (matchesTarget) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError("Playlist not found", "not-found"));
                    return;
                }
                const auto items = mapValue(res.value->items, found->id);
                std::int64_t totalMs = 0;
                for (const PlaylistItem &it : items) totalMs += std::max<std::int64_t>(0, it.durationMs);
                const std::string basis = playlistBasis(*found, items);
                std::unordered_map<std::string, Track> playlistTracks;
                playlistTracks.reserve(items.size());
                for (const PlaylistItem &it : items) {
                    if (const auto tIt = res.value->tracks.find(it.occurrenceId); tIt != res.value->tracks.end()) {
                        playlistTracks.insert_or_assign(it.occurrenceId, tIt->second);
                    }
                }
                Json out = buildTracksReply(*found, items, playlistTracks, totalMs, basis, playlistsRev);
                const std::uint64_t commitEpochNow = m_core.m_catalogueOwner
                    ? m_core.m_catalogueOwner->coreCommitEpoch() : 0;
                if (!m_shuttingDown && res.value->fileStamp
                    && m_core.ipcStoreGeneration() == generation
                    && m_playlistsRevision == playlistsRev
                    && m_libraryRevision == libraryRev
                    && m_serviceRoutingEpoch == routingEpoch
                    && commitEpochNow == commitEpochBefore) {
                    const auto &fs = *res.value->fileStamp;
                    CorePlaylistStamp stamp;
                    stamp.mainFile = {fs.mainFile.exists, fs.mainFile.dev, fs.mainFile.ino,
                                      fs.mainFile.size, fs.mainFile.mtimeSec, fs.mainFile.mtimeNsec};
                    stamp.walFile = {fs.walFile.exists, fs.walFile.dev, fs.walFile.ino,
                                     fs.walFile.size, fs.walFile.mtimeSec, fs.walFile.mtimeNsec};
                    stamp.commitEpoch = commitEpochBefore;
                    if (stamp.valid()) {
                        retainCorePlaylistTracks(CorePlaylistTracksSnapshot{
                            found->coreId,
                            found->id,
                            generation,
                            stamp,
                            playlistsRev,
                            libraryRev,
                            routingEpoch,
                            *found,
                            items,
                            std::move(playlistTracks),
                            totalMs,
                            basis,
                        });
                    }
                }
                reply(std::move(out));
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError("Playlist store is unavailable");
    }
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) {
        return makeError("Playlist not found", "not-found");
    }
    const std::vector<PlaylistItem> itemsVec = m_core.m_playlistDb->items(id);
    const std::vector<PlaylistItem> items(itemsVec.begin(), itemsVec.end());
    std::int64_t totalMs = 0;
    std::vector<std::string> paths;
    paths.reserve(itemsVec.size());
    for (const PlaylistItem &it : itemsVec) {
        totalMs += std::max<std::int64_t>(0, it.durationMs);
        paths.push_back(it.trackPath);
    }
    const std::vector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
    const int total = static_cast<int>(items.size());
    const auto [start, maxEnd] = computeCollectionSlice(total, offset, limit);
    Playlist summary = pl;
    summary.itemCount = total;
    Json out{
        {"revision", static_cast<std::int64_t>(m_playlistsRevision)},
        {"playlist_basis", playlistBasis(pl, items)},
        {"playlist", playlistSummaryToJson(summary, totalMs, /*isCore=*/false)},
        {"total_count", total},
        {"offset", start},
        {"limit", limit},
    };
    std::vector<Track> sliceTracks;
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
    const auto preferences = m_core.corePreferencesForTracks(sliceTracks);
    fillBoundedPlaylistReplyArray(out, "items", total, start, maxEnd, pageEnv,
                                  [this, &items, &sliceTracks, &preferences, start](int i) {
                                      return playlistTrackJson(items.at(i),
                                          serializeTrack(sliceTracks.at(i - start), -1, preferences));
                                  });
    return out;
}

void RuntimeIpcV2::readPlaylistAlbums(const Json &args, bool create,
    std::function<void(const std::vector<Track> &, std::optional<std::uint64_t>)> apply, IpcServer::Reply reject)
{
    const auto current = [this, args, create] {
        return nj::getString(args, "store_generation") == m_core.ipcStoreGeneration()
            && nj::getInt64(args, "library_revision", -1) == static_cast<std::int64_t>(m_libraryRevision)
            && (create || nj::getInt64(args, "playlists_revision", -1) == static_cast<std::int64_t>(m_playlistsRevision));
    };
    const Json keys = nj::getArrayOrEmpty(args, "albums");
    const Json artists = nj::getArrayOrEmpty(args, "album_artists");
    if (keys.empty() || keys.size() != artists.size() || nj::hasField(args, "paths") || nj::hasField(args, "tracks")
        || nj::hasField(args, "items")) {
        reject(makeError("Supply complete album selections", "invalid-request"));
        return;
    }
    const bool core = bool(m_core.m_selectedHistory);
    std::vector<std::string> albums;
    std::set<std::pair<std::string, std::string>> seen;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const std::string key = nj::getStringOr(keys.at(i));
        const std::string artist = nj::getStringOr(artists.at(i));
        const auto identity = std::make_pair(key, core ? std::string{} : artist);
        if (key.empty() || key.contains('\0') || !artists.at(i).is_string() || artist.contains('\0')
            || seen.contains(identity)) {
            reject(makeError("Invalid or duplicate album selection", "invalid-request"));
            return;
        }
        seen.insert(identity);
        albums.push_back(key);
    }
    if (!current()) {
        reject(makeError("Library or playlist changed. Select again.", "stale-selection"));
        return;
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    auto finish = [ctx, current, apply, reject](Async::Result<LibraryReader::CatalogueRows> result) {
        if (!result.ok() || !result.value || result.value->tracks.empty() || !current()) {
            reject(makeError("Album selection is incomplete or changed. Select again.", "stale-selection"));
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
        std::map<std::pair<std::string, std::string>, std::vector<Track>> groups;
        for (const auto &track : stores.library.allTracks(albums)) {
            if (track.path.empty()) return LibraryReader::CatalogueRows{};
            groups[{track.albumTitle, track.albumArtistName}].push_back(track);
        }
        for (std::size_t i = 0; i < albums.size(); ++i) {
            const auto group = groups.find({albums.at(i), nj::getStringOr(artists.at(i))});
            if (group == groups.cend()) return LibraryReader::CatalogueRows{};
            rows.tracks.insert(rows.tracks.end(), group->second.begin(), group->second.end());
        }
        return rows;
    }, std::move(finish));
}

bool RuntimeIpcV2::parsePlaylistAddInputs(const Json &args, std::vector<PlaylistTrackInput> &out, std::string &errorOut)
{
    out.clear();
    const bool hasPaths = nj::hasField(args, "paths");
    const bool hasItems = nj::hasField(args, "items");
    const bool hasTracks = nj::hasField(args, "tracks");
    if (hasPaths && !nj::getValue(args, "paths").is_array()) {
        errorOut = "Invalid playlist paths";
        return false;
    }
    if (hasItems && !nj::getValue(args, "items").is_array()) {
        errorOut = "Invalid playlist items";
        return false;
    }
    if (hasTracks && !nj::getValue(args, "tracks").is_array()) {
        errorOut = "Invalid playlist tracks";
        return false;
    }
    if (hasItems && hasTracks) {
        errorOut = "Supply either items or tracks, not both";
        return false;
    }

    const auto parseStructuredArray = [&](const Json &arr) -> bool {
        out.reserve(static_cast<std::ptrdiff_t>(arr.size()));
        for (const auto &value : arr) {
            if (!value.is_object()) {
                errorOut = "Each playlist item must be an object";
                return false;
            }
            const Json *pathVal = nj::findField(value, "path");
            if (!pathVal || !pathVal->is_string()) {
                errorOut = "Invalid playlist path";
                return false;
            }
            PlaylistTrackInput entry;
            entry.path = nj::getStringOr(*pathVal);
            if (entry.path.empty() || entry.path.contains('\0')) {
                errorOut = "Invalid playlist path";
                return false;
            }
            entry.isExtension = isExtensionMedia(entry.path);
            if (entry.isExtension && !MediaRef::fromUri(entry.path)) {
                errorOut = "Invalid extension media URI";
                return false;
            }
            entry.extensionConnectionId = nj::getString(value, "extension_connection_id");
            if (entry.extensionConnectionId.empty())
                entry.extensionConnectionId = nj::getString(value, "connection_id");
            entry.recordingId = nj::getString(value, "recording_id");
            entry.listingId = nj::getString(value, "listing_id");
            entry.title = nj::getString(value, "title");
            entry.artist = nj::getString(value, "artist");
            entry.album = nj::getString(value, "album");
            if (nj::hasField(value, "duration_ms")) {
                entry.durationMs = std::max<std::int64_t>(0, nj::getInt64(value, "duration_ms", 0));
            } else if (nj::hasField(value, "duration_sec")) {
                entry.durationMs = std::max<std::int64_t>(0, static_cast<std::int64_t>(nj::getDouble(value, "duration_sec", 0.0) * 1000.0));
            }
            const Json *catPtr = nj::findField(value, "catalogue");
            const Json &catObj = (catPtr && catPtr->is_object()) ? *catPtr : value;
            const std::string routeText = nj::hasField(catObj, "route_id")
                ? nj::getString(catObj, "route_id")
                : nj::getString(catObj, "catalogue_route");
            const std::int64_t serialVal = nj::hasField(catObj, "serial")
                ? nj::getInt64(catObj, "serial", 0)
                : nj::getInt64(catObj, "catalogue_serial", 0);
            if (!routeText.empty() && serialVal > 0) {
                const std::string parsedRoute = parseCanonicalUuid(routeText);
                if (!parsedRoute.empty()) {
                    entry.catalogueRouteId = parsedRoute;
                    entry.catalogueSerial = static_cast<std::uint64_t>(serialVal);
                    entry.hasCatalogueCoords = true;
                    entry.catalogueDetail = nj::hasField(catObj, "detail")
                        ? nj::getBool(catObj, "detail", false)
                        : nj::getBool(catObj, "catalogue_detail", false);
                    const Json *rowVal = nj::hasField(catObj, "row")
                        ? nj::findField(catObj, "row")
                        : nj::findField(catObj, "catalogue_row");
                    if (rowVal && rowVal->is_number()) {
                        const std::int64_t rowIdx = nj::getInt64Or(*rowVal, -1);
                        if (rowIdx >= 0) entry.catalogueRow = static_cast<std::ptrdiff_t>(rowIdx);
                    }
                }
            }
            out.push_back(std::move(entry));
        }
        return true;
    };

    if (hasItems || hasTracks) {
        const Json structured = nj::getArrayOrEmpty(args, hasItems ? "items" : "tracks");
        if (!parseStructuredArray(structured)) return false;
        if (hasPaths) {
            const Json pathsArr = nj::getArrayOrEmpty(args, "paths");
            if (pathsArr.size() != out.size()) {
                errorOut = "Playlist paths and items count mismatch";
                return false;
            }
            for (std::size_t i = 0; i < pathsArr.size(); ++i) {
                if (!pathsArr.at(i).is_string() || nj::getStringOr(pathsArr.at(i)) != out.at(static_cast<std::ptrdiff_t>(i)).path) {
                    errorOut = "Playlist paths and items mismatch";
                    return false;
                }
            }
        }
        return true;
    }

    if (hasPaths) {
        const Json pathsArr = nj::getArrayOrEmpty(args, "paths");
        out.reserve(static_cast<std::ptrdiff_t>(pathsArr.size()));
        for (const auto &value : pathsArr) {
            if (!value.is_string()) {
                errorOut = "Invalid playlist paths";
                return false;
            }
            const std::string path = nj::getStringOr(value);
            if (path.empty() || path.contains('\0')) {
                errorOut = "Invalid playlist paths";
                return false;
            }
            PlaylistTrackInput entry;
            entry.path = path;
            entry.isExtension = isExtensionMedia(path);
            if (entry.isExtension && !MediaRef::fromUri(path)) {
                errorOut = "Invalid extension media URI";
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
    const std::string inputPathStd = input.path;
    const auto targetRef = MediaRef::fromUri(inputPathStd);
    const auto routing = m_core.serviceRouting();

    auto matchesTarget = [&](const std::string &candidatePath) {
        if (candidatePath == inputPathStd) return true;
        if (!targetRef) return false;
        const auto candRef = MediaRef::fromUri(candidatePath);
        return candRef && candRef->extensionId == targetRef->extensionId && candRef->item == targetRef->item;
    };

    if (input.hasCatalogueCoords) {
        const auto routeIt = m_catalogueRoutes.find(input.catalogueRouteId);
        if (routeIt != m_catalogueRoutes.cend()) {
            const CatalogueRouteState &route = routeIt->second;
            const auto tryResult = [&](const std::optional<ExtensionCatalogue::Result> &resOpt, std::uint64_t resSerial,
                                       Async::RequestId resRequestId, bool isDetail) -> bool {
                if (!resOpt || resSerial != input.catalogueSerial) return false;
                const ExtensionCatalogue::Result &res = *resOpt;
                const ExtensionCatalogue::Item *catItem = nullptr;
                if (isDetail && input.catalogueRow) {
                    if (*input.catalogueRow < res.detailItems.size())
                        catItem = &res.detailItems.at(*input.catalogueRow);
                } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content);
                           page && input.catalogueRow) {
                    if (*input.catalogueRow < page->items.size())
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
        const std::string inputConnStd = input.extensionConnectionId;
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
    if (!input.extensionConnectionId.empty() && out.track.extensionConnectionId.empty()
        && !out.track.isPublicExtensionListing()) {
        out.track.extensionConnectionId = input.extensionConnectionId;
    }
    if (out.track.title.empty() && !input.title.empty()) out.track.title = input.title;
    if (out.track.artistName.empty() && !input.artist.empty()) out.track.artistName = input.artist;
    if (out.track.albumTitle.empty() && !input.album.empty()) out.track.albumTitle = input.album;
    if (out.track.durationMs <= 0 && input.durationMs > 0) out.track.durationMs = input.durationMs;
    if (out.track.title.empty() && targetRef) out.track.title = targetRef->item;
    if (!input.recordingId.empty() && (!out.track.localCatalogue || out.track.localCatalogue->recording.empty())) {
        if (!out.track.localCatalogue) out.track.localCatalogue.emplace();
        out.track.localCatalogue->recording = input.recordingId;
    }
    if (!input.listingId.empty() && out.track.extensionListingId.empty()) {
        out.track.extensionListingId = input.listingId;
    }
    return out;
}

void RuntimeIpcV2::resolveCorePlaylistInputs(
    std::vector<PlaylistTrackInput> inputs,
    std::function<void(std::vector<Track>, std::optional<std::uint64_t>, bool admittedExtension)> done,
    std::function<void(Json)> reject)
{
    if (inputs.empty()) {
        done({}, std::nullopt, false);
        return;
    }
    struct ResolveState {
        std::vector<PlaylistTrackInput> inputs;
        std::vector<std::ptrdiff_t> localIndices;
        std::vector<std::string> localPaths;
        std::vector<std::ptrdiff_t> extIndices;
        std::vector<Track> resolved;
        std::optional<std::uint64_t> frontier;
        bool admittedAnyExtension = false;
        std::function<void(std::vector<Track>, std::optional<std::uint64_t>, bool)> done;
        std::function<void(Json)> reject;
    };
    auto state = std::make_shared<ResolveState>();
    state->inputs = std::move(inputs);
    state->resolved.resize(state->inputs.size());
    state->done = std::move(done);
    state->reject = std::move(reject);

    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(state->inputs.size()); ++i) {
        if (state->inputs.at(i).isExtension) {
            state->extIndices.push_back(i);
        } else {
            state->localIndices.push_back(i);
            state->localPaths.push_back(state->inputs.at(i).path);
        }
    }

    auto resolveExtensions = [this, state]() mutable {
        if (state->extIndices.empty()) {
            state->done(std::move(state->resolved), state->frontier, state->admittedAnyExtension);
            return;
        }
        if (!m_core.m_selectedHistory) {
            state->reject(makeError("Core store is unavailable"));
            return;
        }

        struct ExtEntry {
            std::ptrdiff_t outputIndex = 0;
            Track track;
            std::optional<ExtensionCatalogue::ObservationSelection> catalogueSelection;
            bool ready = false;
        };
        auto extEntries = std::make_shared<std::vector<ExtEntry>>();
        extEntries->reserve(state->extIndices.size());
        std::vector<Track> hydrateBatch;
        hydrateBatch.reserve(state->extIndices.size());
        for (const std::ptrdiff_t outIdx : state->extIndices) {
            auto cand = buildExtensionPlaylistCandidate(state->inputs.at(outIdx));
            hydrateBatch.push_back(cand.track);
            extEntries->push_back({outIdx, std::move(cand.track), std::move(cand.catalogueSelection), false});
        }
        m_core.hydrateExtensionTracks(hydrateBatch, /*fresherLive=*/false, /*patchLiveQueue=*/false);
        for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(extEntries->size()); ++k) {
            (*extEntries)[k].track = std::move(hydrateBatch[k]);
        }

        const auto core = muzaiten::domain::CoreStore::open(m_core.m_selectedHistory->corePath());
        if (!core) {
            state->reject(makeError("Core store is unavailable"));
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

        std::vector<std::ptrdiff_t> catAdmitQueue;
        for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(extEntries->size()); ++k) {
            auto &entry = (*extEntries)[k];
            if (isMaterialized(entry.track)) {
                entry.ready = true;
            } else if (entry.catalogueSelection && m_core.m_extensions != nullptr) {
                catAdmitQueue.push_back(k);
            }
        }

        auto finishFallbackAdmit = [this, state, extEntries]() mutable {
            std::vector<std::ptrdiff_t> fallbackIndices;
            std::vector<Track> fallbackTracks;
            for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(extEntries->size()); ++k) {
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
                for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(extEntries->size()); ++k) {
                    const auto &entry = extEntries->at(k);
                    if (!entry.ready || !entry.track.localCatalogue
                        || entry.track.localCatalogue->recording.empty()
                        || !entry.track.extensionListingId.starts_with("listing_")) {
                        state->reject(makeError("Extension track could not be admitted to Core"));
                        return;
                    }
                    state->resolved[entry.outputIndex] = entry.track;
                }
                state->done(std::move(state->resolved),
                            state->admittedAnyExtension ? std::nullopt : state->frontier,
                            state->admittedAnyExtension);
            };

            if (fallbackTracks.empty()) {
                finalizeAll();
                return;
            }

            state->admittedAnyExtension = true;
            m_core.admitExtensionTracks(
                m_alive.token(), std::move(fallbackTracks),
                [this, state, extEntries, fallbackIndices = std::move(fallbackIndices),
                 finalizeAll = std::move(finalizeAll)](AppCore::LocalFileAdmissionResult admitted) mutable {
                    if (!admitted.error.empty()) {
                        state->reject(makeError(admitted.error));
                        return;
                    }
                    if (admitted.items.size() != fallbackIndices.size()) {
                        state->reject(makeError("Could not admit extension tracks for playlist"));
                        return;
                    }
                    std::vector<Track> rehydrate;
                    rehydrate.reserve(fallbackIndices.size());
                    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(admitted.items.size()); ++i) {
                        const auto &resItem = admitted.items.at(i);
                        if (!resItem.track || !resItem.track->localCatalogue
                            || resItem.track->localCatalogue->recording.empty()
                            || !resItem.track->extensionListingId.starts_with("listing_")) {
                            state->reject(makeError(resItem.error.empty()
                                ? "Could not admit extension track for playlist"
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
                    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(fallbackIndices.size()); ++i) {
                        auto &dst = (*extEntries)[fallbackIndices.at(i)];
                        dst.track = std::move(rehydrate[i]);
                        dst.ready = dst.track.localCatalogue
                            && !dst.track.localCatalogue->recording.empty()
                            && dst.track.extensionListingId.starts_with("listing_");
                    }
                    finalizeAll();
                });
        };

        if (catAdmitQueue.empty()) {
            finishFallbackAdmit();
            return;
        }

        auto queuePtr = std::make_shared<std::vector<std::ptrdiff_t>>(std::move(catAdmitQueue));
        auto cursor = std::make_shared<std::ptrdiff_t>(0);
        auto stepCat = std::make_shared<std::function<void()>>();
        *stepCat = [this, state, extEntries, queuePtr, cursor, stepCat,
                    finishFallbackAdmit = std::move(finishFallbackAdmit)]() mutable {
            if (*cursor >= static_cast<std::ptrdiff_t>(queuePtr->size())) {
                const auto finished = std::move(*stepCat);
                finishFallbackAdmit();
                return;
            }
            const std::ptrdiff_t entryIdx = queuePtr->at((*cursor)++);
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
                        std::vector<Track> one{dst.track};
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

    if (state->localPaths.empty()) {
        resolveExtensions();
        return;
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->localPlaylistFiles(
        ctx->token(), 1, state->localPaths, LibraryReader::PlaylistLookup::Occurrences,
        [ctx, state, resolveExtensions = std::move(resolveExtensions)](
            Async::Result<std::vector<Track>> res, std::uint64_t frontier) mutable {
            if (!res.ok() || !res.value || res.value->size() != state->localIndices.size()) {
                state->reject(makeError(res.error.message.empty()
                    ? "Invalid playlist paths" : res.error.message));
                return;
            }
            for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(state->localIndices.size()); ++i) {
                state->resolved[state->localIndices.at(i)] = std::move((*res.value)[i]);
            }
            state->frontier = frontier;
            resolveExtensions();
        });
}

bool RuntimeIpcV2::resolveLegacyPlaylistInputs(const std::vector<PlaylistTrackInput> &inputs, bool strictLocalFiles,
                                               std::vector<Track> &out, std::string &errorOut) const
{
    out.clear();
    out.resize(inputs.size());
    std::vector<std::ptrdiff_t> localIndices;
    std::vector<std::string> localPaths;
    std::vector<std::ptrdiff_t> extIndices;
    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(inputs.size()); ++i) {
        if (inputs.at(i).isExtension) {
            extIndices.push_back(i);
        } else {
            localIndices.push_back(i);
            localPaths.push_back(inputs.at(i).path);
        }
    }

    if (!localPaths.empty()) {
        const auto sources = m_core.radioSources();
        const std::vector<Track> dbTracks = m_core.m_database
            ? m_core.m_database->tracksForPaths(localPaths)
            : std::vector<Track>{};
        for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(localIndices.size()); ++i) {
            const std::ptrdiff_t outIdx = localIndices.at(i);
            const auto &in = inputs.at(outIdx);
            if (strictLocalFiles) {
                if (!in.path.starts_with('/') || !pathIsFile(in.path) || !pathIsReadable(in.path)) {
                    errorOut = "Playlist track is unavailable";
                    return false;
                }
                Track t = m_core.ipcPathTrack(sources, in.path);
                if (t.path != in.path) {
                    errorOut = "Playlist track is unavailable";
                    return false;
                }
                out[outIdx] = std::move(t);
            } else {
                Track t = (static_cast<std::size_t>(i) < dbTracks.size()
                           && !dbTracks.at(static_cast<std::size_t>(i)).path.empty())
                    ? dbTracks.at(static_cast<std::size_t>(i))
                    : Track{};
                if (t.path.empty()) {
                    const std::string absPath = absoluteFilePath(in.path);
                    t.path = absPath;
                    t.title = (in.title.empty() ? completeBaseName(absPath) : in.title);
                    t.artistName = in.artist;
                    t.albumTitle = in.album;
                    t.durationMs = in.durationMs;
                }
                out[outIdx] = std::move(t);
            }
        }
    }

    if (!extIndices.empty()) {
        std::vector<Track> extTracks;
        extTracks.reserve(extIndices.size());
        for (const std::ptrdiff_t outIdx : extIndices) {
            extTracks.push_back(buildExtensionPlaylistCandidate(inputs.at(outIdx)).track);
        }
        m_core.hydrateExtensionTracks(extTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false);
        for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(extIndices.size()); ++i) {
            out[extIndices.at(i)] = std::move(extTracks[i]);
        }
    }
    return true;
}

Json RuntimeIpcV2::enrichObservedAddArgs(const Json &args) const
{
    if (nj::getString(args, "action") != "add"
        || nj::hasField(args, "queue_index") || nj::hasField(args, "source_id")) {
        return args;
    }
    const bool hasDirect = nj::hasField(args, "items") || nj::hasField(args, "tracks")
        || nj::hasField(args, "paths") || nj::hasField(args, "track") || nj::hasField(args, "path");
    if (!hasDirect) return args;

    Json normalized = args;
    if (nj::hasField(args, "track") && !nj::hasField(args, "items") && !nj::hasField(args, "tracks")) {
        normalized["items"] = Json::array({nj::getValue(args, "track")});
        normalized.erase("track");
    } else if (nj::hasField(args, "path") && !nj::hasField(args, "paths")
               && !nj::hasField(args, "items") && !nj::hasField(args, "tracks")) {
        normalized["paths"] = Json::array({nj::getValue(args, "path")});
        normalized.erase("path");
    }

    std::vector<PlaylistTrackInput> inputs;
    std::string err;
    if (!parsePlaylistAddInputs(normalized, inputs, err) || inputs.empty()) {
        return args;
    }

    std::vector<Track> resolved(inputs.size());
    std::vector<std::ptrdiff_t> extIndices;
    std::vector<std::ptrdiff_t> localIndices;
    std::vector<std::string> localPaths;
    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(inputs.size()); ++i) {
        if (inputs.at(i).isExtension) {
            extIndices.push_back(i);
        } else {
            localIndices.push_back(i);
            localPaths.push_back(inputs.at(i).path);
        }
    }
    if (!extIndices.empty()) {
        std::vector<Track> batch;
        batch.reserve(extIndices.size());
        for (const std::ptrdiff_t idx : extIndices) {
            batch.push_back(buildExtensionPlaylistCandidate(inputs.at(idx)).track);
        }
        m_core.hydrateExtensionTracks(batch, /*fresherLive=*/false, /*patchLiveQueue=*/false);
        for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(extIndices.size()); ++k) {
            resolved[extIndices.at(k)] = std::move(batch[k]);
        }
    }
    if (!localPaths.empty()) {
        const auto sources = m_core.radioSources();
        for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(localIndices.size()); ++k) {
            const std::ptrdiff_t idx = localIndices.at(k);
            const auto &in = inputs.at(idx);
            Track t = m_core.ipcPathTrack(sources, in.path);
            if (t.path.empty()) {
                t.path = in.path;
                t.title = (in.title.empty() ? completeBaseName(in.path) : in.title);
                t.artistName = in.artist;
                t.albumTitle = in.album;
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
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    if (name.empty()) {
        return makeError("playlist-create needs a non-empty \"name\"", "invalid-request");
    }
    const std::string comment = nj::getString(args, "comment");
    const bool editions = nj::hasField(args, "albums") || nj::hasField(args, "album_artists");
    if (editions && !m_core.m_selectedHistory) {
        if (!m_core.m_playlistDb) return makeError("Playlist store is unavailable");
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        readPlaylistAlbums(args, true, [this, permit, name, comment, reply](const std::vector<Track> &tracks, auto) {
            if (!*permit) return;
            auto &db = *m_core.m_playlistDb;
            std::vector<PlaylistItem> items;
            items.reserve(static_cast<std::size_t>(tracks.size()));
            for (const auto &track : tracks) items.push_back(playlistItemFromTrack(track));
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
            reply(Json{{"id", id}, {"name", name}, {"comment", comment},
                       {"added", static_cast<int>(tracks.size())}, {"is_core", false}});
        }, reply);
        return Json::object();
    }
    if (m_core.m_selectedHistory) {
        if (!m_core.m_catalogueOwner) return makeError("Playlist store is unavailable");
        std::vector<PlaylistTrackInput> inputs;
        std::string parseErr;
        if (!editions && !parsePlaylistAddInputs(args, inputs, parseErr))
            return makeError(parseErr.empty() ? "Invalid playlist paths" : parseErr,
                             "invalid-request");
        auto permit = std::make_shared<bool>(true);
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        auto submitCreate = [this, name, comment, sharedReply, permit](const std::vector<Track> &tracks, std::optional<std::uint64_t> frontier) mutable {
            using namespace muzaiten::domain;
            if (!*permit) return;
            CreatePlaylist cmd;
            cmd.name = name;
            cmd.description = comment;
            for (const Track &t : tracks) {
                cmd.occurrences.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
            }
            const auto cmdId = mintUuidString();
            const auto sent = m_core.m_catalogueOwner->submit(
                m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, frontier},
                [this, name, comment, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                    if (!*sharedReply) return;
                    if (!out) {
                        (*sharedReply)(makeError(out.error().detail));
                        return;
                    }
                    notifyPlaylistsChanged();
                    (*sharedReply)(Json{
                        {"core_id", out->playlistId.value_or("")},
                        {"name", name},
                        {"comment", comment},
                        {"added", static_cast<int>(out->occurrenceIds.size())},
                        {"is_core", true},
                    });
                });
            if (!sent && *sharedReply) (*sharedReply)(makeError(sent.error().detail));
        };
        if (editions) {
            readPlaylistAlbums(args, true, std::move(submitCreate), *sharedReply);
        } else if (inputs.empty()) {
            submitCreate({}, std::nullopt);
        } else {
            resolveCorePlaylistInputs(
                std::move(inputs),
                [submitCreate = std::move(submitCreate)](std::vector<Track> tracks, std::optional<std::uint64_t> frontier, bool) mutable {
                    submitCreate(tracks, frontier);
                },
                [sharedReply](Json err) mutable {
                    if (*sharedReply) (*sharedReply)(std::move(err));
                });
        }
        return Json::object();
    }

    std::vector<PlaylistTrackInput> inputs;
    std::string parseErr;
    if (!parsePlaylistAddInputs(args, inputs, parseErr)) {
        return makeError(parseErr.empty() ? "Invalid playlist paths" : parseErr,
                         "invalid-request");
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError("Playlist store is unavailable");
    }
    std::vector<Track> resolvedTracks;
    if (!inputs.empty() && !resolveLegacyPlaylistInputs(inputs, /*strictLocalFiles=*/false, resolvedTracks, parseErr)) {
        return makeError(parseErr.empty() ? "Invalid playlist tracks" : parseErr);
    }
    std::vector<PlaylistItem> items;
    items.reserve(resolvedTracks.size());
    for (const Track &t : resolvedTracks) {
        items.push_back(playlistItemFromTrack(t));
    }
    auto &db = *m_core.m_playlistDb;
    if (!db.beginBatch()) {
        return makeError(db.lastError());
    }
    const std::int64_t id = db.createPlaylist(name, comment);
    if (id == 0 || db.appendItems(id, items).size() != items.size() || !db.commitBatch()) {
        const std::string error = db.lastError();
        db.rollbackBatch();
        return makeError(error.empty() ? "Could not create the playlist" : error);
    }
    notifyPlaylistsChanged();
    return Json{
        {"id", id},
        {"name", name},
        {"comment", comment},
        {"added", static_cast<int>(items.size())},
        {"is_core", false},
    };
}

Json RuntimeIpcV2::handlePlaylistRename(const Json &args)
{
    const std::int64_t id = nj::getInt64(args, "id", 0);
    const std::string coreId = nj::getString(args, "core_id");
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    if (name.empty()) {
        return makeError("playlist-rename needs a non-empty \"name\"", "invalid-request");
    }
    if (nj::hasField(args, "comment") && nj::getBool(args, "truncated", false)) {
        return makeError("Refusing to overwrite a comment from a truncated copy",
                         "truncated-comment");
    }

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.empty()) {
            return makeError("playlist-rename in Core mode requires \"core_id\"",
                             "invalid-request");
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId;
        cmd.name = name;
        if (nj::hasField(args, "comment")) {
            cmd.description = nj::getString(args, "comment");
        }
        const auto cmdId = mintUuidString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, name, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(out.error().detail));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)(Json{
                    {"core_id", coreId},
                    {"name", name},
                    {"renamed", true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(sent.error().detail));
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError("playlist-rename requires a valid \"id\"", "invalid-request");
    }
    auto &db = *m_core.m_playlistDb;
    if (!db.beginBatch()) {
        return makeError(db.lastError());
    }
    if (db.playlist(id).id == 0) {
        db.rollbackBatch();
        return makeError("Playlist not found", "not-found");
    }
    if (!db.renamePlaylist(id, name)
        || (nj::hasField(args, "comment") && !db.setPlaylistComment(id, nj::getString(args, "comment")))
        || !db.commitBatch()) {
        const std::string error = db.lastError();
        db.rollbackBatch();
        return makeError(error.empty() ? "Could not rename the playlist" : error);
    }
    notifyPlaylistsChanged();
    return Json{
        {"id", id},
        {"name", name},
        {"renamed", true},
    };
}

Json RuntimeIpcV2::handlePlaylistDelete(const Json &args)
{
    const std::int64_t id = nj::getInt64(args, "id", 0);
    const std::string coreId = nj::getString(args, "core_id");

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.empty()) {
            return makeError("playlist-delete in Core mode requires \"core_id\"",
                             "invalid-request");
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId;
        cmd.retire = true;
        const auto cmdId = mintUuidString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            m_alive.token(), CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(out.error().detail));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)(Json{
                    {"core_id", coreId},
                    {"deleted", true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(sent.error().detail));
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError("playlist-delete requires a valid \"id\"", "invalid-request");
    }
    if (!m_core.m_playlistDb->deletePlaylist(id)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    notifyPlaylistsChanged();
    return Json{
        {"id", id},
        {"deleted", true},
    };
}

void RuntimeIpcV2::recordPlaylistStep(const std::string &key, const std::string &actor, PlaylistUndoState oldState,
                                      PlaylistUndoState newState, bool undo, bool redo)
{
    auto &history = m_playlistHistory[{key, actor}];
    if (undo) {
        history.redo.push_back(std::move(history.undo.back()));
        history.undo.pop_back();
    } else if (redo) {
        history.undo.push_back(std::move(history.redo.back()));
        history.redo.pop_back();
    } else {
        history.redo.clear();
        history.undo.push_back({std::move(oldState), std::move(newState)});
    }
    constexpr std::size_t historyLimit = 50;
    if (history.undo.size() > historyLimit) history.undo.erase(history.undo.begin());
    if (history.redo.size() > historyLimit) history.redo.erase(history.redo.begin());

    // Each step holds the whole playlist twice, so long playlists keep fewer
    // steps. Other playlists and clients give up theirs first.
    constexpr std::size_t rowLimit = 100'000;
    const auto stepRows = [](const PlaylistUndoEntry &step) {
        return step.before.items.size() + step.after.items.size();
    };
    std::size_t rows = 0;
    for (const auto &[owner, steps] : m_playlistHistory) {
        for (const auto &step : steps.undo) rows += stepRows(step);
        for (const auto &step : steps.redo) rows += stepRows(step);
    }
    const auto dropOldest = [&](std::vector<PlaylistUndoEntry> &steps, std::size_t keep) {
        std::size_t count = 0;
        while (rows > rowLimit && steps.size() - count > keep) rows -= stepRows(steps[count++]);
        steps.erase(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(count));
    };
    for (auto it = m_playlistHistory.begin(); rows > rowLimit && it != m_playlistHistory.end();) {
        // An undo that is still being saved has yet to take its step from the list.
        const bool saving = it->first.first != key && m_playlistEditsPending.contains(it->first.first);
        if (&it->second == &history || saving) { ++it; continue; }
        dropOldest(it->second.undo, 0);
        dropOldest(it->second.redo, 0);
        it = it->second.undo.empty() && it->second.redo.empty() ? m_playlistHistory.erase(it) : std::next(it);
    }
    dropOldest(history.redo, undo ? 1 : 0);
    dropOldest(history.undo, 1);
}

void RuntimeIpcV2::recordQueueSave(const std::string &actor, PlaylistUndoState before)
{
    const auto id = before.playlist.id;
    auto items = m_core.m_playlistDb->readItems(id);
    // Without the saved rows there is nothing to compare with later, so there is no step.
    if (!items || entryIds(before.items) == entryIds(*items)) return;
    PlaylistUndoState after{before.playlist, std::move(*items)};
    recordPlaylistStep(std::to_string(id), actor, std::move(before), std::move(after), false, false);
}

void RuntimeIpcV2::recordQueueSave(const std::string &actor, PlaylistUndoState before, const std::vector<std::string> &entries)
{
    if (entryIds(before.items) == entries) return;
    // Core keeps every entry it ever held, so a new one needs no more than its name here.
    std::unordered_map<std::string, const PlaylistItem *> known;
    for (const auto &item : before.items) known.insert_or_assign(item.occurrenceId, &item);
    PlaylistUndoState after{before.playlist, {}};
    for (const auto &entry : entries) {
        const auto *item = mapValue(known, entry, static_cast<const PlaylistItem *>(nullptr));
        after.items.push_back(item ? *item : PlaylistItem{});
        after.items.back().occurrenceId = entry;
    }
    const std::string key = before.playlist.coreId;
    recordPlaylistStep(key, actor, std::move(before), std::move(after), false, false);
}

Json RuntimeIpcV2::handlePlaylistEdit(const std::string &command, const Json &args, const std::string &actor)
{
    using namespace muzaiten::domain;
    enum class Action { Add, Remove, Reorder, Match, Comment, Resolve, Missing, Dedupe, Undo, Redo, Export };
    static const std::unordered_map<std::string, Action> actions{
        {"playlist-add-items", Action::Add},
        {"playlist-remove-items", Action::Remove},
        {"playlist-reorder-items", Action::Reorder},
        {"playlist-move-items", Action::Reorder},
        {"playlist-insert-items", Action::Add},
        {"playlist-edit-match", Action::Match},
        {"playlist-edit-comment", Action::Comment},
        {"playlist-resolve-multi-matches", Action::Resolve},
        {"playlist-remove-missing", Action::Missing},
        {"playlist-remove-duplicates", Action::Dedupe},
        {"playlist-undo", Action::Undo},
        {"playlist-redo", Action::Redo},
        {"playlist-export", Action::Export},
    };
    const auto action = mapValue(actions, command);
    const std::int64_t id = nj::getInt64(args, "id", 0);
    const std::string coreId = nj::getString(args, "core_id");
    const bool core = bool(m_core.m_selectedHistory);
    if ((core && !m_core.m_catalogueOwner) || (!core && !m_core.m_playlistDb))
        return makeError("Playlist store is unavailable");
    if (id <= 0 && (!core || coreId.empty()))
        return makeError("A playlist id is required", "invalid-request");

    const std::int64_t itemId = nj::getInt64(args, "item_id", -1);
    const std::string occurrence = nj::getString(args, "occurrence_id");
    const std::int64_t index = nj::getInt64(args, "index", -1);
    const std::string path = nj::getString(args, "path");
    const bool clear = nj::getBool(args, "clear", false);
    const Json *comment = nj::findField(args, "comment");
    const bool hasItem = nj::hasField(args, "item_id") || nj::hasField(args, "occurrence_id")
        || nj::hasField(args, "index");
    if ((action == Action::Match && (!hasItem || clear == !path.empty()))
        || (action == Action::Comment && (!comment || !comment->is_string())))
        return makeError("Supply an item and a replacement or clear flag, or a comment to edit", "invalid-request");
    if (action == Action::Comment && nj::getBool(args, "truncated", false))
        return makeError("Refusing to overwrite a comment from a truncated copy",
                         "truncated-comment");

    const bool editions = action == Action::Add
        && (nj::hasField(args, "albums") || nj::hasField(args, "album_artists"));
    const bool insert = command == "playlist-insert-items";
    const bool guarded = insert || command == "playlist-move-items";
    const std::string_view anchorKey = core ? "after_occurrence_id" : "after_item_id";
    const std::string_view otherAnchor = core ? "after_item_id" : "after_occurrence_id";
    if (nj::hasField(args, otherAnchor) || nj::hasField(args, anchorKey) != insert ||
        (guarded && (editions || hasItem || core != !coreId.empty() ||
                     nj::hasField(args, core ? "item_ids" : "occurrence_ids"))))
        return makeError("Invalid playlist edit target", "invalid-request");
    const auto current = [this, args, guarded] {
        const auto revision = static_cast<std::int64_t>(m_playlistsRevision);
        return ((!guarded && !nj::hasField(args, "expected_playlist_revision")) ||
                nj::getInt64(args, "expected_playlist_revision", -1) == revision)
            && (!nj::hasField(args, "revision") || nj::getInt64(args, "revision", -1) == revision)
            && ((!guarded && !nj::hasField(args, "store_generation")) ||
                nj::getString(args, "store_generation") == m_core.ipcStoreGeneration());
    };
    if (editions && (id <= 0 || core != !coreId.empty()))
        return makeError("Invalid playlist selection", "invalid-request");
    auto permit = std::make_shared<bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    const std::string commentText = (comment && comment->is_string()) ? nj::getStringOr(*comment) : std::string{};
    auto edit = [=, this](PlaylistUndoState before, std::optional<std::uint64_t> frontier) mutable {
        const auto &playlist = before.playlist;
        if (!*permit || !current() || ((editions || (guarded && nj::hasField(args, "id"))) && playlist.id != id)
            || ((guarded || nj::hasField(args, "playlist_basis"))
                && nj::getString(args, "playlist_basis") != playlistBasis(playlist, before.items))) {
            reply(makeError("Playlist changed", "stale-playlist"));
            return;
        }
        const std::string key = core ? playlist.coreId : std::to_string(playlist.id);
        if (action == Action::Export) {
            auto format = muzaiten::native::toLowerAscii(nj::getString(args, "format"));
            if (format.empty()) format = suffixLower(path);
            if (!path.starts_with('/') || path.contains('\0')
                || (format != "csv" && format != "m3u8")) {
                reply(makeError("Choose an absolute path and CSV or M3U8", "invalid-request"));
                return;
            }
            if (RuntimeIpcV2::pathOverlapsProfile(path, m_core.m_stores.profile())) {
                reply(makeError("Refusing to export playlist inside profile storage",
                                "invalid-request"));
                return;
            }
            struct stat lst{};
            const bool isSymLink = ::lstat(path.data(), &lst) == 0 && S_ISLNK(lst.st_mode);
            if (isSymLink || pathIsDir(path)) {
                reply(makeError("Refusing to overwrite a directory or symbolic link",
                                "invalid-request"));
                return;
            }
            const auto encoding = format == "csv" ? PlaylistExport::Format::Csv : PlaylistExport::Format::M3u8;
            std::vector<PlaylistItem> exportItems(before.items.begin(), before.items.end());
            const std::string pathStd = path;
            muzaiten::native::ThreadPool::global().submitTo(
                *m_loop, m_alive.token(),
                [pathStd, exportItems = std::move(exportItems), encoding] {
                    return PlaylistExport::write(pathStd, exportItems, encoding);
                },
                [reply](const std::string &error) {
                    reply(error.empty() ? Json{{"written", true}} : makeError(error));
                });
            return;
        }

        if (m_playlistEditsPending.contains(key)) {
            reply(makeError("Another edit to this playlist is in progress", "busy"));
            return;
        }
        const std::string occurrenceStd = occurrence;
        const auto target = std::ranges::find_if(before.items, [&](const auto &item) {
            if (!occurrenceStd.empty()) return occurrenceStd == item.occurrenceId;
            if (itemId > 0) return itemId == item.id;
            return index == item.ordinal;
        });
        if (hasItem && target == before.items.end()) {
            reply(makeError("Playlist item not found", "not-found"));
            return;
        }
        const auto targetIndex = target - before.items.begin();
        std::ptrdiff_t insertion = before.items.size();
        if (insert) {
            const Json *anchor = nj::findField(args, anchorKey);
            if (before.items.empty()) {
                if (!anchor || !anchor->is_null()) {
                    reply(makeError("Playlist anchor is unavailable", "stale-playlist"));
                    return;
                }
            } else {
                std::ptrdiff_t matches = 0;
                for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(before.items.size()); ++i) {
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
                    reply(makeError("Playlist anchor is unavailable", "stale-playlist"));
                    return;
                }
            }
        }
        std::vector<std::string> paths;
        std::vector<PlaylistTrackInput> addInputs;
        std::vector<Track> legacyAdd;
        if (action == Action::Add && !editions) {
            std::string error;
            if (!parsePlaylistAddInputs(args, addInputs, error)) {
                reply(makeError(error.empty() ? "Invalid playlist paths" : error,
                                "invalid-request"));
                return;
            }
            if (addInputs.empty()) {
                reply(makeError("No playlist tracks supplied", "invalid-request"));
                return;
            }
            if (!core) {
                if (!resolveLegacyPlaylistInputs(addInputs, /*strictLocalFiles=*/insert, legacyAdd, error)) {
                    reply(makeError(error.empty() ? "Playlist tracks are unavailable" : error,
                                    insert ? "not-found" : std::string{}));
                    return;
                }
            }
        } else if (action == Action::Match && !clear) {
            paths.push_back(path);
        } else if (action == Action::Resolve) {
            for (const auto &item : before.items)
                if (item.status == PlaylistItemStatus::MultiMatch && !item.candidatePaths.empty())
                    paths.push_back(item.candidatePaths.front());
        }

        m_playlistEditsPending.insert(key);
        auto finish = [this, key, reply](const Json &response) {
            m_playlistEditsPending.erase(key);
            reply(response);
        };
        auto apply = [=, this, before = std::move(before)](const std::vector<Track> &tracks,
                                                           std::optional<std::uint64_t> effectiveFrontier) mutable {
            frontier = effectiveFrontier;
            if (!*permit || !current()) {
                finish(makeError("Playlist changed", "stale-playlist"));
                return;
            }
            const auto &pl = before.playlist;
            const auto nativeId = pl.coreId;
            const auto legacyId = pl.id;
            std::unordered_map<std::string, Track> found;
            if (action == Action::Match || action == Action::Resolve) {
                for (const auto &track : tracks)
                    if (!track.path.empty()) found.insert_or_assign(track.path, track);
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
                for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(a.items.size()); ++i) {
                    const auto &x = a.items.at(i);
                    const auto &y = b.items.at(i);
                    if (x.id != y.id || x.occurrenceId != y.occurrenceId || x.comment != y.comment || !sameMatch(x, y))
                        return false;
                }
                return true;
            };
            std::optional<PlaylistCommand> operation;
            if (undo || redo) {
                const auto history = m_playlistHistory.find({key, actor});
                if (history == m_playlistHistory.cend() || (undo ? history->second.undo : history->second.redo).empty()) {
                    finish(makeError(undo ? "Nothing to undo" : "Nothing to redo", "empty-history"));
                    return;
                }
                const auto &entry = (undo ? history->second.undo : history->second.redo).back();
                const auto &expected = undo ? entry.after : entry.before;
                const auto &desired = undo ? entry.before : entry.after;
                const bool coreStructural = core && order(entry.before) != order(entry.after);
                // An entry that this step takes away must still have the note it had then.
                const auto noted = [&] {
                    std::unordered_map<std::string, std::string> notes;
                    for (const auto &item : expected.items) notes.insert_or_assign(item.occurrenceId, item.comment);
                    for (const auto &item : desired.items) notes.erase(item.occurrenceId);
                    return std::ranges::any_of(before.items, [&](const auto &item) {
                        const auto note = notes.find(item.occurrenceId);
                        return note != notes.end() && note->second != item.comment;
                    });
                };
                if (coreStructural ? order(before) != order(expected) || noted() : !sameItems(before, expected)) {
                    finish(makeError("Playlist changed since this edit", "stale-playlist"));
                    return;
                }
                after = desired;
                if (coreStructural) operation = PlaylistCommand{RestorePlaylistOccurrences{nativeId, order(after)}};
            } else if (action == Action::Add) {
                AppendPlaylistOccurrences append{nativeId, {}};
                const auto &added = tracks;
                if (added.empty()) {
                    finish(makeError("No valid library tracks found for supplied paths"));
                    return;
                }
                if (core && insert) append.afterOccurrence = nj::getString(args, anchorKey);
                after.items.reserve(before.items.size() + added.size());
                for (const auto &track : added) {
                    auto item = playlistItemFromTrack(track);
                    if (core) append.occurrences.push_back(LocalCatalogue::playlistInput(item));
                    after.items.push_back(std::move(item));
                }
                if (insertion < static_cast<std::ptrdiff_t>(before.items.size()))
                    std::rotate(after.items.begin() + insertion, after.items.begin() + before.items.size(), after.items.end());
                if (core) operation = PlaylistCommand{std::move(append)};
                response["added"] = static_cast<int>(added.size());
            } else if (action == Action::Match) {
                if (!clear && !found.contains(path)) {
                    finish(makeError("Replacement track is unavailable", "not-found"));
                    return;
                }
                assignPlaylistMatch(after.items[targetIndex], mapValue(found, path),
                    clear ? PlaylistItemStatus::Pending : PlaylistItemStatus::Matched);
                response["updated"] = 1;
            } else if (action == Action::Comment) {
                if (hasItem) after.items[targetIndex].comment = commentText;
                else after.playlist.comment = commentText;
                response["updated"] = 1;
            } else if (action == Action::Resolve) {
                int resolved = 0;
                for (auto &item : after.items) {
                    const std::string firstCand = item.candidatePaths.empty()
                        ? std::string{} : item.candidatePaths.front();
                    const auto chosen = found.find(firstCand);
                    if (item.status == PlaylistItemStatus::MultiMatch && chosen != found.cend()) {
                        assignPlaylistMatch(item, chosen->second, PlaylistItemStatus::Approximate);
                        ++resolved;
                    }
                }
                response["resolved"] = resolved;
            } else {
                const Json requested = nj::getArrayOrEmpty(args, core ? "occurrence_ids" : "item_ids");
                const auto identity = [&](const PlaylistItem &item) {
                    return core ? item.occurrenceId : std::to_string(item.id);
                };
                std::unordered_map<std::string, PlaylistItem> byId;
                for (const auto &item : before.items) byId.insert_or_assign(identity(item), item);
                std::unordered_set<std::string> selected;
                std::vector<PlaylistItem> reordered;
                if (action == Action::Reorder || action == Action::Remove) {
                    for (const auto &value : requested) {
                        const auto itemKey = core ? nj::getStringOr(value) : std::to_string(nj::getInt64Or(value));
                        if (selected.contains(itemKey) || !byId.contains(itemKey)) {
                            finish(makeError("Invalid playlist item order or selection", "invalid-request"));
                            return;
                        }
                        selected.insert(itemKey);
                        if (action == Action::Reorder) reordered.push_back(mapValue(byId, itemKey));
                    }
                    if (selected.empty() || (action == Action::Reorder && selected.size() != before.items.size())) {
                        finish(makeError("Supply a valid playlist item selection or full order", "invalid-request"));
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
                    std::erase_if(after.items, [&](const auto &item) {
                        bool remove = false;
                        if (action == Action::Remove) {
                            remove = selected.contains(identity(item));
                        } else if (action == Action::Missing) {
                            remove = item.status == PlaylistItemStatus::Missing;
                        } else {
                            // A song goes only when it is certainly there already. Titles and file
                            // names repeat between albums, and an approximate match is a guess.
                            std::string song;
                            if (item.status != PlaylistItemStatus::Approximate) {
                                if (!item.recordingId.empty()) song = "rec:" + item.recordingId;
                                else if (!item.trackPath.empty()) song = "path:" + item.trackPath;
                            }
                            remove = !song.empty() && !seen.insert(song).second;
                        }
                        if (remove) removed.push_back(item.occurrenceId);
                        return remove;
                    });
                    response["removed"] = static_cast<std::int64_t>(removed.size());
                    if (core && !removed.empty()) operation = PlaylistCommand{RemovePlaylistOccurrences{nativeId, std::move(removed)}};
                }
            }
            if (sameItems(before, after)) {
                finish(response);
                return;
            }

            auto record = [this, key, actor, undo, redo](PlaylistUndoState oldState, PlaylistUndoState newState) {
                recordPlaylistStep(key, actor, std::move(oldState), std::move(newState), undo, redo);
            };
            if (undo || redo) response[undo ? "undone" : "redone"] = true;
            if (core) {
                if (!operation && before.playlist.comment != after.playlist.comment) {
                    operation = PlaylistCommand{UpdatePlaylist{nativeId, {}, after.playlist.comment, false}};
                }
                if (!operation) {
                    UpdatePlaylistOccurrences updates{nativeId, {}};
                    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(before.items.size()); ++i) {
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
                    m_alive.token(), CoreCommand{mintUuidString(),
                        std::move(*operation), frontier},
                    [=, this, before = std::move(before), after = std::move(after)](CoreResult<CoreCommandOutcome> outcome) mutable {
                        if (!outcome) {
                            finish(makeError(outcome.error().detail));
                            return;
                        }
                        if (action == Action::Add) {
                            Json ids = Json::array();
                            std::ptrdiff_t row = insertion;
                            for (const auto &value : outcome->occurrenceIds) {
                                if (row < static_cast<std::ptrdiff_t>(after.items.size())) after.items[row++].occurrenceId = value;
                                ids.push_back(value);
                            }
                            response["occurrence_ids"] = std::move(ids);
                        }
                        record(std::move(before), std::move(after));
                        notifyPlaylistsChanged();
                        finish(response);
                    });
                if (!sent) finish(makeError(sent.error().detail));
                return;
            }

            auto &db = *m_core.m_playlistDb;
            if (!db.beginBatch()) {
                finish(makeError(db.lastError()));
                return;
            }
            const auto currentDbItems = db.items(legacyId);
            if (!sameItems(before, {db.playlist(legacyId), std::vector<PlaylistItem>(currentDbItems.begin(), currentDbItems.end())})) {
                db.rollbackBatch();
                finish(makeError("Playlist changed during the edit", "stale-playlist"));
                return;
            }
            std::unordered_map<std::int64_t, PlaylistItem> oldItems;
            for (const auto &item : before.items) oldItems.insert_or_assign(item.id, item);
            bool ok = true;
            std::vector<std::int64_t> desired;
            Json added = Json::array();
            for (auto &item : after.items) {
                const auto old = oldItems.find(item.id);
                if (old == oldItems.cend()) {
                    const auto rows = db.appendItemsWithRows(legacyId, {item}, item.id > 0);
                    if (rows.empty()) { ok = false; break; }
                    item = rows.front();
                    added.push_back(item.id);
                } else {
                    if ((!sameMatch(item, old->second) || item.comment != old->second.comment) && !db.updateItem(item)) {
                        ok = false;
                        break;
                    }
                    oldItems.erase(item.id);
                }
                desired.push_back(item.id);
            }
            // Each removal renumbers every row after it. The rows to remove go to the
            // end first and leave from there, so nothing is renumbered.
            const auto kept = desired.size();
            for (const auto &[oldId, _] : std::as_const(oldItems)) desired.push_back(oldId);
            if (ok) ok = db.reorderItems(legacyId, desired);
            for (auto last = desired.size(); ok && last > kept; --last) ok = db.removeItem(desired[last - 1]);
            if (ok && before.playlist.comment != after.playlist.comment)
                ok = db.setPlaylistComment(legacyId, after.playlist.comment);
            if (ok) ok = db.commitBatch();
            if (!ok) {
                const auto error = db.lastError();
                db.rollbackBatch();
                finish(makeError(error.empty() ? "Playlist edit failed" : error));
                return;
            }
            if (action == Action::Add) response["item_ids"] = std::move(added);
            record(std::move(before), std::move(after));
            notifyPlaylistsChanged();
            finish(response);
        };

        if (editions) {
            readPlaylistAlbums(args, false, [apply = std::move(apply), finish, permit, frontier]
                (const std::vector<Track> &tracks, auto readFrontier) mutable {
                if (!*permit || frontier != readFrontier) {
                    finish(makeError("Playlist changed", "stale-playlist"));
                    return;
                }
                apply(tracks, frontier);
            }, finish);
        } else if (core && action == Action::Add && !addInputs.empty()) {
            resolveCorePlaylistInputs(
                std::move(addInputs),
                [apply = std::move(apply), frontier](std::vector<Track> tracks, std::optional<std::uint64_t>, bool admittedExtension) mutable {
                    apply(tracks, admittedExtension ? std::nullopt : frontier);
                },
                finish);
        } else if (core && !paths.empty()) {
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            const auto lookup = action == Action::Add ? LibraryReader::PlaylistLookup::Occurrences
                                                      : LibraryReader::PlaylistLookup::Candidates;
            ensureLibraryReader()->localPlaylistFiles(ctx->token(), 1, paths, lookup,
                [ctx, finish, frontier, apply = std::move(apply)](auto result, auto) mutable {
                    if (!result.ok() || !result.value) finish(makeError(result.error.message));
                    else apply(*result.value, frontier);
                });
        } else {
            if (!paths.empty() && m_core.m_database) {
                const auto v = m_core.m_database->tracksForPaths(paths);
                legacyAdd = std::vector<Track>(v.begin(), v.end());
            }
            apply(legacyAdd, frontier);
        }
    };

    if (core) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(ctx->token(), 1, coreId.empty() ? std::nullopt : std::optional(coreId), true,
            [ctx, coreId, id, reply, edit = std::move(edit)](Async::Result<LibraryReader::PlaylistSnapshot> result) mutable {
                if (!result.ok() || !result.value) {
                    reply(makeError(result.error.message));
                    return;
                }
                const std::string coreIdStd = coreId;
                const auto &playlists = result.value->playlists;
                const auto found = std::ranges::find_if(playlists, [&](const Playlist &item) {
                    return coreIdStd.empty() ? item.id == id : item.coreId == coreIdStd;
                });
                if (found == playlists.end()) {
                    reply(makeError("Playlist not found", "not-found"));
                    return;
                }
                edit({*found, mapValue(result.value->items, found->id)}, result.value->frontier);
            });
    } else {
        const auto playlist = m_core.m_playlistDb->playlist(id);
        if (playlist.id <= 0) reply(makeError("Playlist not found", "not-found"));
        else {
            const auto dbItems = m_core.m_playlistDb->items(id);
            edit({playlist, std::vector<PlaylistItem>(dbItems.begin(), dbItems.end())}, std::nullopt);
        }
    }
    return Json::object();
}

Json RuntimeIpcV2::handlePlaylistPlayOrEnqueue(const Json &args, bool play, const std::string &effectiveActor)
{
    const std::int64_t id = nj::getInt64(args, "id", 0);
    const std::string coreId = nj::getString(args, "core_id");
    const bool activateRow = play && nj::hasField(args, "index");
    const int ordinal = nj::getInt(args, "index", -1);
    if (activateRow && ordinal < 0) {
        return makeError("Invalid playlist row", "invalid-request");
    }
    const bool playNext = nj::getBool(args, "play_next", false);
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (const Json *placementVal = nj::findField(args, "placement")) {
        if (!placementVal->is_string()) {
            return makeError("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
        }
        const auto parsed = AppCore::parsePlayIntent(nj::getStringOr(*placementVal));
        if (!parsed) {
            return makeError("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
        }
        playIntent = *parsed;
    }
    if (id <= 0 && coreId.empty()) {
        return makeError("Playlist command requires \"id\" or \"core_id\"", "invalid-request");
    }

    auto applyTracks = [this, play, activateRow, playNext, playIntent, effectiveActor](
                           const Playlist &pl, std::vector<Track> tracks, int startIndex,
                           const std::vector<std::string> &entries) -> Json {
        if (activateRow && startIndex < 0) {
            return makeError("This playlist item is missing or unresolved",
                             "unplayable-playlist-item");
        }
        if (tracks.empty()) {
            return makeError("Playlist has no playable tracks", "empty-playlist");
        }
        m_core.hydrateExtensionTracks(tracks);
        if (play) {
            const auto placement = m_core.resolvePlayPlacement(
                AppCore::PlayItemClass::Collection, playIntent, /*singleTrack=*/false);
            if (placement == AppCore::QueuePlacement::Replace) {
                const auto links = projectPlaylistRows(tracks);
                Json receipt = m_core.submitQueueTracks(
                    tracks, AppCore::QueuePlacement::Replace, true, activateRow ? startIndex : 0, effectiveActor);
                if (!nj::hasField(receipt, "error") && m_core.m_queueSession != nullptr) {
                    m_core.m_queueSession->setQueueIdentity(
                        mintUuidString(),
                        "playlist", pl.id, pl.name, pl.coreId);
                    m_core.m_queueSession->setPlaylistLinks(links);
                    m_core.m_queueSession->setPlaylistLeftOut(
                        entriesNotQueued(entries, links, m_core.m_player ? m_core.m_player->queue() : tracks));
                    m_core.m_queueSession->setBasePlaylistTracks(
                        m_core.m_player != nullptr
                            ? std::vector<Track>(m_core.m_player->queue().begin(), m_core.m_player->queue().end())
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

    auto appendPlayable = [ordinal, play](const PlaylistItem &item, Track track, std::vector<Track> &tracks, int &startIndex) {
        if (track.path.empty() || !playableStatus(item)) return;
        if (item.ordinal == ordinal) startIndex = static_cast<int>(tracks.size());
        if (play) track.queueOccurrenceId = item.occurrenceId.empty() ? std::to_string(item.id) : item.occurrenceId;
        tracks.push_back(std::move(track));
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        const std::optional<std::string> targetCore = coreId.empty() ? std::nullopt : std::optional<std::string>(coreId);
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->corePlaylists(
            ctx->token(), 1, targetCore, /*includeItems=*/true,
            [ctx, id, coreId, appendPlayable, applyTracks = std::move(applyTracks), reply = std::move(reply)](
                Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.empty() ? "Playlist read failed" : res.error.message));
                    return;
                }
                const std::string coreIdStd = coreId;
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    const bool matchesTarget = !coreIdStd.empty()
                        ? (pl.coreId == coreIdStd)
                        : (id > 0 && pl.id == id);
                    if (matchesTarget) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError("Playlist not found", "not-found"));
                    return;
                }
                std::vector<Track> tracks;
                int startIndex = -1;
                const auto items = mapValue(res.value->items, found->id);
                for (const PlaylistItem &it : items) {
                    appendPlayable(it, mapValue(res.value->tracks, it.occurrenceId), tracks, startIndex);
                }
                reply(applyTracks(*found, std::move(tracks), startIndex, entryIds(items)));
            });
        return Json::object();
    }

    if (m_core.m_playlistDb == nullptr) return makeError("Playlist store is unavailable");
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) return makeError("Playlist not found", "not-found");
    const std::vector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    std::vector<std::string> paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const std::vector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : std::vector<Track>{};
    std::vector<Track> playable;
    int startIndex = -1;
    for (std::size_t i = 0; i < items.size(); ++i) {
        Track t = (i < resolved.size() && !resolved.at(i).path.empty()) ? resolved.at(i) : Track{};
        const std::string pathQ = paths.at(i);
        if (t.path.empty() && isExtensionMedia(paths.at(i))) {
            t.path = items.at(i).trackPath;
            t.title = items.at(i).titleSnapshot;
            t.artistName = items.at(i).artistSnapshot;
            t.albumTitle = items.at(i).albumSnapshot;
            t.durationMs = items.at(i).durationMs;
        } else if (t.path.empty() && pathExists(pathQ)) {
            t.path = paths.at(i);
            t.title = completeBaseName(pathQ);
        }
        appendPlayable(items.at(i), std::move(t), playable, startIndex);
    }
    return applyTracks(pl, std::move(playable), startIndex, entryIds(items));
}

Json RuntimeIpcV2::handlePlaylistImportFile(const Json &args)
{
    const std::string path = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    const std::string text = nj::getString(args, "text");
    const std::string url = muzaiten::native::trimUnicode(nj::getString(args, "url"));
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    const std::string token = nj::getString(args, "preview_token");
    const bool dryRun = nj::getBool(args, "dry_run", false);
    const bool exactOnly = nj::getBool(args, "exact_only", false);
    const Json *overridesValue = nj::findField(args, "overrides");
    if (overridesValue && (!overridesValue->is_array() || dryRun))
        return makeError("Overrides require an import commit", "invalid-request");
    const Json overrides = (overridesValue && overridesValue->is_array()) ? *overridesValue : Json::array();
    if (token.empty()
        && (int(!path.empty()) + int(!muzaiten::native::trimUnicode(text).empty()) + int(!url.empty())) != 1)
        return makeError("Supply one playlist file, pasted tracklist, or URL", "invalid-request");
    if (token.empty() && !path.empty() && !pathIsFile(path))
        return makeError("Playlist file does not exist", "not-found");
    constexpr std::int64_t maxInputBytes = 8 * 1024 * 1024;
    if (text.size() > maxInputBytes || (!path.empty() && pathFileSize(path) > maxInputBytes))
        return makeError("Playlist input is too large", "invalid-request");
    if (!url.empty() && !YouTubePlaylistFetcher::looksLikePlaylistUrl(url))
        return makeError("Enter a YouTube or YouTube Music playlist URL", "invalid-request");

    const std::uint64_t requester = m_core.m_ipc ? m_core.m_ipc->requester() : 0;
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
        return makeError("Deferred IPC reply is unavailable");
    }
    if (!token.empty()) {
        auto found = m_playlistImportPreviews.find(requester);
        if (dryRun || found == m_playlistImportPreviews.end() || found->second.token != token) {
            reply(makeError("Preview expired. Preview the playlist again.", "stale-preview"));
        } else {
            auto preview = std::move(found->second);
            m_playlistImportPreviews.erase(requester);
            commitPlaylistImport(std::move(preview), overrides, std::move(reply));
        }
        return Json::object();
    }

    struct WorkResult {
        PlaylistImportPreview preview;
        std::string error;
    };
    const std::string filePath = path.empty() ? std::string{} : absoluteFilePath(path);
    auto start = [this, requester, disconnected, cancelHook, reply, filePath, text, name, exactOnly, dryRun, overrides](
                     std::vector<PlaylistImport::ImportEntry> fetched, std::string fetchedName) {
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
                std::string sourceName = fetchedName;
                auto entries = std::move(fetched);
                const std::string ext = suffixLower(filePath);
                if (!muzaiten::native::trimUnicode(text).empty()) {
                    entries = PlaylistImport::parse(text, PlaylistImport::Format::Auto, &header);
                } else if (ext == "pls") {
                    entries = parsePlsFile(filePath, &result.error);
                } else if (ext == "xspf") {
                    entries = parseXspfFile(filePath, &sourceName, &result.error);
                } else if (!filePath.empty()) {
                    std::string parseErr;
                    entries = PlaylistImport::parseFile(filePath, &parseErr, &header);
                    if (!parseErr.empty()) result.error = parseErr;
                }
                if (!result.error.empty()) return result;
                if (entries.empty()) {
                    result.error = "No playlist entries found";
                    return result;
                }
                if (entries.size() > 10000) {
                    result.error = "Too many playlist entries";
                    return result;
                }

                out.name = name.empty() ? muzaiten::native::trimUnicode(header.name) : name;
                if (out.name.empty()) out.name = sourceName;
                if (out.name.empty()) out.name = completeBaseName(filePath);
                if (out.name.empty()) out.name = "Imported Playlist";
                out.comment = header.comment;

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

                std::unordered_map<std::string, Search::SearchRecord> byPath;
                for (const auto &record : index.records()) {
                    if (record.path.empty()) continue;
                    const std::string recPathQ = record.path;
                    byPath.insert_or_assign(recPathQ, record);
                    const auto canonical = canonicalFilePath(recPathQ);
                    if (!canonical.empty()) byPath.insert_or_assign(canonical, record);
                }
                const std::string base = filePath.empty() ? std::string{} : absoluteParentDir(filePath);
                for (auto &entry : entries) {
                    if (!entry.directPath.empty() && (!filePath.empty() || entry.directPath.starts_with('/')))
                        entry.directPath = resolvePlaylistEntryPath(entry.directPath, base);
                    auto outcome = PlaylistMatcher::match(index, entry, exactOnly);
                    if (outcome.decision != PlaylistMatcher::Decision::Matched
                        && outcome.decision != PlaylistMatcher::Decision::Approximate && !entry.directPath.empty()) {
                        const std::string directQ = entry.directPath;
                        auto it = byPath.find(cleanPath(directQ));
                        if (it == byPath.cend()) it = byPath.find(canonicalFilePath(directQ));
                        if (it != byPath.cend())
                            outcome = PlaylistMatcher::Outcome{PlaylistMatcher::Decision::Matched, it->second, {}, outcome.queryUsed, 100};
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
                        ? completeBaseName(entry.directPath)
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
                        {"status", playlistItemStatusName(item.status)},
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
                if (!result.ok() || !result.value || !result.value->error.empty()) {
                    const std::string error = result.value
                        ? result.value->error
                        : result.error.message;
                    reply(makeError(error.empty() ? "Playlist import failed" : error));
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
                    {"preview_token", preview.token},
                    {"name", preview.name},
                    {"matched_count", static_cast<std::int64_t>(matched)},
                    {"imported_count", static_cast<std::int64_t>(matched)},
                    {"unmatched_count", static_cast<std::int64_t>(preview.items.size() - matched)},
                    {"total_entries", static_cast<std::int64_t>(preview.items.size())},
                    {"entries", preview.rows},
                    {"message", std::format("Matched {} of {} tracks. All entries can be imported.", matched, preview.items.size())},
                };
                if (m_core.m_ipc && m_core.m_ipc->isRequesterConnected(requester)) {
                    m_playlistImportPreviews.insert_or_assign(requester, std::move(preview));
                }
                reply(response);
            });
    };
    if (url.empty()) {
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
                start(std::move(entries), title);
            });
        fetcher->error.connect(alive, [holder, loop, reply](const std::string &message) {
            auto owned = std::exchange(*holder, nullptr);
            loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
            reply(makeError(message));
        });
        fetcher->fetch(url);
    }
    return Json::object();
}

void RuntimeIpcV2::commitPlaylistImport(PlaylistImportPreview preview, const Json &overrides, IpcServer::Reply reply)
{
    std::unordered_set<std::ptrdiff_t> overridden;
    for (const auto &spec : overrides) {
        const std::int64_t index = nj::getInt64(spec, "index", -1);
        const std::string action = nj::getString(spec, "action");
        const std::string path = nj::getString(spec, "path");
        if (index < 0 || index >= static_cast<std::int64_t>(preview.items.size()) || overridden.contains(index)
            || (action != "keep" && action != "clear" && action != "select")
            || (action == "select" && path.empty())) {
            reply(makeError("Invalid candidate override", "invalid-request"));
            return;
        }
        overridden.insert(index);
        auto &item = preview.items[index];
        if (action != "keep" && item.comment.empty()) item.comment = item.sourceText;
        if (action == "select") {
            item.trackPath = path;
            item.status = PlaylistItemStatus::Matched;
        } else if (action == "clear") {
            const Json &row = preview.rows.at(static_cast<std::size_t>(index));
            item.trackPath.clear();
            item.titleSnapshot = nj::getString(row, "title");
            item.artistSnapshot = nj::getString(row, "artist");
            item.albumSnapshot = nj::getString(row, "album");
            item.durationMs = nj::getInt64(row, "duration_ms", 0);
            item.status = PlaylistItemStatus::Pending;
        }
    }

    std::vector<std::string> paths;
    std::unordered_set<std::string> externalIds;
    auto &items = preview.items;
    std::erase_if(items, [&](const PlaylistItem &item) {
        if (!item.externalId.empty() && externalIds.contains(item.externalId)) return true;
        if (!item.externalId.empty()) externalIds.insert(item.externalId);
        if (!item.trackPath.empty()) paths.push_back(item.trackPath);
        return false;
    });

    const bool selected = bool(m_core.m_selectedHistory);
    auto finish = [this, preview = std::move(preview), paths, selected, reply](const std::vector<Track> &tracks) mutable {
        std::unordered_map<std::string, Track> byPath;
        for (const auto &track : tracks)
            if (!track.path.empty()) byPath.insert_or_assign(track.path, track);
        for (auto &item : preview.items) {
            if (item.trackPath.empty()) continue;
            if (const auto track = byPath.find(item.trackPath); track != byPath.end()) {
                assignPlaylistMatch(item, track->second, item.status);
            } else {
                reply(makeError("A playlist match changed. Preview the playlist again.", "stale-preview"));
                return;
            }
        }

        Json response{
            {"dry_run", false},
            {"exact_only", preview.exactOnly},
            {"name", preview.name},
            {"is_core", selected},
            {"matched_count", paths.size()},
            {"imported_count", preview.items.size()},
            {"unmatched_count", preview.items.size() - paths.size()},
            {"total_entries", static_cast<std::ptrdiff_t>(preview.rows.size())},
            {"entries", preview.rows},
            {"message", std::format("Imported {} tracks into \"{}\" ({} unresolved).", preview.items.size(), preview.name, preview.items.size() - paths.size())},
        };
        if (selected) {
            using namespace muzaiten::domain;
            if (!m_core.m_catalogueOwner) {
                reply(makeError("Core playlist store is unavailable"));
                return;
            }
            CreatePlaylist command;
            command.name = preview.name;
            command.description = preview.comment;
            for (const auto &item : preview.items)
                command.occurrences.push_back(reviewedPlaylistInput(item));
            const auto sent = m_core.m_catalogueOwner->submit(
                m_alive.token(), CoreCommand{mintUuidString(),
                    PlaylistCommand{std::move(command)}, {}},
                [this, response, reply](CoreResult<CoreCommandOutcome> outcome) mutable {
                    if (!outcome) {
                        reply(makeError(outcome.error().detail));
                        return;
                    }
                    response["playlist_id"] = 0;
                    response["core_id"] = outcome->playlistId.value_or("");
                    notifyPlaylistsChanged();
                    reply(response);
                });
            if (!sent) reply(makeError(sent.error().detail));
            return;
        }

        auto *db = m_core.m_playlistDb.get();
        if (!db || !db->beginBatch()) {
            reply(makeError(db ? db->lastError() : "Playlist store is unavailable"));
            return;
        }
        const std::int64_t id = db->createPlaylist(preview.name, preview.comment);
        std::vector<PlaylistItem> dbItems(preview.items.begin(), preview.items.end());
        if (id <= 0 || db->appendItems(id, dbItems).size() != dbItems.size() || !db->commitBatch()) {
            const std::string error = db->lastError();
            db->rollbackBatch();
            reply(makeError(error));
            return;
        }
        response["playlist_id"] = id;
        notifyPlaylistsChanged();
        reply(response);
    };
    if (selected && !paths.empty()) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->localPlaylistCandidates(ctx->token(), 1, paths,
            [ctx, finish = std::move(finish), reply](Async::Result<std::vector<Track>> result) mutable {
                if (!result.ok() || !result.value) {
                    reply(makeError(result.error.message));
                    return;
                }
                finish(*result.value);
            });
    } else {
        std::vector<Track> resolved;
        if (m_core.m_database && !paths.empty()) {
            const auto v = m_core.m_database->tracksForPaths(paths);
            resolved = std::vector<Track>(v.begin(), v.end());
        }
        finish(resolved);
    }
}

