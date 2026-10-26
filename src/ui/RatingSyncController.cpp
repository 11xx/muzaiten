#include "ui/RatingSyncController.h"
#include "ui/MainWindow.h"
#include "app/AppCore.h"
#include "runtime/CoreClient.h"
#include "runtime/RatingSyncService.h"
#include "ui/TrackTable.h"
#include "ui/PlaylistView.h"
#include "ui/MusicExplorerView.h"
#include "ui/QueueStore.h"
#include <QStatusBar>

RatingSyncController::RatingSyncController(MainWindow &window) : QObject(&window), m_window(window)
{
    connect(m_window.m_core, &CoreClient::ratingChanged, this, [this](const QString &path, int rating, bool hasUserRating) {
        m_window.m_trackTable->updateTrackRating(path, rating, hasUserRating);
        m_window.m_queueStore->updateTrackRating(path, rating, hasUserRating);
        if (m_window.m_playlistView) m_window.m_playlistView->updateTrackRating(path, rating);
        if (m_window.m_musicExplorerView) m_window.m_musicExplorerView->refreshExpandedTracks();
        m_window.refreshAlbumGrid();
    });
    connect(m_window.m_core, &CoreClient::albumRatingChanged, this, [this] { m_window.refreshAlbumGrid(); });
    connect(m_window.m_core, &CoreClient::ratingProgress, this, [this](int checked, int total) {
        m_window.statusBar()->showMessage(QStringLiteral("Rating tag sync: %1 / %2 checked").arg(checked).arg(total));
    });
    connect(m_window.m_core, &CoreClient::ratingFinished, this, [this](const RatingTagSyncSummary &summary, const QString &error) {
        m_window.statusBar()->showMessage(!error.isEmpty() ? error : QStringLiteral("Rating tag sync complete: %1 written, %2 no writable path, %3 failed")
            .arg(summary.written).arg(summary.noWritablePath).arg(summary.failed), 10000);
    });
}
RatingSyncController::~RatingSyncController() = default;
void RatingSyncController::applyTrackRating(const Track &track, int rating, const QString &source)
{
    m_window.m_core->post([track, rating, source](AppCore &core) { core.ratingSyncService()->applyTrackRating(track, rating, source); });
}
void RatingSyncController::startRatingTagSync(const QVector<Track> &tracks, int scope)
{
    m_window.m_core->post([tracks, scope](AppCore &core) { core.ratingSyncService()->start(tracks, static_cast<RatingTagSyncRequest::Scope>(scope)); });
}
void RatingSyncController::schedulePendingRatingTagSync()
{
    m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->schedulePending(); });
}
void RatingSyncController::syncCurrentTrackRatingTags()
{
    m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->syncCurrentTrack(); });
}
void RatingSyncController::syncCurrentArtistRatingTags()
{
    const auto artist = m_window.m_currentArtist;
    m_window.m_core->post([artist](AppCore &core) { core.ratingSyncService()->syncArtist(artist); });
}
void RatingSyncController::syncAllSavedRatingTags() { m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->syncAll(); }); }
void RatingSyncController::retryPendingRatingTags() { m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->retryPending(); }); }
void RatingSyncController::applyAlbumRating(const QString &artist, const QString &album, int rating)
{
    m_window.m_core->post([artist, album, rating](AppCore &core) { core.ratingSyncService()->applyAlbumRating(artist, album, rating); });
}
