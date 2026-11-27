#pragma once

#include "core/AsyncResult.h"
#include "core/MusicSort.h"
#include "core/Track.h"
#include "search/SearchMatcher.h"
#include "ui/FileExplorerKeybindings.h"
#include "ui/KeybindCatalog.h"
#include "ui/IdleReleaseController.h"

#include <QHash>
#include <QList>
#include <QWidget>
#include <QVector>

#include <functional>

class QFileInfo;
class LibraryReader;
class QLabel;
class QMenu;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;
class PanelSearchBar;
class ReadFailureBanner;

enum class FileExplorerMode {
    Library,
    FreeRoam,
};

class FileExplorerView final : public QWidget {
    Q_OBJECT

public:
    explicit FileExplorerView(QWidget *parent = nullptr,
                              int idleReleaseMs = IdleReleaseController::kDefaultIdleMs);

    void setMode(FileExplorerMode mode);
    FileExplorerMode mode() const;
    void setModeTitle(const QString &title);
    void setRootPath(const QString &path);
    QString currentDirectory() const;
    void setLibraryEntries(const QStringList &directories, const QVector<Track> &tracks);
    void setLoadError(const Async::Error &error, bool refreshFailed);
    void clearLoadError();
    bool hasLoadError() const;
    int entryCount() const;
    void updateTrackRating(const QString &path, int effectiveRating, bool hasUserRating, bool useFileFallback = true);

    void setKeyBindingProfileName(const QString &name);
    void setKeyBindingOverrides(const KeyBindingOverrides &overrides);
    QString keyBindingProfileName() const;
    void setKeyHintBarVisible(bool visible);
    bool isKeyHintBarVisible() const;
    QStringList availableKeyBindingProfiles() const;
    void setShowUnsupportedFiles(bool show);
    bool showUnsupportedFiles() const;
    void setLibraryReader(LibraryReader *reader);
    void setIsolatedRatings(bool isolated) { m_isolatedRatings = isolated; }
    void setStartDirectory(const QString &path);
    QString startDirectory() const;
    void setRowHeight(int height);
    int rowHeight() const;
    void setSort(MusicSort::SortField field, bool descending, bool reverseGroups);
    // Navigates to the file's directory and selects it (no-op if the directory
    // can't be reached). Works for both library and free-roam modes.
    void revealFile(const QString &filePath);
    void selectTrackForDemo(const QString &query);

    // When true, the context menu also offers "(don't save to playlist)" queue
    // adds (the queue is mirroring a playlist).
    void setQueueIsPlaylistSourced(bool sourced) { m_queueIsPlaylistSourced = sourced; }

signals:
    void personalMenuRequested(class QMenu &menu, const Track &track);
    void directoryRequested(const QString &path);
    void trackActivated(const Track &track);
    void playAllRequested(const QVector<Track> &tracks);
    void playNextRequested(const QVector<Track> &tracks);
    void addToQueueRequested(const QVector<Track> &tracks);
    // "(don't save to playlist)" variants: add to the queue only, never mirroring
    // into the playlist that backs the queue.
    void playNextTemporaryRequested(const QVector<Track> &tracks);
    void addToQueueTemporaryRequested(const QVector<Track> &tracks);
    void addToPlaylistRequested(const QVector<Track> &tracks);
    void importDirectoryRequested(const QString &path);
    void findFileRequested(const Track &track);
    void propertiesRequested(const Track &track);
    void startRadioRequested(const QVector<Track> &tracks);
    void trackRatingChangeRequested(const Track &track, int rating0To100);
    void fileRatingReviewRequested(const Track &track);
    void startDirectoryChanged(const QString &path);
    void rowHeightChanged(int height);
    void keyBindingProfileChanged(const QString &name);
    void keyHintVisibilityChanged(bool visible);
    void sortChanged(const QString &field, bool descending, bool reverseGroups);
    void retryRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    void refreshFreeRoam();
    // Frees the populated tree when idle-hidden; the owning view repopulates it
    // on the next navigation.
    void releaseIdleResources();
    // Backing for the "/" PanelSearchBar: one document per top-level row, plus
    // cursor row accessors over the tree's top-level items.
    QVector<Search::MatchDocument> searchDocuments() const;
    int currentTopLevelRow() const;
    void selectTopLevelRow(int row);
    void activateItem(QTreeWidgetItem *item);
    void showContextMenu(const QPoint &pos);
    void navigateUp();
    QTreeWidgetItem *directoryItem(const QString &path, const QIcon &icon);
    QTreeWidgetItem *trackItem(const Track &track, const QIcon &icon);
    void addPendingTrackItem(const QFileInfo &info);
    void addUnsupportedItem(const QFileInfo &info);
    void applyTrackToItem(QTreeWidgetItem *item, const Track &track);
    void processNextMetadata();
    void sortTopLevelItems();
    void sortItems(QList<QTreeWidgetItem *> &items) const;
    void buildSortMenu(QMenu *parent);
    void restoreSelectionForCurrentDirectory();
    void applyRowHeight();
    void applyRowHeightToItem(QTreeWidgetItem *item) const;
    static Track trackForFile(const QString &path);
    static QVector<Track> readDirectoryTracks(const QString &path);
    QVector<Track> tracksForDirectory(const QString &path) const;
    QVector<Track> selectedTracks() const;

    void applyKeyAction(const QString &action);
    void applyKeyBindings();
    bool startsChord(const QKeySequence &key) const;
    void updateHintBar();
    // Recompute the hint-bar palette from the live application palette so the
    // bar (background + text) tracks theme changes instead of freezing the
    // colors captured at construction.
    void applyHintBarPalette();

    QLabel *m_pathLabel = nullptr;
    QLabel *m_modeTitle = nullptr;
    ReadFailureBanner *m_failureBanner = nullptr;
    QWidget *m_hintBar = nullptr;
    QLabel *m_hintLabel = nullptr;
    QTreeWidget *m_tree = nullptr;
    PanelSearchBar *m_search = nullptr;
    QTimer *m_chordTimer = nullptr;
    QTimer *m_metadataTimer = nullptr;
    QList<QTreeWidgetItem *> m_pendingMetadata;
    LibraryReader *m_reader = nullptr;
    QHash<QString, Track> m_libraryTracks;
    quint64 m_modelRevision = 0;
    quint64 m_listingRevision = 0;
    FileExplorerMode m_mode = FileExplorerMode::Library;
    QString m_currentDirectory;
    KeyBindingMap m_keyBindings;
    QString m_keyBindingProfileName;
    KeyBindingOverrides m_keyBindingOverrides;
    QSet<QKeySequence> m_userKeys;
    QSet<QKeySequence> m_removedKeys;
    // The first key of a two-key binding, waiting for the second.
    QKeySequence m_pendingChord;
    bool m_showUnsupported = false;
    QString m_startDirectory;
    struct Selection { QString path, fileId; };
    QHash<QString, Selection> m_lastSelectedByDir;
    bool m_restoringSelection = false;
    int m_rowHeight = 18;
    MusicSort::SortField m_sortField = MusicSort::SortField::FileName;
    bool m_sortDescending = false;
    bool m_sortReverseGroups = false;
    bool m_isolatedRatings = false;
    bool m_queueIsPlaylistSourced = false;
};
