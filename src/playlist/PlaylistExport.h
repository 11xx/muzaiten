#pragma once

#include "core/Playlist.h"

namespace PlaylistExport {

enum class Format { M3u8, Csv };

// Returns an empty string once the destination has been committed.
QString write(const QString &path, const QVector<PlaylistItem> &items, Format format);

}
