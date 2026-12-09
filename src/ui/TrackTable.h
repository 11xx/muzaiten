#pragma once

#include "extensions/ServiceRouting.h"

#include <QHash>
#include <QImage>
#include <QPixmap>
#include <QPointer>
#include <QSet>
#include <QVector>
#include <QPersistentModelIndex>

#include <functional>
#include <optional>

#include "core/Track.h"
#include "search/SearchMatcher.h"
#include "ui/NavigableTableView.h"
#include "ui/TrackTableRowStyle.h"

class ArtworkCache;
struct ArtworkImage;
class QEvent;
class QMenu;
class QMouseEvent;
class QWheelEvent;
class ResponsiveColumnLayout;

enum class TrackTableChrome {
    Panel,
    Inline,
};

class TrackTable final : public NavigableTableView {
    Q_OBJECT

public:
    explicit TrackTable(QWidget *parent = nullptr);

    void setTracks(const QVector<Track> &tracks);
    void setArtworkCache(ArtworkCache *cache);
    void setExtensionArtworkFetcher(std::function<void(const Track &, std::function<void(QImage)>)> fetcher);
    void setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing);
    void clearMissingExtensionArtwork();
    void setArtworkFitMode(ArtworkFitMode mode, bool emitChanged = false);
    ArtworkFitMode artworkFitMode() const;
    void setChrome(TrackTableChrome chrome);
    TrackTableChrome chrome() const { return m_chrome; }
    void setRowStyle(const TrackTableRowStyle &style);
    void setAutoHeightToRows(bool autoHeight);
    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();
    void setHeaderHeight(int height);
    int sortColumn() const;
    Qt::SortOrder sortOrder() const;
    // In-place rating patch for the row(s) matching this path or Core recording;
    // avoids a full setTracks() rebuild when a rating is edited or synced. No-op if absent.
    void updateTrackRating(const QString &path, int effectiveRating, bool hasUserRating,
                           const QString &recordingSubject = {});
    // Selects and scrolls to the row whose track has this path. Returns false
    // when the path is not in the current rows.
    bool selectTrackByPath(const QString &path);
    bool selectTrackByKey(const QString &key);
    int rowCount() const;
    int currentRow() const;
    void setCurrentRow(int row);
    void setCurrentRow(int row, int scrollDirection);
    void moveCurrentRow(int delta);
    void activateCurrentTrack();
    void addCurrentTrackToQueue();
    void addCurrentTrackToPlaylist();
    void playNextCurrentTrack();
    void markCurrentTrack();
    void markAllTracks();
    void unmarkCurrentTrack();
    void unmarkAllTracks();
    QVector<Search::MatchDocument> searchDocuments() const;
    // When true, the context menu also offers "(don't save to playlist)" queue
    // adds (the queue is mirroring a playlist).
    void setQueueIsPlaylistSourced(bool sourced) { m_queueIsPlaylistSourced = sourced; }
    void setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver);
    void refreshTheme();

signals:
    void personalMenuRequested(class QMenu &menu, const Track &track);
    void trackActivated(const Track &track);
    void playNextRequested(const QVector<Track> &tracks);
    void addToQueueRequested(const QVector<Track> &tracks);
    // "(don't save to playlist)" variants: add to the queue only, never mirroring
    // into the playlist that backs the queue.
    void playNextTemporaryRequested(const QVector<Track> &tracks);
    void addToQueueTemporaryRequested(const QVector<Track> &tracks);
    void addToPlaylistRequested(const QVector<Track> &tracks);
    void startRadioRequested(const QVector<Track> &tracks);
    void startArtistRadioRequested(const QString &artistName);
    void trackFlagChanged(const Track &track, const QString &flag, bool on);
    void findFileRequested(const Track &track);
    void propertiesRequested(const Track &track);
    void trackRatingChanged(const Track &track, int rating0To100);
    void viewSettingsChanged();

protected:
    void changeEvent(QEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

private:
    void showHeaderMenu(const QPoint &pos);
    void showCellMenu(const QPoint &pos);
    void appendTableLayoutActions(QMenu &menu);
    QVector<Track> allTracksForContextMenu() const;
    QVector<Track> tracksForContextRow(int row) const;
    QVector<Track> tracksForActionRow(int row) const;
    QString singleVisibleArtistForContextMenu() const;
    void playAllTracks(const QVector<Track> &tracks);
    void reselectMarkedRows();
    void setCurrentTrackMarked(bool marked);
    void setHoveredRow(int row);
    void updateHoverFromCursor();
    std::shared_ptr<const ServiceRoutingTable> m_serviceRouting;
    QPixmap coverForRow(int row, const Track &track);
    void onArtworkReady(const QString &token, const ArtworkImage &image, quint64 generation);
    void onArtworkMissing(const QString &token, quint64 generation);
    void onExtensionCoverStored(const QString &mediaPath, const QString &refKey, const QString &albumKey);

    QPersistentModelIndex m_hoverRatingIndex;
    QSet<QString> m_markedTrackPaths;
    std::function<std::optional<bool>(const Track &, const QString &)> m_trackFlagResolver;
    std::function<void(const Track &, std::function<void(QImage)>)> m_extensionArtworkFetcher;
    QPointer<ArtworkCache> m_artworkCache;
    QHash<QString, QPixmap> m_localCoverCache;
    QSet<QString> m_pendingArtTokens;
    QSet<QString> m_missingArtTokens;
    QHash<QString, QVector<int>> m_artTokenRows;
    quint64 m_artGeneration = 0;
    int m_lastSortColumn = 0;
    Qt::SortOrder m_lastSortOrder = Qt::AscendingOrder;
    ResponsiveColumnLayout *m_columnLayout = nullptr;
    int m_hoveredRow = -1;
    bool m_queueIsPlaylistSourced = false;
    TrackTableChrome m_chrome = TrackTableChrome::Panel;
    bool m_autoHeightToRows = false;
};
