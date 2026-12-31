#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Starts a program in its own session with no terminal attached.
bool startDetachedNullIo(const std::string &executable, const std::vector<std::string> &arguments, std::int64_t &outPid);

// Plays songs, folders and M3U playlists, starting the player when none runs.
int runOpen(std::vector<std::string> arguments, bool json);
