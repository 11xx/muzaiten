#pragma once

#include "core/Artist.h"
#include "core/AsyncResult.h"
#include "search/SearchMatcher.h"

#include <QWidget>

#include <QString>
#include <QVector>

class QActionGroup;
class QLabel;
class QListView;
class QMenu;
class QStandardItemModel;
class QTabBar;
class QToolButton;
class ReadFailureBanner;

class ArtistSidebar final : public QWidget {
    Q_OBJECT

public:
    explicit ArtistSidebar(QWidget *parent = nullptr);

    void setEmptyMessage(const QString &message);
    void setArtists(const QVector<Artist> &artists);
    void setLoadError(const Async::Error &error, bool refreshFailed);
    void clearLoadError();
    bool hasLoadError() const;
    // reveal=false selects without scrolling the item into view, so a background
    // refresh can re-establish selection without disturbing the user's scroll.
    bool selectArtist(const QString &artistName, bool reveal = true);
    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();
    void setMpdAvailable(bool available);
    void setLibrarySourceIndex(int index);
    void setGroupingAvailable(bool available);
    BrowseGroupMode groupMode() const { return m_groupMode; }
    void setGroupMode(BrowseGroupMode mode, bool emitSignals = true);
    QWidget *navigationWidget() const;
    void setNavigationScrollPadding(int rows);
    int rowCount() const;
    int currentRow() const;
    QString currentArtistName() const;
    QString currentArtistKey() const;
    QString artistNameForKey(const QString &key) const;
    void setCurrentRow(int row);
    void setCurrentRow(int row, int scrollDirection);
    void moveCurrentRow(int delta, bool activate);
    void activateCurrentArtist();
    QVector<Search::MatchDocument> searchDocuments() const;

signals:
    void artistSelected(const QString &artistName);
    void artistPlayRequested(const QString &artistName);
    void artistAddToQueueRequested(const QString &artistName);
    void startArtistRadioRequested(const QString &artistName);
    void groupModeChanged(BrowseGroupMode mode);
    void viewSettingsChanged();
    void librarySourceChanged(int index);
    void retryRequested();

private:
    void showContextMenu(const QPoint &pos);
    void applyRowHeight();
    void updateGroupButton();
    void scrollRowToNavigationAnchor(int row, int direction, int previousTopRow);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    void restyleChrome();
    QTabBar *m_tabBar = nullptr;
    QToolButton *m_groupButton = nullptr;
    QMenu *m_groupMenu = nullptr;
    QActionGroup *m_groupActions = nullptr;
    ReadFailureBanner *m_failureBanner = nullptr;
    QLabel *m_emptyMessage = nullptr;
    QListView *m_view = nullptr;
    QStandardItemModel *m_model = nullptr;
    bool m_showAlbumCount = true;
    int m_rowHeight = 18;
    int m_navigationScrollPadding = 3;
    bool m_mpdAvailable = false;
    bool m_groupingAvailable = false;
    BrowseGroupMode m_groupMode = BrowseGroupMode::AlbumArtist;
};
