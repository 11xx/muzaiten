#pragma once

#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {
class Database;

musicdata::Bytes playlistFingerprint(const PlaylistCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writePlaylist(const Database &db, const PlaylistCommand &command, const std::function<bool()> &cancelled);
}
