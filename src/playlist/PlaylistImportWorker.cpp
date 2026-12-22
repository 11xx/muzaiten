#include "playlist/PlaylistImportWorker.h"

#include "db/Database.h"
#include "playlist/PlaylistMatchIndex.h"

#include "native/Crypto.h"
#include <QThread>

PlaylistImportWorker::PlaylistImportWorker(StoreFile dbPath, QObject *parent)
    : QObject(parent)
    , m_dbPath(std::move(dbPath))
{
}

PlaylistImportWorker::~PlaylistImportWorker()
{
    delete m_db;
}

bool PlaylistImportWorker::ensureIndex(quint64 generation,
                                       const PlaylistImportCancellation &cancelled)
{
    if (m_indexBuilt) {
        return true;
    }
    if (m_db == nullptr) {
        const QString connName = QStringLiteral("playlist-import-%1")
                                     .arg(QString::fromStdString(muzaiten::native::randomUuidV4()));
        m_db = new Database(connName);
        if (!m_db->openReadOnly(m_dbPath.path())) {
            const QString err = m_db->lastError();
            delete m_db;
            m_db = nullptr;
            emit error(generation, err);
            return false;
        }
    }
    auto index = PlaylistImport::buildMatchIndex(*m_db, [&cancelled]() {
        return cancelled->load(std::memory_order_relaxed)
            || QThread::currentThread()->isInterruptionRequested();
    });
    if (!index) {
        return false;
    }
    m_index = std::move(*index);
    m_indexBuilt = true;
    return true;
}

void PlaylistImportWorker::matchEntries(quint64 generation,
                                       QVector<PlaylistImport::ImportEntry> entries, bool exactOnly,
                                       const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed) || !ensureIndex(generation, cancelled)) {
        return;
    }
    const int total = static_cast<int>(entries.size());
    int done = 0;
    for (const PlaylistImport::ImportEntry &entry : entries) {
        if (cancelled->load(std::memory_order_relaxed)
            || QThread::currentThread()->isInterruptionRequested()) {
            return;
        }
        PlaylistImportMatch match;
        match.entry = entry;
        match.outcome = PlaylistMatcher::match(m_index, entry, exactOnly);
        emit matched(generation, match);
        emit progress(generation, ++done, total);
    }
    emit finished(generation);
}
