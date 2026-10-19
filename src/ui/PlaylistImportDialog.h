#pragma once

#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistImportWorker.h"

#include <QDialog>
#include <QHash>
#include <QString>
#include <QVector>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;
class QThread;
class YouTubePlaylistFetcher;

// Import dialog for the playlist view: paste a tracklist (or load an
// m3u/m3u8/csv/txt file), preview how each line resolves against the library,
// then commit. File reads, parsing and matching run on worker threads; the preview
// shows the matched/multi/pending breakdown before anything is written, so a
// bad import can be cancelled without touching the playlist.
class PlaylistImportDialog final : public QDialog {
    Q_OBJECT
public:
    PlaylistImportDialog(const QString &dbPath, const QString &playlistName, QWidget *parent = nullptr);
    ~PlaylistImportDialog() override;

    // Valid after the dialog is accepted: one row per source line.
    QVector<PlaylistImportMatch> results() const { return m_results; }

    // Per-row triage picks: result index → chosen library path for rows the user
    // resolved in the preview (MultiMatch/Approximate). Rows left as-is are absent.
    QHash<int, QString> resolvedPaths() const;

    // The {"playlist":{…}} header from a JSONL import, if any (else not present).
    PlaylistImport::ImportHeader header() const { return m_header; }

    // Sentinel resolvedPaths() value meaning "reject all candidates": commit the
    // row empty (Pending) instead of leaving it MultiMatch.
    static const QString &noMatchMarker();

public slots:
    void done(int result) override;

private slots:
    void loadFile();
    void loadPath(const QString &path);
    void fetchUrl();
    void runMatch();
    void onProgress(quint64 generation, int done, int total);
    void onMatched(quint64 generation, PlaylistImportMatch result);
    void onFinished(quint64 generation);
    void onError(quint64 generation, const QString &message);

private:
    void ensureWorker();
    void ensureParser();
    void ensureFetcher();
    void cancelRequest();
    void clearPreview();
    void parseInput();
    void startMatching();
    bool isCurrent(quint64 generation) const;
    void appendPreviewRow(int index, const PlaylistImportMatch &match);
    void updateSummary();
    // A destroyed dialog never waits for its job threads. They end once their
    // cancelled job returns, and the application joins any still running when
    // its QApplication is destroyed, before Qt and SQL state are torn down.
    static void retireThread(QThread *thread);
    static void joinRetiredThreads();

    QString m_dbPath;
    QLineEdit *m_urlBox = nullptr;
    QPushButton *m_fetchButton = nullptr;
    YouTubePlaylistFetcher *m_fetcher = nullptr;
    QPlainTextEdit *m_input = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_matchButton = nullptr;
    QCheckBox *m_exactMatch = nullptr;
    QPushButton *m_addButton = nullptr;
    QTableWidget *m_preview = nullptr;

    QThread *m_workerThread = nullptr;
    PlaylistImportWorker *m_worker = nullptr;
    QThread *m_parseThread = nullptr;
    PlaylistParseWorker *m_parser = nullptr;
    PlaylistImportCancellation m_cancelled;
    PlaylistImportParseResult m_cachedParse;
    quint64 m_generation = 0;
    quint64 m_inputRevision = 0;
    quint64 m_cachedRevision = 0;
    quint64 m_fetchGeneration = 0;
    bool m_cacheValid = false;
    bool m_settingInput = false;
    bool m_requestedExactOnly = false;
    bool m_closed = false;

    QVector<PlaylistImportMatch> m_results;
    PlaylistImport::ImportHeader m_header;
    bool m_matching = false;
};
