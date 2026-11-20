#pragma once

#include "domain/SourceIndex.h"

#include <atomic>
#include <list>

namespace muzaiten::domain {
struct CatalogueCommit;

namespace detail {

class Database;
class Transaction;
using PublishedSources = std::atomic<std::shared_ptr<const SourceIndex>>;

// Core writer lane only. A candidate is assembled in the uncommitted write
// transaction and installed by the same writer after COMMIT succeeds.
class SourceIndexWriter {
public:
    SourceIndexWriter(const Database &db, std::shared_ptr<PublishedSources> output);
    ~SourceIndexWriter();
    void commit(Transaction &tx, const CatalogueCommit &change, const std::function<bool()> &cancelled);

private:
    const Database &db;
    std::shared_ptr<PublishedSources> output;
    // Keep replaced snapshots that readers still hold so routine reclamation
    // of their index storage can run on the writer.
    std::list<std::shared_ptr<const SourceIndex>> retired;
};

}
}
