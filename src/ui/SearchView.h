#pragma once

#include "app/StoreFile.h"
#include "core/AsyncResult.h"

#include "core/Track.h"
#include "search/RankConfig.h"
#include "search/ResultRanker.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"
#include "ui/IdleReleaseController.h"
#include "ui/KeyBindingTypes.h"

#include <QWidget>
#include <memory>
#include <QVector>

#include <functional>
#include <optional>

class QLabel;
class QLineEdit;
class QListView;
class QModelIndex;
class QThread;
class QTimer;
class ReadFailureBanner;
class SearchResultDelegate;
class SearchResultsModel;

namespace Search {
class SearchWorker;
}

namespace muzaiten::domain { class CorePath; }

class SearchView : public QWidget {
    Q_OBJECT
public:
    explicit SearchView(QWidget *parent = nullptr,
                        int idleReleaseMs = IdleReleaseController::kDefaultIdleMs,
                        std::shared_ptr<const muzaiten::domain::CorePath> core = {});
    ~SearchView() override;

    // Called by MainWindow when the view becomes visible; builds the in-memory
    // index from the database on first use (kept resident for the session, with
    // a delayed release after the view is hidden — see the cleanup timer).
    void ensureIndexLoaded(const StoreFile &dbPath);
    // Force a rebuild of the index (after a scan/import, or manual F5 / re-press 3).
    void invalidateIndex(const StoreFile &dbPath, bool forceRefresh = false);
    void forceRefresh();
    void updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject = {},
                           bool persistCache = true);

    // Give keyboard focus to the search box ("input mode").
    void focusSearchBox();

    // Apply a new ranking/exclusion config: rebuilds the front-end ranker,
    // forwards exclusions to the worker, and re-runs the current query.
    void setRankConfig(const Search::RankConfig &config);

    // Key/action reference for the Keybinds dialog. Kept next to handleNavKey()
    // in the .cpp — update both together.
    static KeyBindingReferenceList keyBindingReference();

    // When true, the context menu also offers "(don't save to playlist)" queue
    // adds (the queue is mirroring a playlist).
    void setQueueIsPlaylistSourced(bool sourced) { m_queueIsPlaylistSourced = sourced; }
    void setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver);
    void setSearchReadBudgets(qsizetype browseMemoryBytes, qsizetype maxRecords);
    void setAnnotationLoadError(const Async::Error &error, bool refreshFailed);
    void clearAnnotationLoadError();
    bool hasAnnotationLoadError() const;
    QStringList resultPaths() const;
    bool hasLoadError() const;

signals:
    void personalMenuRequested(class QMenu &menu, const Track &track);
    void addToQueueRequested(QVector<Track> tracks);
    void addToPlaylistRequested(QVector<Track> tracks);
    void playNextRequested(QVector<Track> tracks);
    // "(don't save to playlist)" variants: add to the queue only, never mirroring
    // into the playlist that backs the queue.
    void addToQueueTemporaryRequested(QVector<Track> tracks);
    void playNextTemporaryRequested(QVector<Track> tracks);
    void playNowRequested(QVector<Track> tracks);
    // Ctrl+S anywhere in the view: open the semantic (CLAP) search dialog.
    void semanticSearchRequested();
    void findInLibraryRequested(Track track);
    void findFileRequested(Track track);
    void propertiesRequested(Track track);
    void searchRankingRequested();
    void startRadioRequested(const QVector<Track> &tracks);
    // The paths of the rows now shown, so the owner can resolve their taste
    // flags before the context menu needs them.
    void resultPathsLoaded(const QStringList &paths);
    void annotationRetryRequested();
    void trackRatingChanged(const Track &track, int rating);
    void trackFlagChanged(const Track &track, const QString &flag, bool on);

protected:
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onTextChanged();
    void onDebounceTimeout();
    void onIndexGrew(int count);
    void onIndexLoaded(int count);
    void onIndexRefreshing();
    void onIndexRefreshed(int count);
    void onIndexError(const QString &error);
    void onIndexFailed(const Async::Error &error);
    void onResultsReady(quint64 queryId, QVector<Search::ScoredResult> results,
                        int totalMatches, int hiddenMatches);
    void onSpinnerTick();
    void showContextMenu(const QPoint &pos);
    void onDoubleClicked(const QModelIndex &index);

private:
    void setupUi(int idleReleaseMs);
    void setupWorker(const StoreFile &dbPath);
    void teardownWorker();
    void submitQuery();
    void updateStatusLabel();
    // Frees the resident search index when idle-hidden; the index is rebuilt on
    // the next show (and on explicit navigation back to search).
    void releaseIdleResources();

    // Returns true if the key was a navigation/action key we handled.
    bool handleNavKey(class QKeyEvent *ke);
    void moveCursor(int delta);
    void setCursorRow(int row, bool select = false);
    void toggleMarkAtCursor();
    void escapeOrClear();
    void releaseInputFocus();

    QVector<Track> selectedTracks() const;
    QVector<Track> tracksForAction(const QModelIndex &clicked) const;
    Track trackAt(const QModelIndex &index) const;
    void activateSelection(bool playNow);
    void toggleFuzzyMode();
    void adjustRowHeight(int delta);

    QLineEdit            *m_searchBox    = nullptr;
    QLabel               *m_statusLabel  = nullptr;
    QLabel               *m_hiddenLabel  = nullptr;
    ReadFailureBanner    *m_failureBanner = nullptr;
    ReadFailureBanner    *m_annotationFailureBanner = nullptr;
    QListView            *m_resultList   = nullptr;
    SearchResultsModel   *m_model        = nullptr;
    SearchResultDelegate *m_delegate     = nullptr;
    QTimer               *m_debounce     = nullptr;
    QTimer               *m_spinnerTimer = nullptr;
    QTimer               *m_streamRerunTimer = nullptr;
    QTimer               *m_cacheMsgTimer = nullptr;

    QThread              *m_workerThread = nullptr;
    Search::SearchWorker *m_worker       = nullptr;

    Search::RankConfig   m_rankConfig;
    Search::ResultRanker m_ranker;

    StoreFile   m_dbPath;
    std::shared_ptr<const muzaiten::domain::CorePath> m_core;
    std::function<std::optional<bool>(const Track &, const QString &)> m_trackFlagResolver;
    std::optional<std::pair<qsizetype, qsizetype>> m_readBudgets;
    bool      m_indexLoaded  = false;  // first batch arrived (or load done) — queries enabled
    bool      m_indexStreaming = false; // a cold streaming build is in progress (main spinner)
    bool      m_indexRefreshing = false; // a background cache-refresh is in progress (secondary spinner)
    bool      m_cacheUpdatedRecently = false; // flash "cache updated" after a refresh
    int       m_spinnerFrame = 0;
    bool      m_fuzzyMode    = false;
    quint64   m_queryId      = 0;
    quint64 m_resultRevision = 0;
    QString   m_submittedQueryText;
    bool      m_submittedFuzzyMode = false;
    int       m_totalIndexed = 0;
    int       m_matchCount   = 0;  // total matches for the current query (uncapped)
    int       m_hiddenMatchCount = 0;
    int       m_rowHeight    = 0;  // 0 = delegate auto
    bool      m_queueIsPlaylistSourced = false;
};
