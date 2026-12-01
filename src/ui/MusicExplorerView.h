#pragma once

#include "core/Album.h"
#include "core/AsyncResult.h"
#include "core/MusicSort.h"
#include "core/Track.h"
#include "search/SearchMatcher.h"
#include "ui/TrackTable.h"

#include <QHash>
#include <QImage>
#include <QStringList>
#include <QVector>
#include <QWidget>

#include <functional>
#include <list>
#include <optional>

class ArtworkCache;
class QColor;
class QMenu;
class QScrollArea;
class QVBoxLayout;
class ReadFailureBanner;

class MusicExplorerView final : public QWidget {
    Q_OBJECT

public:
    explicit MusicExplorerView(QWidget *parent = nullptr);
    ~MusicExplorerView() override;

    void setArtworkCache(ArtworkCache *cache);
    // Drops decoded card covers while the window is minimized; reloadArtwork()
    // re-streams covers when restored.
    void releaseArtwork();
    void reloadArtwork();
    static constexpr qint64 kDefaultArtworkMemoryBudgetBytes = 64LL * 1024 * 1024;
    qint64 residentArtworkBytes() const { return m_artByTitleBytes; }
    // Square pixel size the cards request covers at: their drawn art size in
    // device pixels, rounded up to the artwork size ladder.
    int artworkRequestSize() const;
    void setAlbums(const QVector<Album> &albums);
    void setAlbumLoadError(const Async::Error &error, bool refreshFailed);
    void clearAlbumLoadError();
    bool hasAlbumLoadError() const;
    bool hasTrackLoadError() const;
    void setTrackProvider(std::function<void(const Album &, QObject *, std::function<void(QVector<Track>)>)> provider);
    void setTrackResultProvider(std::function<void(const Album &, QObject *, std::function<void(Async::Result<QVector<Track>>)>)> provider);
    void setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver);
    void setQueueIsPlaylistSourced(bool sourced);
    void refreshExpandedTracks();
    void updateTrackRating(const QString &path, int effectiveRating, bool hasUserRating,
                           const QString &recordingSubject = {});
    void updateReleaseRating(const QString &releaseKey, int rating0To100, bool hasUserRating);
    void applyAlbumGridViewSettingsJson(const QString &json);
    QString albumGridViewSettingsJson() const;
    void applyTrackTableViewSettingsJson(const QString &json);
    QString trackTableViewSettingsJson() const;
    void setNavigationScrollPadding(int rows);
    QWidget *albumNavigationWidget() { return this; }
    TrackTable *trackNavigationWidget() const { return m_inlineTrackTable; }
    int rowCount() const;
    int currentRow() const { return m_currentAlbumRow; }
    void setCurrentRow(int row);
    void moveCurrentByGrid(int horizontal, int vertical);
    void expandCurrentAlbum(bool focusTracks = false);
    void collapseExpandedAlbum();
    void activateCurrentAlbum();
    QString currentAlbumTitle() const;
    QString currentAlbumKey() const;
    QStringList albumTitlesForAction() const;
    void addCurrentAlbumToQueue();
    void addCurrentAlbumToPlaylist();
    void playNextCurrentAlbum();
    void selectAlbumTitle(const QString &albumTitle, bool focusTracks = false);
    // Selects the row in the expanded album's tracklist. Returns false when no
    // album is expanded or the path is not among its rows.
    bool selectTrackByPath(const QString &path);
    bool selectTrackByKey(const QString &key);
    int trackRowCount() const;
    int currentTrackRow() const;
    void setCurrentTrackRow(int row);
    void setCurrentTrackRow(int row, int scrollDirection);
    QString expandedAlbumTitle() const;
    QString expandedAlbumKey() const { return m_expandedAlbumKey; }
    int expandedPanelCountForTests() const;
    int pointerXForTests() const;
    int columnCountForTests() const { return m_columnCount; }
    int scrollValueForTests() const;
    QRect cardGeometryForTests(int row) const;
    QWidget *cardWidgetForTests(int row) const;
    QImage cardArtworkForTests(int row) const;
    int artworkGenerationForTests() const { return m_artworkGeneration; }
    QVector<Search::MatchDocument> albumSearchDocuments() const;
    QVector<Search::MatchDocument> trackSearchDocuments() const;
    void refreshTheme();
    TrackTable *inlineTrackTableForTests() const { return m_inlineTrackTable; }

signals:
    void releaseRatingMenuRequested(class QMenu &menu, const QString &release, const QString &title);
    void albumPlayNextRequested(const QString &albumTitle);
    void albumPlayReplaceRequested(const QStringList &albumTitles);
    void albumAddToQueueRequested(const QString &albumTitle);
    void albumPlayNextTemporaryRequested(const QString &albumTitle);
    void albumAddToQueueTemporaryRequested(const QString &albumTitle);
    void albumAddToPlaylistRequested(const QStringList &albumTitles);
    void albumStartRadioRequested(const QString &albumTitle);
    void albumRatingChanged(const QString &albumArtistName, const QString &albumTitle, int rating0To100);
    void trackActivated(const Track &track);
    void trackPlayNextRequested(const QVector<Track> &tracks);
    void trackAddToQueueRequested(const QVector<Track> &tracks);
    void trackPlayNextTemporaryRequested(const QVector<Track> &tracks);
    void trackAddToQueueTemporaryRequested(const QVector<Track> &tracks);
    void trackAddToPlaylistRequested(const QVector<Track> &tracks);
    void findFileRequested(const Track &track);
    void propertiesRequested(const Track &track);
    void startRadioRequested(const QVector<Track> &tracks);
    void startArtistRadioRequested(const QString &artistName);
    void trackFlagChanged(const Track &track, const QString &flag, bool on);
    void trackRatingChanged(const Track &track, int rating0To100);
    void albumGridViewSettingsChanged();
    void trackTableViewSettingsChanged();
    void albumRetryRequested();

protected:
    bool event(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    class AlbumCard;
    class ExpandedPanel;

    void rebuildLayout();
    void rebuildLayoutLater();
    bool placeExpandedPanelAtRow(int row);
    bool removeExpandedPanelInPlace();
    bool recomputeEffectiveMetrics();
    void applySortedAlbums(const QVector<Album> &albums);
    void clearContent();
    void recordArtworkImage(const QString &title, const QImage &image);
    void evictArtworkToBudget(const QString &protectedTitle = {});
    void requestVisibleArtwork();
    void requestArtworkForAlbum(int row);
    void setCurrentRowInternal(int row, bool ensureVisible);
    void setExpandedAlbumRow(int row, bool focusTracks);
    void clearExpandedAlbum();
    void updateCardSelection();
    void refreshActiveHighlight();
    void updateExpandedPanelGeometry();
    void refreshExpandedPanelBackdrop();
    void applyExpandedTrackPalette(const QColor &tint);
    void ensureExpandedPanelVisible();
    void ensureInlineTrackVisible(int direction);
    void showAlbumContextMenu(int row, const QPoint &globalPos);
    void showBackgroundContextMenu(const QPoint &globalPos);
    void appendAlbumViewActions(QMenu &menu);
    void applyAlbumViewSettingsChanged(bool resort);
    bool handleInlineTrackKey(QKeyEvent *event);
    int columnCountForWidth(int width) const;
    int rowForKey(const QString &albumTitle) const;
    QRect cardGeometryInContent(int row) const;
    QColor artTintForAlbum(const QString &albumTitle) const;
    int availableGridWidth() const;

    ArtworkCache *m_artworkCache = nullptr;
    ReadFailureBanner *m_albumFailureBanner = nullptr;
    ReadFailureBanner *m_trackFailureBanner = nullptr;
    QScrollArea *m_scroll = nullptr;
    QWidget *m_content = nullptr;
    QVBoxLayout *m_rows = nullptr;
    ExpandedPanel *m_expandedPanel = nullptr;
    TrackTable *m_inlineTrackTable = nullptr;
    QVector<Album> m_sourceAlbums;
    QVector<Album> m_albums;
    QVector<AlbumCard *> m_cards;
    QVector<QWidget *> m_gridRows;
    QHash<QString, QImage> m_artByTitle;
    std::list<QString> m_artLru;
    QHash<QString, std::list<QString>::iterator> m_artLruPos;
    qint64 m_artByTitleBytes = 0;
    std::function<void(const Album &, QObject *, std::function<void(Async::Result<QVector<Track>>)>)> m_trackProvider;
    quint64 m_tracksRevision = 0;
    // The album whose tracks the inline table currently lists.
    QString m_inlineTracksKey;
    int m_currentAlbumRow = -1;
    int m_expandedAlbumRow = -1;
    int m_columnCount = 1;
    int m_artworkGeneration = 0;
    QString m_expandedAlbumKey;
    bool m_queueIsPlaylistSourced = false;
    bool m_rebuildQueued = false;
    bool m_rebuildingLayout = false;
    int m_cellWidth = 204;
    int m_cellHeight = 292;
    int m_artSize = 176;
    int m_effectiveCellWidth = 204;
    int m_effectiveCellHeight = 292;
    int m_effectiveArtSize = 176;
    int m_spacing = 6;
    int m_starSize = 18;
    Qt::Alignment m_textAlignment = Qt::AlignHCenter;
    MusicSort::SortField m_sortField = MusicSort::SortField::Year;
    bool m_sortDescending = true;
    bool m_sortReverseGroups = false;
    bool m_refreshingTheme = false;
};
