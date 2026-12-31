#pragma once

#include "core/QueueRevision.h"
#include "domain/SourceIndex.h"

#include <atomic>
#include <functional>
#include <list>
#include <string>
#include <string_view>

namespace muzaiten::domain {
struct CatalogueCommit;

namespace detail {

class Database;
class Query;
class Transaction;
using PublishedSources = std::atomic<std::shared_ptr<const SourceIndex>>;

// Core writer lane only. A candidate is assembled in the uncommitted write
// transaction and installed by the same writer after COMMIT succeeds.
std::optional<IndexedRecordingSources> readSourceGroup(const Database &db, std::string_view canonical);
// Batch readers prepare sourceGroupSql once and pass the statement to every read.
inline constexpr std::string_view sourceGroupSql = "SELECT body FROM ops_source_group WHERE canonical=?1";
std::optional<IndexedRecordingSources> readSourceGroup(Query &row, std::string_view canonical);
void visitSourceGroups(const Database &db, const std::function<void(IndexedRecordingSources)> &visit,
    const std::function<bool()> &cancelled);
// `files` is a JSON array of file row ids. It limits the visit to the groups
// that those files belong to.
void visitManagedLocalSourceGroups(const Database &db, const std::function<void(IndexedRecordingSources)> &visit,
    const std::function<bool()> &cancelled, const std::string *files = nullptr);

class SourceIndexWriter {
public:
    explicit SourceIndexWriter(const Database &database) : db(database) {}
    ~SourceIndexWriter();
    static void backfill(const Database &db, const std::function<bool()> &cancelled, bool placementsOnly = false);
    void publish(std::shared_ptr<PublishedSources> published, const std::function<bool()> &cancelled,
        const std::string &cachePath = {}, const std::string &dbPath = {});
    void commit(Transaction &tx, const CatalogueCommit &change, bool catalogueChanged, const std::function<bool()> &cancelled,
        const std::function<void()> &beforeCommit = {}, const QueueRevision::Fence *queueRevision = nullptr);

private:
    const Database &db;
    std::shared_ptr<PublishedSources> output;
    // Keep replaced snapshots that readers still hold so routine reclamation
    // of their index storage can run on the writer.
    std::list<std::shared_ptr<const SourceIndex>> retired;
};

}
}
