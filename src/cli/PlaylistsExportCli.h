#pragma once

#include <string>
#include <vector>

// Writes every playlist as an M3U8 file that still works when it moves with the music.
int runPlaylistsExport(std::vector<std::string> arguments, bool json);
