#pragma once

#include "core/Track.h"
#include "projections/MappedProjection.h"

#include <QVector>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace muzaiten::projections {

enum class DeltaKeyKind : std::uint8_t {
    Entity = 1,
    Range = 2,
    Membership = 3,
    Absence = 4,
    AliasContext = 5,
    TrustContext = 6,
};

struct DeltaKey {
    DeltaKeyKind kind = DeltaKeyKind::Entity;
    std::string domain;
    std::string key;

    bool operator==(const DeltaKey &) const = default;
};

struct KeyedDeltaRecord {
    std::uint64_t domainSeq = 0;
    std::uint64_t baseVersion = 0;
    std::vector<DeltaKey> keys;
    std::vector<std::uint8_t> payload;

    std::vector<std::uint8_t> serialize() const
    {
        std::vector<std::uint8_t> out;
        const auto appendU64 = [&out](std::uint64_t v) {
            const std::size_t off = out.size();
            out.resize(off + sizeof(v));
            std::memcpy(out.data() + off, &v, sizeof(v));
        };
        const auto appendU32 = [&out](std::uint32_t v) {
            const std::size_t off = out.size();
            out.resize(off + sizeof(v));
            std::memcpy(out.data() + off, &v, sizeof(v));
        };
        const auto appendStr = [&out, &appendU32](std::string_view s) {
            appendU32(static_cast<std::uint32_t>(s.size()));
            out.insert(out.end(),
                       reinterpret_cast<const std::uint8_t *>(s.data()),
                       reinterpret_cast<const std::uint8_t *>(s.data()) + s.size());
        };
        appendU64(domainSeq);
        appendU64(baseVersion);
        appendU32(static_cast<std::uint32_t>(keys.size()));
        for (const auto &k : keys) {
            out.push_back(static_cast<std::uint8_t>(k.kind));
            appendStr(k.domain);
            appendStr(k.key);
        }
        appendU32(static_cast<std::uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }

    static std::optional<KeyedDeltaRecord> deserialize(std::span<const std::uint8_t> bytes)
    {
        std::size_t pos = 0;
        const auto readU64 = [&](std::uint64_t &v) -> bool {
            if (bytes.size() - pos < sizeof(v)) return false;
            std::memcpy(&v, bytes.data() + pos, sizeof(v));
            pos += sizeof(v);
            return true;
        };
        const auto readU32 = [&](std::uint32_t &v) -> bool {
            if (bytes.size() - pos < sizeof(v)) return false;
            std::memcpy(&v, bytes.data() + pos, sizeof(v));
            pos += sizeof(v);
            return true;
        };
        const auto readStr = [&](std::string &s) -> bool {
            std::uint32_t len = 0;
            if (!readU32(len) || bytes.size() - pos < len) return false;
            s.assign(reinterpret_cast<const char *>(bytes.data() + pos), len);
            pos += len;
            return true;
        };
        KeyedDeltaRecord rec;
        std::uint32_t keyCount = 0;
        if (!readU64(rec.domainSeq) || !readU64(rec.baseVersion) || !readU32(keyCount)) {
            return std::nullopt;
        }
        rec.keys.reserve(keyCount);
        for (std::uint32_t i = 0; i < keyCount; ++i) {
            if (pos >= bytes.size()) return std::nullopt;
            DeltaKey k;
            k.kind = static_cast<DeltaKeyKind>(bytes[pos++]);
            if (!readStr(k.domain) || !readStr(k.key)) return std::nullopt;
            rec.keys.push_back(std::move(k));
        }
        std::uint32_t payloadLen = 0;
        if (!readU32(payloadLen) || bytes.size() - pos < payloadLen) return std::nullopt;
        rec.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                           bytes.begin() + static_cast<std::ptrdiff_t>(pos + payloadLen));
        return rec;
    }
};

// Hash-slot invalidation table storing the monotonic domain last-change sequence
// per slot. Colliding keys merge conservatively via max(domain_seq) and never
// under-invalidate.
class HashSlotVersionTable final {
public:
    using KeyHasher = std::function<std::uint64_t(const DeltaKey &)>;

    explicit HashSlotVersionTable(std::size_t slotCount = 256, KeyHasher hasher = {})
        : m_slots(std::max<std::size_t>(1, slotCount), 0)
        , m_hasher(std::move(hasher))
    {
    }

    std::size_t slotCount() const noexcept { return m_slots.size(); }

    std::size_t slotOf(const DeltaKey &key) const
    {
        const std::uint64_t h = m_hasher ? m_hasher(key) : defaultHash(key);
        return static_cast<std::size_t>(h % m_slots.size());
    }

    std::uint64_t slotVersion(std::size_t slot) const noexcept
    {
        return slot < m_slots.size() ? m_slots[slot] : 0;
    }

    void recordChange(std::uint64_t domainSeq, const DeltaKey &key)
    {
        const std::size_t slot = slotOf(key);
        m_slots[slot] = std::max(m_slots[slot], domainSeq);
    }

    void recordDelta(const KeyedDeltaRecord &record)
    {
        for (const auto &key : record.keys) {
            recordChange(record.domainSeq, key);
        }
    }

    bool needsInvalidation(const DeltaKey &key, std::uint64_t observedSeq) const
    {
        return m_slots[slotOf(key)] > observedSeq;
    }

    static std::uint64_t defaultHash(const DeltaKey &key) noexcept
    {
        std::string combined;
        combined.reserve(key.domain.size() + key.key.size() + 3);
        combined.push_back(static_cast<char>(static_cast<std::uint8_t>(key.kind) + '0'));
        combined.push_back(':');
        combined.append(key.domain);
        combined.push_back(':');
        combined.append(key.key);
        return xxh64(combined);
    }

private:
    std::vector<std::uint64_t> m_slots;
    KeyHasher m_hasher;
};

// Reference in-process projection delta tracker for logical range, membership,
// absence, alias, and trust-context invalidation witnesses.
class LogicalCatalogueDeltaTracker final {
public:
    struct Item {
        std::string recordingId;
        std::string rawGenre;
        int rating = 0;
        std::string principal;
    };

    explicit LogicalCatalogueDeltaTracker(std::size_t topN = 3)
        : m_topN(std::max<std::size_t>(1, topN))
    {
    }

    void setGenreAlias(std::string rawGenre, std::string canonicalGenre)
    {
        m_genreAliases[std::move(rawGenre)] = std::move(canonicalGenre);
    }

    void setPrincipalTrusted(std::string principal, bool trusted)
    {
        m_principalTrust[std::move(principal)] = trusted;
    }

    std::string effectiveGenre(const std::string &rawGenre) const
    {
        const auto it = m_genreAliases.find(rawGenre);
        return it != m_genreAliases.end() ? it->second : rawGenre;
    }

    bool isTrusted(const std::string &principal) const
    {
        const auto it = m_principalTrust.find(principal);
        return it == m_principalTrust.end() ? true : it->second;
    }

    std::vector<std::string> queryByGenre(const std::string &canonicalGenre) const
    {
        std::vector<std::string> ids;
        for (const auto &[id, item] : m_items) {
            if (!isTrusted(item.principal)) continue;
            if (effectiveGenre(item.rawGenre) == canonicalGenre) {
                ids.push_back(id);
            }
        }
        std::sort(ids.begin(), ids.end());
        return ids;
    }

    std::vector<std::string> queryTopRated() const
    {
        std::vector<const Item *> list;
        list.reserve(m_items.size());
        for (const auto &[_, item] : m_items) {
            if (isTrusted(item.principal)) list.push_back(&item);
        }
        std::sort(list.begin(), list.end(), [](const Item *a, const Item *b) {
            if (a->rating != b->rating) return a->rating > b->rating;
            return a->recordingId < b->recordingId;
        });
        std::vector<std::string> out;
        const std::size_t count = std::min(m_topN, list.size());
        out.reserve(count);
        for (std::size_t i = 0; i < count; ++i) out.push_back(list[i]->recordingId);
        return out;
    }

    KeyedDeltaRecord upsertItem(Item item, std::uint64_t baseVersion = 1)
    {
        const std::string targetGenre = effectiveGenre(item.rawGenre);
        const bool genreWasEmpty = queryByGenre(targetGenre).empty();
        const auto topBefore = queryTopRated();

        const std::string id = item.recordingId;
        std::optional<std::string> prevGenre;
        if (const auto it = m_items.find(id); it != m_items.end()) {
            prevGenre = effectiveGenre(it->second.rawGenre);
        }
        m_items[id] = std::move(item);

        KeyedDeltaRecord delta;
        delta.domainSeq = ++m_seq;
        delta.baseVersion = baseVersion;
        delta.keys.push_back({DeltaKeyKind::Entity, "catalogue", "rec:" + id});
        delta.keys.push_back({DeltaKeyKind::Membership, "catalogue", "genre:" + targetGenre});
        if (genreWasEmpty && !queryByGenre(targetGenre).empty()) {
            delta.keys.push_back({DeltaKeyKind::Absence, "catalogue", "genre:" + targetGenre});
        }
        if (prevGenre && *prevGenre != targetGenre) {
            delta.keys.push_back({DeltaKeyKind::Membership, "catalogue", "genre:" + *prevGenre});
            if (queryByGenre(*prevGenre).empty()) {
                delta.keys.push_back({DeltaKeyKind::Absence, "catalogue", "genre:" + *prevGenre});
            }
        }
        if (queryTopRated() != topBefore) {
            delta.keys.push_back({DeltaKeyKind::Range, "catalogue", "topN:rating_desc"});
        }
        return delta;
    }

    KeyedDeltaRecord updateGenreAlias(std::string rawGenre, std::string newCanonical, std::uint64_t baseVersion = 1)
    {
        const std::string oldCanonical = effectiveGenre(rawGenre);
        const bool newWasEmpty = queryByGenre(newCanonical).empty();
        m_genreAliases[rawGenre] = newCanonical;

        KeyedDeltaRecord delta;
        delta.domainSeq = ++m_seq;
        delta.baseVersion = baseVersion;
        delta.keys.push_back({DeltaKeyKind::AliasContext, "catalogue", "alias:" + rawGenre});
        delta.keys.push_back({DeltaKeyKind::Membership, "catalogue", "genre:" + oldCanonical});
        delta.keys.push_back({DeltaKeyKind::Membership, "catalogue", "genre:" + newCanonical});
        if (newWasEmpty && !queryByGenre(newCanonical).empty()) {
            delta.keys.push_back({DeltaKeyKind::Absence, "catalogue", "genre:" + newCanonical});
        }
        if (queryByGenre(oldCanonical).empty()) {
            delta.keys.push_back({DeltaKeyKind::Absence, "catalogue", "genre:" + oldCanonical});
        }
        return delta;
    }

    KeyedDeltaRecord updatePrincipalTrust(std::string principal, bool trusted, std::uint64_t baseVersion = 1)
    {
        const auto topBefore = queryTopRated();
        m_principalTrust[principal] = trusted;

        KeyedDeltaRecord delta;
        delta.domainSeq = ++m_seq;
        delta.baseVersion = baseVersion;
        delta.keys.push_back({DeltaKeyKind::TrustContext, "catalogue", "principal:" + principal});
        for (const auto &[_, item] : m_items) {
            if (item.principal == principal) {
                const std::string g = effectiveGenre(item.rawGenre);
                delta.keys.push_back({DeltaKeyKind::Membership, "catalogue", "genre:" + g});
            }
        }
        if (queryTopRated() != topBefore) {
            delta.keys.push_back({DeltaKeyKind::Range, "catalogue", "topN:rating_desc"});
        }
        return delta;
    }

    std::uint64_t sequence() const noexcept { return m_seq; }

private:
    std::size_t m_topN = 3;
    std::uint64_t m_seq = 0;
    std::unordered_map<std::string, Item> m_items;
    std::unordered_map<std::string, std::string> m_genreAliases;
    std::unordered_map<std::string, bool> m_principalTrust;
};

// Immutable copy-on-write chunked queue projection (default 256 rows per chunk).
// Rechunking changes physical chunk boundaries without altering logical row order
// or occurrence identities.
class ChunkedQueueProjection final {
public:
    static constexpr std::size_t kDefaultChunkSize = 256;

    using Chunk = std::vector<Track>;

    static ChunkedQueueProjection fromTracks(const QVector<Track> &tracks,
                                             std::size_t chunkSize = kDefaultChunkSize)
    {
        ChunkedQueueProjection proj;
        proj.m_chunkSize = std::max<std::size_t>(1, chunkSize);
        proj.m_totalRows = static_cast<std::size_t>(tracks.size());
        for (std::size_t off = 0; off < proj.m_totalRows; off += proj.m_chunkSize) {
            const std::size_t count = std::min(proj.m_chunkSize, proj.m_totalRows - off);
            auto chunk = std::make_shared<Chunk>();
            chunk->reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                chunk->push_back(tracks.at(static_cast<qsizetype>(off + i)));
            }
            proj.m_chunks.push_back(std::move(chunk));
        }
        return proj;
    }

    ChunkedQueueProjection rechunk(std::size_t newChunkSize) const
    {
        QVector<Track> flat;
        flat.reserve(static_cast<qsizetype>(m_totalRows));
        for (const auto &chunk : m_chunks) {
            for (const Track &t : *chunk) flat.push_back(t);
        }
        return fromTracks(flat, newChunkSize);
    }

    std::size_t size() const noexcept { return m_totalRows; }
    std::size_t chunkSize() const noexcept { return m_chunkSize; }
    std::size_t chunkCount() const noexcept { return m_chunks.size(); }

    std::optional<Track> at(std::size_t index) const
    {
        if (index >= m_totalRows) return std::nullopt;
        const std::size_t c = index / m_chunkSize;
        const std::size_t i = index % m_chunkSize;
        return (*m_chunks[c])[i];
    }

    QVector<Track> slice(std::size_t offset, std::size_t count) const
    {
        QVector<Track> out;
        if (offset >= m_totalRows || count == 0) return out;
        const std::size_t end = std::min(m_totalRows, offset + count);
        out.reserve(static_cast<qsizetype>(end - offset));
        for (std::size_t idx = offset; idx < end; ++idx) {
            out.push_back(*at(idx));
        }
        return out;
    }

    QStringList occurrenceIds() const
    {
        QStringList ids;
        ids.reserve(static_cast<qsizetype>(m_totalRows));
        for (const auto &chunk : m_chunks) {
            for (const Track &t : *chunk) ids.push_back(t.queueOccurrenceId);
        }
        return ids;
    }

private:
    std::size_t m_chunkSize = kDefaultChunkSize;
    std::size_t m_totalRows = 0;
    std::vector<std::shared_ptr<const Chunk>> m_chunks;
};

} // namespace muzaiten::projections
