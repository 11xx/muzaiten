#pragma once

#include "app/StoreFile.h"

// Background matcher for playlist imports. Lives on its own QThread (same
// pattern as Search::SearchWorker): builds the search index once from the
// library DB, then resolves a whole batch of ImportEntry rows through
// PlaylistMatcher, emitting progress along the way.

#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/PlaylistParseWorker.h"
#include "search/SearchIndex.h"

#include <QMetaType>
#include <QObject>
#include <QString>
#include <QVector>

class Database;

// One resolved import row: the source entry plus the matcher's verdict.
struct PlaylistImportMatch {
    PlaylistImport::ImportEntry entry;
    PlaylistMatcher::Outcome outcome;
};

class PlaylistImportWorker : public QObject {
    Q_OBJECT
public:
    explicit PlaylistImportWorker(StoreFile dbPath, QObject *parent = nullptr);
    ~PlaylistImportWorker() override;

public slots:
    // Builds the index on first use (kept for the worker's lifetime), then
    // matches every entry. The library is opened read-only, and a cancelled
    // request stops between index batches or entries without emitting.
    // Signals carry the request generation for stale-result rejection.
    void matchEntries(quint64 generation, QVector<PlaylistImport::ImportEntry> entries,
                      bool exactOnly, const PlaylistImportCancellation &cancelled);

signals:
    void progress(quint64 generation, int done, int total);
    void matched(quint64 generation, PlaylistImportMatch result);
    void finished(quint64 generation);
    void error(quint64 generation, QString message);

private:
    bool ensureIndex(quint64 generation, const PlaylistImportCancellation &cancelled);

    StoreFile m_dbPath;
    Search::SearchIndex m_index;
    bool m_indexBuilt = false;
    Database *m_db = nullptr;  // opened on the worker thread
};

Q_DECLARE_METATYPE(PlaylistImportMatch)
Q_DECLARE_METATYPE(QVector<PlaylistImportMatch>)
