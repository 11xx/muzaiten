#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::domain {

struct CatalogueCommit;

// Names the local files whose catalogue rows each commit can change, so a
// reader that holds a projection of an earlier revision can read those files
// again instead of the whole library.
//
// The log lives in memory and belongs to the process that owns the store. A
// revision without an entry (another writer, a migration, a restart, a commit
// too broad to list) breaks the chain, and the reader rebuilds in full.
class CatalogueChangeLog final {
public:
    // An empty optional marks a commit that can change any file.
    using Files = std::optional<std::vector<std::string>>;

    // Recorded before the transaction commits, so a reader never sees a
    // revision ahead of its entry. Discard the entry when the commit fails.
    static void record(const std::string &store, std::int64_t revision, Files files);
    static void discard(const std::string &store, std::int64_t revision);

    // Files changed without a new revision, such as a rated recording. They
    // are included for every reader that starts at or before the revision.
    static void note(const std::string &store, std::int64_t revision, Files files);

    // Sorted distinct files changed after `from`, up to and including `to`.
    static Files between(const std::string &store, std::int64_t from, std::int64_t to);

    static constexpr std::size_t maxFiles = 5000;
};

namespace detail {
class Database;

// Names the store that a connection reads, for the change log.
std::string catalogueChangeStore(const Database &db);

// Files whose catalogue rows the commit can change, or nothing when the commit
// is too broad to list. Runs inside the writing transaction.
CatalogueChangeLog::Files changedCatalogueFiles(const Database &db, const CatalogueCommit &commit,
    const std::function<bool()> &cancelled);
}

} // namespace muzaiten::domain
