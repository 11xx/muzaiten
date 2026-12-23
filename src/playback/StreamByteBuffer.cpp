#include "playback/StreamByteBuffer.h"

#include <algorithm>

namespace {

constexpr std::int64_t kMinCapacityBytes = 16 * 1024;
constexpr std::int64_t kMaxChunkBytes = 64 * 1024;
constexpr std::int64_t kCoalesceChunkLimit = 16 * 1024;

} // namespace

StreamByteBuffer::StreamByteBuffer(std::int64_t capacityBytes)
    : m_capacityBytes(std::max(kMinCapacityBytes, capacityBytes))
{
}

void StreamByteBuffer::setCapacityBytes(std::int64_t capacityBytes)
{
    m_capacityBytes = std::max(kMinCapacityBytes, capacityBytes);
    if (storedBytes() > m_capacityBytes) {
        evictBehindReadOffset(storedBytes() - m_capacityBytes);
    }
}

void StreamByteBuffer::evictBehindReadOffset(std::int64_t bytesNeeded)
{
    const std::int64_t evictable = m_readOffset - m_windowStart;
    std::int64_t toEvict = std::min(bytesNeeded, evictable);
    while (toEvict > 0 && !m_chunks.empty()) {
        auto &front = m_chunks.front();
        const std::int64_t len = static_cast<std::int64_t>(front.data.size());
        if (len <= toEvict) {
            m_windowStart += len;
            toEvict -= len;
            m_chunks.pop_front();
        } else {
            front.data.erase(0, static_cast<std::size_t>(toEvict));
            front.offset += toEvict;
            m_windowStart += toEvict;
            toEvict = 0;
        }
    }
}

std::int64_t StreamByteBuffer::append(const char *data, std::int64_t size)
{
    if (data == nullptr || size <= 0) return 0;
    if (storedBytes() + size > m_capacityBytes) {
        evictBehindReadOffset((storedBytes() + size) - m_capacityBytes);
    }
    const std::int64_t available = m_capacityBytes - storedBytes();
    if (available <= 0) return 0;

    const std::int64_t toAccept = std::min(size, available);
    std::int64_t consumed = 0;
    while (consumed < toAccept) {
        const std::int64_t remaining = toAccept - consumed;
        if (!m_chunks.empty() && static_cast<std::int64_t>(m_chunks.back().data.size()) < kCoalesceChunkLimit) {
            const std::int64_t room = kCoalesceChunkLimit - static_cast<std::int64_t>(m_chunks.back().data.size());
            const std::int64_t take = std::min(remaining, room);
            m_chunks.back().data.append(data + consumed, static_cast<std::size_t>(take));
            m_windowEnd += take;
            consumed += take;
            continue;
        }
        const std::int64_t take = std::min(remaining, kMaxChunkBytes);
        Chunk chunk;
        chunk.offset = m_windowEnd;
        chunk.data.assign(data + consumed, static_cast<std::size_t>(take));
        m_chunks.push_back(std::move(chunk));
        m_windowEnd += take;
        consumed += take;
    }
    return consumed;
}

std::string StreamByteBuffer::read(std::int64_t maxBytes, std::int64_t *outOffset)
{
    if (outOffset != nullptr) *outOffset = m_readOffset;
    if (maxBytes <= 0 || m_readOffset >= m_windowEnd || m_chunks.empty()) {
        return {};
    }

    const std::int64_t toRead = std::min(maxBytes, m_windowEnd - m_readOffset);
    auto it = std::upper_bound(m_chunks.begin(), m_chunks.end(), m_readOffset,
                               [](std::int64_t offset, const Chunk &chunk) { return offset < chunk.offset; });
    if (it == m_chunks.begin()) return {};
    --it;

    const std::int64_t inChunkOffset = m_readOffset - it->offset;
    const std::int64_t availableInChunk = static_cast<std::int64_t>(it->data.size()) - inChunkOffset;
    if (availableInChunk >= toRead) {
        std::string out(it->data.data() + inChunkOffset, static_cast<std::size_t>(toRead));
        m_readOffset += toRead;
        return out;
    }

    std::string out;
    out.reserve(static_cast<std::size_t>(toRead));
    std::int64_t remaining = toRead;
    std::int64_t cursor = m_readOffset;
    for (; it != m_chunks.end() && remaining > 0; ++it) {
        const std::int64_t off = cursor - it->offset;
        const std::int64_t take = std::min<std::int64_t>(remaining, static_cast<std::int64_t>(it->data.size()) - off);
        out.append(it->data.data() + off, static_cast<std::size_t>(take));
        cursor += take;
        remaining -= take;
    }
    m_readOffset = cursor;
    return out;
}

bool StreamByteBuffer::canSeekWithinBuffer(std::int64_t offset) const
{
    if (offset < m_windowStart) return false;
    return offset < m_windowEnd || (m_eof && offset == m_windowEnd);
}

bool StreamByteBuffer::seekWithinBuffer(std::int64_t offset)
{
    if (!canSeekWithinBuffer(offset)) return false;
    m_readOffset = offset;
    return true;
}

void StreamByteBuffer::resetAtOffset(std::int64_t offset)
{
    m_chunks.clear();
    const std::int64_t safeOffset = std::max<std::int64_t>(0, offset);
    m_windowStart = safeOffset;
    m_windowEnd = safeOffset;
    m_readOffset = safeOffset;
    m_eof = false;
}

void StreamByteBuffer::discardUpTo(std::int64_t targetOffset)
{
    const std::int64_t target = std::clamp(targetOffset, m_windowStart, m_windowEnd);
    if (target > m_readOffset) {
        m_readOffset = target;
    }
    if (target > m_windowStart) {
        evictBehindReadOffset(target - m_windowStart);
    }
}

std::int64_t StreamByteBuffer::seedOpening(std::string_view opening)
{
    resetAtOffset(0);
    return append(opening);
}

std::string StreamByteBuffer::snapshotOpening(std::int64_t maxBytes) const
{
    if (m_windowStart != 0 || maxBytes <= 0 || m_chunks.empty()) return {};
    const std::int64_t toCopy = std::min(maxBytes, m_windowEnd);
    std::string out;
    out.reserve(static_cast<std::size_t>(toCopy));
    std::int64_t remaining = toCopy;
    for (const auto &chunk : m_chunks) {
        if (remaining <= 0) break;
        const std::int64_t take = std::min<std::int64_t>(remaining, static_cast<std::int64_t>(chunk.data.size()));
        out.append(chunk.data.data(), static_cast<std::size_t>(take));
        remaining -= take;
    }
    return out;
}
