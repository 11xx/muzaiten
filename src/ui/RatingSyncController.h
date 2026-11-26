#pragma once
#include <QObject>
#include <QVector>
#include <memory>
#include <optional>
#include "core/Album.h"
#include "core/Track.h"
#include "runtime/LibraryReader.h"
class MainWindow;
class QMenu;
class RatingSyncController final : public QObject {
    Q_OBJECT
public:
    explicit RatingSyncController(MainWindow &window);
    ~RatingSyncController() override;
    void presentTrack(const Track &track);
    void appendTrackPersonalMenu(QMenu &menu, const Track &track);
    void appendReleaseRatingMenu(QMenu &menu, const QString &release, const QString &title);
    void applyReleaseRating(const QString &release, int rating);
    void applyTrackRating(const Track &, int, const QString &);
    void flushPendingEdits(bool forShutdown = false);
    void setEditDebounceMs(int ms);
    int editDebounceMs() const { return m_debounceMs; }
    bool hasPendingEdits() const;
    void applyOptimisticRating(Track &track) const;
    void applyOptimisticRatings(QVector<Track> &tracks) const;
    void applyOptimisticReleaseRatings(QVector<Album> &albums) const;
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
    enum class EditKind;
    struct EditKey;
    struct PendingValue;
    struct PendingState;
    void presentTrackInternal(const Track &track, bool keepExistingControls);
    void applyPresentedControls();
    void appendPreferenceActions(QMenu &, const Track &, const Snapshot &, bool player);
    void inspect(Track track, Snapshot snapshot);
    void save(Track track, const Snapshot &snapshot, const QString &preference, int rating,
        const QString &source = {}, bool player = false);
    void applyCoreRating(Track track, QString subject, int rating, const QString &source);
    void enqueueEdit(Track track, const QString &subject, bool isPreference, bool isRelease,
        const QString &preference, int rating, const QString &source,
        std::optional<Snapshot> snapshot = {}, bool forceImmediate = false);
    void applyViews(const Track &target, const EditKey &key, const PendingValue &value,
        bool releaseFlag, bool persistSearchCache = false);
    void cleanupAndErase(const EditKey &key);
    void enqueueReady(const EditKey &key);
    void pumpReadyQueue();
    void dispatchEdit(const EditKey &key, bool immediateRead);
    MainWindow &m_window;
    Track m_presentedTrack;
    std::optional<Snapshot> m_presentedSnapshot;
    Async::Revision m_playerRead = 0;
    int m_debounceMs = 400;
    std::unique_ptr<PendingState> m_pending;
};
