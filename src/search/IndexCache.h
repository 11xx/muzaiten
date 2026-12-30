#pragma once

// On-disk cache of the folded search index.

#include "search/SearchRecord.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class Database;

namespace Search {

struct CacheSignature {
    std::uint32_t formatVersion = 0;   // on-disk record layout (IndexCache::kFormatVersion)
    std::uint64_t foldVersion = 0;     // libfold and the layer over it (Fold::cacheSignature())
    std::int32_t  schemaVersion = 0;   // library DB schema (Schema::currentVersion)
    std::string databaseId;
    std::string databasePath;
    std::int64_t contentRevision = -1;
    std::string contentToken;
    std::string coreGeneration;
    std::string coreWriterOrigin;
    std::string coreScopeDigest;
    std::int64_t catalogueRevision = -1;

    bool valid() const
    {
        return !databaseId.empty() && !databasePath.empty() && contentRevision >= 0
            && (coreGeneration.empty() ? catalogueRevision == -1 && coreWriterOrigin.empty() && coreScopeDigest.empty()
                                       : catalogueRevision >= 0 && !coreWriterOrigin.empty() && coreScopeDigest.size() == 64);
    }

    bool operator==(const CacheSignature &other) const = default;
};

namespace IndexCache {

inline constexpr std::uint32_t kFormatVersion = 8;

std::string defaultPath();

CacheSignature currentSignature(const Database &db, bool mpdOnly = false);
CacheSignature sourceSignature(std::string databaseId, std::string databasePath, std::int64_t revision,
                               std::string contentToken = {});
std::string mismatchReason(const CacheSignature &cached, const CacheSignature &current);

struct ChunkLimits {
    std::uint32_t records = 4096;
    std::uint64_t targetBytes = 4ull * 1024 * 1024;
    std::uint64_t maxBytes = 64ull * 1024 * 1024;
};

bool write(const std::string &path, const CacheSignature &signature,
           const std::vector<SearchRecord> &records, const ChunkLimits &limits = {});

class PreparedWrite {
public:
    PreparedWrite(const PreparedWrite &) = delete;
    PreparedWrite &operator=(const PreparedWrite &) = delete;
    ~PreparedWrite();
    bool publish();

private:
    friend std::unique_ptr<PreparedWrite> prepare(
        const std::string &, const CacheSignature &, const std::vector<SearchRecord> &,
        const std::function<bool()> &, const ChunkLimits &);
    friend std::unique_ptr<PreparedWrite> prepareFromGenerator(
        const std::string &, const CacheSignature &, std::uint64_t,
        const std::function<SearchRecord(std::uint64_t)> &,
        const std::function<bool()> &, const ChunkLimits &);
    PreparedWrite(std::string destination, std::string staged);
    std::string m_destination;
    std::string m_staged;
};

std::unique_ptr<PreparedWrite> prepare(
    const std::string &path, const CacheSignature &signature,
    const std::vector<SearchRecord> &records, const std::function<bool()> &cancelled = {},
    const ChunkLimits &limits = {});

std::unique_ptr<PreparedWrite> prepareFromGenerator(
    const std::string &path, const CacheSignature &signature, std::uint64_t recordCount,
    const std::function<SearchRecord(std::uint64_t)> &at,
    const std::function<bool()> &cancelled = {},
    const ChunkLimits &limits = {});

struct Loaded {
    bool ok = false;
    CacheSignature signature;
    std::vector<SearchRecord> records;
};

bool readHeaderSignature(const std::string &path, CacheSignature *outSignature);

Loaded read(const std::string &path, const std::function<bool()> &cancelled = {});

enum class ReadMode { Interned, Ephemeral };
bool forEachRecord(const std::string &path, CacheSignature *outSignature,
                   const std::function<void(SearchRecord)> &sink,
                   const CacheSignature *expected = nullptr,
                   ReadMode mode = ReadMode::Interned, const std::function<bool()> &cancelled = {});

} // namespace IndexCache
} // namespace Search
