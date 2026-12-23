#pragma once

#include "core/Playlist.h"

#include <string>
#include <vector>

namespace PlaylistExport {

enum class Format { M3u8, Csv };

// Returns an empty string once the destination has been committed.
std::string write(const std::string &path, const std::vector<PlaylistItem> &items, Format format);

} // namespace PlaylistExport
