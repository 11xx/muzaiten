#pragma once

#include "app/StoreFile.h"

#include "core/Track.h"
#include "search/RankConfig.h"
#include "search/SearchIndex.h"

#include <QDialog>
#include <QSet>
#include <QString>
#include <QStringList>
#include <memory>

class QLabel;
class QLineEdit;
class QListView;
class QThread;
class QTimer;
class LibraryReader;
class SearchResultsModel;
class SearchResultDelegate;

namespace Search {
class SearchWorker;
}

// Playlist picker with incremental text search and optional original candidates.
// Return confirms the highlighted row. In edit mode it selects one replacement
// and closes. In add mode the picker stays open for the next track.
//
//   Down/C-n Up/C-p move the highlight
//   click           highlight a row
//   double-click    confirm the clicked row
//   C-/             undo the last add (restores its query to the box)
//   C-g / Esc       clear the box; on an empty box, close the modal
namespace muzaiten::domain { class CorePath; }

class PlaylistAddDialog final : public QDialog {
    Q_OBJECT
public:
    PlaylistAddDialog(const StoreFile &dbPath, const QString &playlistName, QWidget *parent = nullptr,
        std::shared_ptr<const muzaiten::domain::CorePath> core = {});
    ~PlaylistAddDialog() override;

    void setRankConfig(const Search::RankConfig &config);
    void setAddedPaths(const QSet<QString> &paths);
    // Pre-fills the query box (edit mode / undo restore) and selects the text.
    void setQueryText(const QString &query);
    // In edit mode the dialog chooses a single replacement and closes.
    void setEditMode(bool editMode);
    // A one-line reference shown above the search box in edit mode: what the row
    // being edited expects (e.g. "Imported as: …", "Editing: …"). Empty hides it.
    void setEditContext(const QString &text);
    // Prioritize legacy candidates among the text search results.
    void setPreferredPaths(const QStringList &paths);
    // Show the original Core shortlist in order and check its availability.
    void setOriginalCandidatePaths(const QStringList &paths);

signals:
    // The confirmed track and the search text at confirmation.
    void itemChosen(const Track &track, const QString &query);
    void undoRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;

private slots:
    void onDebounceTimeout();
    void onIndexReady(int count);
    void onIndexError(const QString &error);
    void onResultsReady(quint64 queryId, QVector<Search::ScoredResult> results, int totalMatches);

private:
    void onQueryChanged();
    void submitQuery();
    void refreshRows(bool preserveCurrent = true);
    void moveCursor(int delta);
    void setCursorRow(int row);
    void chooseCurrent();
    void chooseValidated(const Track &track, const QString &query);
    void updateStatus();

    LibraryReader        *m_selectionReader = nullptr;
    quint64               m_selectionRevision = 0;
    QLabel               *m_editHeader = nullptr;
    QLineEdit            *m_box      = nullptr;
    QLabel               *m_status   = nullptr;
    QListView            *m_list     = nullptr;
    SearchResultsModel   *m_model    = nullptr;
    SearchResultDelegate *m_delegate = nullptr;
    QTimer               *m_debounce = nullptr;

    QThread              *m_workerThread = nullptr;
    Search::SearchWorker *m_worker       = nullptr;

    Search::RankConfig m_rankConfig;

    QString m_playlistName;
    QSet<QString> m_preferredPaths;
    QVector<Search::ScoredResult> m_originalCandidates;
    QVector<Search::ScoredResult> m_searchResults;
    QString m_prefilledQuery;
    QString m_prefilledText;
    QString m_indexError;
    QString m_selectionMessage;
    quint64 m_candidateRevision = 0;
    bool m_selectionPending = false;
    bool m_selectFirstResult = true;
    bool    m_indexLoaded = false;
    bool    m_editMode    = false;
    quint64 m_queryId     = 0;
    quint64 m_resultRevision = 0;
    int     m_totalIndexed = 0;
    int     m_matchCount   = 0;
};
