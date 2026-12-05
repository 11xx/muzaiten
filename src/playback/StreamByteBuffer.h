#pragma once

#include <QByteArray>
#include <QtGlobal>

#include <deque>

// Bounded, dynamically allocated contiguous byte window [windowStart, windowEnd)
// with an independent read cursor for in-buffer forward and backward seeks.
class StreamByteBuffer {
public:
    explicit StreamByteBuffer(qint64 capacityBytes = 16 * 1024 * 1024);

    qint64 capacityBytes() const { return m_capacityBytes; }
    void setCapacityBytes(qint64 capacityBytes);

    qint64 windowStart() const { return m_windowStart; }
    qint64 windowEnd() const { return m_windowEnd; }
    qint64 readOffset() const { return m_readOffset; }
    qint64 storedBytes() const { return m_windowEnd - m_windowStart; }
    qint64 bufferedAheadBytes() const { return m_windowEnd - m_readOffset; }
    qint64 retainedBehindBytes() const { return m_readOffset - m_windowStart; }
    bool eof() const { return m_eof; }
    void setEof(bool eof) { m_eof = eof; }

    // Appends up to the available capacity, evicting already-read bytes behind
    // readOffset when necessary. Returns the number of bytes accepted.
    qint64 append(const char *data, qint64 size);
    qint64 append(const QByteArray &data) { return append(data.constData(), data.size()); }

    // Reads up to maxBytes starting at readOffset and advances readOffset.
    // Writes the starting byte offset of the returned slice to *outOffset if set.
    QByteArray read(qint64 maxBytes, qint64 *outOffset = nullptr);

    bool canSeekWithinBuffer(qint64 offset) const;
    bool seekWithinBuffer(qint64 offset);
    void advanceReadToEnd() { m_readOffset = m_windowEnd; }

    void resetAtOffset(qint64 offset);
    // Drops bytes strictly before targetOffset (clamped to windowEnd) and moves
    // readOffset forward, freeing full capacity during sequential forward skips.
    void discardUpTo(qint64 targetOffset);

    // Seeds or snapshots opening bytes from offset 0 for reuse by opening caches.
    qint64 seedOpening(const QByteArray &opening);
    QByteArray snapshotOpening(qint64 maxBytes) const;

private:
    struct Chunk {
        qint64 offset = 0;
        QByteArray data;
    };

    void evictBehindReadOffset(qint64 bytesNeeded);

    qint64 m_capacityBytes = 16 * 1024 * 1024;
    qint64 m_windowStart = 0;
    qint64 m_windowEnd = 0;
    qint64 m_readOffset = 0;
    bool m_eof = false;
    std::deque<Chunk> m_chunks;
};
