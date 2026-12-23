#include "playlist/PlaylistImportWorker.h"

#include "db/Database.h"
#include "native/Crypto.h"
#include "playlist/PlaylistMatchIndex.h"

#include <string>
#include <utility>

PlaylistImportWorker::PlaylistImportWorker(StoreFile dbPath)
    : m_dbPath(std::move(dbPath))
{
}

PlaylistImportWorker::~PlaylistImportWorker()
{
    delete m_db;
}

bool PlaylistImportWorker::ensureIndex(std::uint64_t generation,
                                       const PlaylistImportCancellation &cancelled)
{
    if (m_indexBuilt) {
        return true;
    }
    if (m_db == nullptr) {
        const std::string connName = "playlist-import-" + muzaiten::native::randomUuidV4();
        m_db = new Database(connName);
        if (!m_db->openReadOnly(m_dbPath.path())) {
            const std::string err = m_db->lastError();
            delete m_db;
            m_db = nullptr;
            error(generation, err);
            return false;
        }
    }
    auto index = PlaylistImport::buildMatchIndex(*m_db, [this, &cancelled]() {
        return cancelled->load(std::memory_order_relaxed)
            || m_interrupted.load(std::memory_order_acquire);
    });
    if (!index) {
        return false;
    }
    m_index = std::move(*index);
    m_indexBuilt = true;
    return true;
}

void PlaylistImportWorker::matchEntries(std::uint64_t generation,
                                        std::vector<PlaylistImport::ImportEntry> entries, bool exactOnly,
                                        const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed) || !ensureIndex(generation, cancelled)) {
        return;
    }
    const int total = static_cast<int>(entries.size());
    int done = 0;
    for (const PlaylistImport::ImportEntry &entry : entries) {
        if (cancelled->load(std::memory_order_relaxed)
            || m_interrupted.load(std::memory_order_acquire)) {
            return;
        }
        PlaylistImportMatch match;
        match.entry = entry;
        match.outcome = PlaylistMatcher::match(m_index, entry, exactOnly);
        matched(generation, match);
        progress(generation, ++done, total);
    }
    finished(generation);
}
