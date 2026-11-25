#pragma once

#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {
class Database;
musicdata::Value portableBundleSection(musicdata::Value header, bool retired);
enum class PortableOrderOutcome { Unchanged, Current, Proposal };
PortableOrderOutcome admitPortableOrder(const Database &db, const Database &stage,
    musicdata::Carrier carrier, musicdata::Value &header, std::int64_t start,
    musicdata::ByteView segment, musicdata::ByteView digest, const std::function<bool()> &cancelled,
    bool restoreQueue = false, bool ownRestore = false);
bool sourcesPreservePrefix(const musicdata::Value *existing, const musicdata::Value *incoming);
void remapPlaylistHistoryPlaces(musicdata::RecordKind kind, musicdata::Value &body,
    const std::vector<std::size_t> &positions);
void restoreArchivedOrderRow(const Database &db, std::string_view playlist, musicdata::RecordKind kind,
    std::int64_t sequence, musicdata::ByteView bytes);
musicdata::Bytes queueFingerprint(const QueueCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writeQueue(const Database &db, const QueueCommand &command, const std::function<bool()> &cancelled);
void projectReplayedQueueAppend(const Database &db, CoreCommandOutcome &outcome);
std::vector<CoreQueueDocument> readQueues(const Database &db, std::string_view role, std::string_view key);

musicdata::Bytes playlistFingerprint(const PlaylistCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writePlaylist(const Database &db, const PlaylistCommand &command, const std::function<bool()> &cancelled);
}
