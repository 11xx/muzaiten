#pragma once

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

namespace FilePublish {

enum class Outcome {
    Published,
    Exists,
    Failed,
};

// Publishes bytes as one complete file at path.
//
// Without replacement, the bytes are written and synced to a sibling temporary
// file, which is then hard-linked to path. link(2) fails with EEXIST when any
// entry, including a symlink or a directory, already occupies path, so a
// destination that appears after the caller's precheck is reported as Exists
// and is left untouched. Every outcome attempts to remove the temporary file.
// Filesystems without hard links (FAT, exFAT, many network mounts) create the
// destination exclusively instead. That path never replaces an entry, but the
// destination is visible while it is being written. A failed write or sync
// reports Failed and leaves the entry in place, because the name may have been
// taken over by another process; the destination is never unlinked.
//
// With replacement, the destination is swapped atomically via a synced sibling
// temporary file and rename(2), and an existing file keeps its permissions.
// A new file gets the same permissions as in the exclusive path: 0666 before
// the umask.
Outcome publish(std::string_view path, std::span<const std::uint8_t> bytes, bool replace);
Outcome publish(const QString &path, const QByteArray &bytes, bool replace);

// Test seams that production code never installs. The hook runs once the
// complete content is written and before the destination is published. The
// link function stands in for link(2) to exercise the no-hard-link fallback.
// The sync function stands in for fsync(2) on the fallback's destination file.
void setBeforePublishHookForTesting(std::function<void()> hook);
void setLinkFunctionForTesting(int (*linkFunction)(const char *, const char *));
void setFallbackSyncForTesting(std::function<int(int)> syncFunction);

} // namespace FilePublish
