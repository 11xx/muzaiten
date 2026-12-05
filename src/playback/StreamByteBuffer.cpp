#include "playback/StreamByteBuffer.h"

#include <algorithm>

namespace {

constexpr qint64 kMinCapacityBytes = 16 * 1024;
constexpr qint64 kMaxChunkBytes = 64 * 1024;
constexpr qint64 kCoalesceChunkLimit = 16 * 1024;

} // namespace

StreamByteBuffer::StreamByteBuffer(qint64 capacityBytes)
    : m_capacityBytes(std::max(kMinCapacityBytes, capacityBytes))
{
}

void StreamByteBuffer::setCapacityBytes(qint64 capacityBytes)
{
    m_capacityBytes = std::max(kMinCapacityBytes, capacityBytes);
    if (storedBytes() > m_capacityBytes) {
        evictBehindReadOffset(storedBytes() - m_capacityBytes);
    }
}

void StreamByteBuffer::evictBehindReadOffset(qint64 bytesNeeded)
{
    qint64 evictable = m_readOffset - m_windowStart;
    qint64 toEvict = std::min(bytesNeeded, evictable);
    while (toEvict > 0 && !m_chunks.empty()) {
        auto &front = m_chunks.front();
        const qint64 len = front.data.size();
        if (len <= toEvict) {
            m_windowStart += len;
            toEvict -= len;
            m_chunks.pop_front();
        } else {
            front.data.remove(0, static_cast<qsizetype>(toEvict));
            front.offset += toEvict;
            m_windowStart += toEvict;
            toEvict = 0;
        }
    }
}

qint64 StreamByteBuffer::append(const char *data, qint64 size)
{
    if (data == nullptr || size <= 0) return 0;
    if (storedBytes() + size > m_capacityBytes) {
        evictBehindReadOffset((storedBytes() + size) - m_capacityBytes);
    }
    const qint64 available = m_capacityBytes - storedBytes();
    if (available <= 0) return 0;

    const qint64 toAccept = std::min(size, available);
    qint64 consumed = 0;
    while (consumed < toAccept) {
        const qint64 remaining = toAccept - consumed;
        if (!m_chunks.empty() && m_chunks.back().data.size() < kCoalesceChunkLimit) {
            const qint64 room = kCoalesceChunkLimit - m_chunks.back().data.size();
            const qint64 take = std::min(remaining, room);
            m_chunks.back().data.append(data + consumed, static_cast<qsizetype>(take));
            m_windowEnd += take;
            consumed += take;
            continue;
        }
        const qint64 take = std::min(remaining, kMaxChunkBytes);
        Chunk chunk;
        chunk.offset = m_windowEnd;
        chunk.data = QByteArray(data + consumed, static_cast<qsizetype>(take));
        m_chunks.push_back(std::move(chunk));
        m_windowEnd += take;
        consumed += take;
    }
    return consumed;
}

QByteArray StreamByteBuffer::read(qint64 maxBytes, qint64 *outOffset)
{
    if (outOffset != nullptr) *outOffset = m_readOffset;
    if (maxBytes <= 0 || m_readOffset >= m_windowEnd || m_chunks.empty()) {
        return {};
    }

    const qint64 toRead = std::min(maxBytes, m_windowEnd - m_readOffset);
    auto it = std::upper_bound(m_chunks.begin(), m_chunks.end(), m_readOffset,
                               [](qint64 offset, const Chunk &chunk) { return offset < chunk.offset; });
    if (it == m_chunks.begin()) return {};
    --it;

    const qint64 inChunkOffset = m_readOffset - it->offset;
    const qint64 availableInChunk = it->data.size() - inChunkOffset;
    if (availableInChunk >= toRead) {
        QByteArray out(it->data.constData() + inChunkOffset, static_cast<qsizetype>(toRead));
        m_readOffset += toRead;
        return out;
    }

    QByteArray out;
    out.reserve(static_cast<qsizetype>(toRead));
    qint64 remaining = toRead;
    qint64 cursor = m_readOffset;
    for (; it != m_chunks.end() && remaining > 0; ++it) {
        const qint64 off = cursor - it->offset;
        const qint64 take = std::min<qint64>(remaining, it->data.size() - off);
        out.append(it->data.constData() + off, static_cast<qsizetype>(take));
        cursor += take;
        remaining -= take;
    }
    m_readOffset = cursor;
    return out;
}

bool StreamByteBuffer::canSeekWithinBuffer(qint64 offset) const
{
    if (offset < m_windowStart) return false;
    return offset < m_windowEnd || (m_eof && offset == m_windowEnd);
}

bool StreamByteBuffer::seekWithinBuffer(qint64 offset)
{
    if (!canSeekWithinBuffer(offset)) return false;
    m_readOffset = offset;
    return true;
}

void StreamByteBuffer::resetAtOffset(qint64 offset)
{
    m_chunks.clear();
    const qint64 safeOffset = std::max<qint64>(0, offset);
    m_windowStart = safeOffset;
    m_windowEnd = safeOffset;
    m_readOffset = safeOffset;
    m_eof = false;
}

void StreamByteBuffer::discardUpTo(qint64 targetOffset)
{
    const qint64 target = std::clamp(targetOffset, m_windowStart, m_windowEnd);
    if (target > m_readOffset) {
        m_readOffset = target;
    }
    if (target > m_windowStart) {
        evictBehindReadOffset(target - m_windowStart);
    }
}

qint64 StreamByteBuffer::seedOpening(const QByteArray &opening)
{
    resetAtOffset(0);
    return append(opening);
}

QByteArray StreamByteBuffer::snapshotOpening(qint64 maxBytes) const
{
    if (m_windowStart != 0 || maxBytes <= 0 || m_chunks.empty()) return {};
    const qint64 toCopy = std::min(maxBytes, m_windowEnd);
    QByteArray out;
    out.reserve(static_cast<qsizetype>(toCopy));
    qint64 remaining = toCopy;
    for (const auto &chunk : m_chunks) {
        if (remaining <= 0) break;
        const qint64 take = std::min<qint64>(remaining, chunk.data.size());
        out.append(chunk.data.constData(), static_cast<qsizetype>(take));
        remaining -= take;
    }
    return out;
}
