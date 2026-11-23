#pragma once

#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {
class Database;
musicdata::Bytes queueFingerprint(const QueueCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writeQueue(const Database &db, const QueueCommand &command, const std::function<bool()> &cancelled);
void projectReplayedQueueAppend(const Database &db, CoreCommandOutcome &outcome);
std::vector<CoreQueueDocument> readQueues(const Database &db, std::string_view role, std::string_view key);

musicdata::Bytes playlistFingerprint(const PlaylistCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writePlaylist(const Database &db, const PlaylistCommand &command, const std::function<bool()> &cancelled);
}
