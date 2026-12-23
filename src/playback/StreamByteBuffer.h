#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>

// Bounded, dynamically allocated contiguous byte window [windowStart, windowEnd)
// with an independent read cursor for in-buffer forward and backward seeks.
class StreamByteBuffer {
public:
    explicit StreamByteBuffer(std::int64_t capacityBytes = 16 * 1024 * 1024);

    std::int64_t capacityBytes() const { return m_capacityBytes; }
    void setCapacityBytes(std::int64_t capacityBytes);

    std::int64_t windowStart() const { return m_windowStart; }
    std::int64_t windowEnd() const { return m_windowEnd; }
    std::int64_t readOffset() const { return m_readOffset; }
    std::int64_t storedBytes() const { return m_windowEnd - m_windowStart; }
    std::int64_t bufferedAheadBytes() const { return m_windowEnd - m_readOffset; }
    std::int64_t retainedBehindBytes() const { return m_readOffset - m_windowStart; }
    bool eof() const { return m_eof; }
    void setEof(bool eof) { m_eof = eof; }

    // Appends up to the available capacity, evicting already-read bytes behind
    // readOffset when necessary. Returns the number of bytes accepted.
    std::int64_t append(const char *data, std::int64_t size);
    std::int64_t append(std::string_view data) { return append(data.data(), static_cast<std::int64_t>(data.size())); }

    // Reads up to maxBytes starting at readOffset and advances readOffset.
    // Writes the starting byte offset of the returned slice to *outOffset if set.
    std::string read(std::int64_t maxBytes, std::int64_t *outOffset = nullptr);

    bool canSeekWithinBuffer(std::int64_t offset) const;
    bool seekWithinBuffer(std::int64_t offset);
    void advanceReadToEnd() { m_readOffset = m_windowEnd; }

    void resetAtOffset(std::int64_t offset);
    // Drops bytes strictly before targetOffset (clamped to windowEnd) and moves
    // readOffset forward, freeing full capacity during sequential forward skips.
    void discardUpTo(std::int64_t targetOffset);

    // Seeds or snapshots opening bytes from offset 0 for reuse by opening caches.
    std::int64_t seedOpening(std::string_view opening);
    std::string snapshotOpening(std::int64_t maxBytes) const;

private:
    struct Chunk {
        std::int64_t offset = 0;
        std::string data;
    };

    void evictBehindReadOffset(std::int64_t bytesNeeded);

    std::int64_t m_capacityBytes = 16 * 1024 * 1024;
    std::int64_t m_windowStart = 0;
    std::int64_t m_windowEnd = 0;
    std::int64_t m_readOffset = 0;
    bool m_eof = false;
    std::deque<Chunk> m_chunks;
};
