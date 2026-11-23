#pragma once
#include <QObject>
#include <QVector>
#include "core/Track.h"
#include "runtime/LibraryReader.h"
class MainWindow;
class QMenu;
class RatingSyncController final : public QObject {
public:
    explicit RatingSyncController(MainWindow &window);
    ~RatingSyncController() override;
    void presentTrack(const Track &track);
    void appendTrackPersonalMenu(QMenu &menu, const Track &track);
    void appendReleaseRatingMenu(QMenu &menu, const QString &release, const QString &title);
    void applyReleaseRating(const QString &release, int rating);
    void applyTrackRating(const Track &, int, const QString &);
    void startRatingTagSync(const QVector<Track> &, int);
    void schedulePendingRatingTagSync();
    void syncCurrentTrackRatingTags();
    void syncCurrentArtistRatingTags();
    void syncAllSavedRatingTags();
    void retryPendingRatingTags();
    void reviewFileRatings(const Track &track);
    void applyAlbumRating(const QString &, const QString &, int);
private:
    using Snapshot = LibraryReader::PersonalAnnotations;
    void appendPreferenceActions(QMenu &, const Track &, const Snapshot &, bool player);
    void inspect(Track track, Snapshot snapshot);
    void save(Track track, const Snapshot &snapshot, const QString &preference, int rating,
        const QString &source = {}, bool player = false);
    void applyCoreRating(Track track, QString subject, int rating, const QString &source);
    MainWindow &m_window;
    Track m_presentedTrack;
    Async::Revision m_playerRead = 0;
};
