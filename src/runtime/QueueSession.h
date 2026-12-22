#pragma once
#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QVector>
#include "core/AsyncResult.h"
#include "core/QueuePlaylistDiff.h"
#include "domain/DomainCommands.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"
#include <vector>

namespace muzaiten::domain { class DomainCoordinator; }
class Database;
class PlayerCore;
class PlaylistDatabase;
class SettingsStore;
class ObservedPlaylists;
struct Track;
struct ScanRoot;
class ServiceRoutingTable;
namespace muzaiten::domain { class CoreStore; }

class QueueSession final {
public:
    explicit QueueSession(PlayerCore &player, Database &database, PlaylistDatabase &playlists,
                          SettingsStore &state, bool legacyPlaylists = true);
    ~QueueSession();

    QueueSession(const QueueSession &) = delete;
    QueueSession &operator=(const QueueSession &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    void bindCore(muzaiten::domain::DomainCoordinator &owner);
    void setCoreSourceDirectories(const QVector<ScanRoot> &roots);
    void setExtensionTrackHydrator(std::function<void(QVector<Track> &)> hydrate,
                                   std::function<void()> onRestored = {});
    QString corePlaybackPath(const Track &track) const;
    static muzaiten::native::Json snapshotTrackToJson(const Track &track, bool core, bool includeListingIdentity = false);
    static Track snapshotTrackFromJson(const muzaiten::native::Json &object);
    static void hydrateListingIdentity(const muzaiten::domain::CoreStore &core,
                                       const ServiceRoutingTable &routing, Track &track);

    QString queueId() const { return m_queueId; }
    QString sourceKind() const { return m_queueSourceKind; }
    qint64 sourcePlaylistId() const { return m_queueSourcePlaylistId; }
    QString sourcePlaylistCoreId() const { return m_queueSourcePlaylistCoreId; }
    QString sourceName() const { return m_queueSourceName; }
    void setQueueIdentity(const QString &id, const QString &kind = QStringLiteral("queue"),
                          qint64 playlistId = 0, const QString &name = {}, const QString &coreId = {},
                          bool preserveGenerated = false);
    using PlaylistLinks = QHash<QString, QString>; // Queue occurrence to backing playlist occurrence.
    const PlaylistLinks &playlistLinks() const { return m_playlistLinks; }
    void setPlaylistLinks(PlaylistLinks links);
    void setBasePlaylistTracks(const QVector<Track> &tracks);
    const QVector<Track> &basePlaylistTracks() const { return m_basePlaylistTracks; }
    const QSet<QString> &ephemeralOccurrenceIds() const { return m_ephemeralOccurrenceIds; }
    const QSet<QString> &generatedOccurrenceIds() const { return m_generatedIds; }
    QString autoplayRun() const { return m_autoplayRun; }
    void beginGeneratedBatch(const QString &via, bool newRun = false);
    void resetAutoplayRun();
    std::optional<muzaiten::domain::EntryProvenanceInput> entryProvenanceForTrack(const Track &track) const;
    std::optional<muzaiten::domain::EntryProvenanceInput> queueEntryProvenanceForTrack(const Track &track) const;
    static bool isValidEntryRunId(const QString &run);
    static bool isValidEntryVia(const QString &via);
    QString observedId() const;
    bool hasObservedLink() const { return m_observed.is_object() && !m_observed.empty(); }
    // Save the linked draft while the queue still describes the user's edits.
    bool detachObservedQueue();
    void linkObserved(const muzaiten::native::Json &record, const QStringList &occurrenceKeys,
                      const QVector<qsizetype> &sourceRows = {}, bool exactOccurrences = false);
    QString appendObservedPage(const ObservedPlaylists &store, const QString &id, const QString &revision,
                               muzaiten::native::Json page, const QStringList &addedIds, const QVector<qsizetype> &sourceRows);
    void markGenerated(const QStringList &addedIds);
    void markDetours(const QStringList &addedIds);
    muzaiten::native::Json observedDiff(const ObservedPlaylists &store, const muzaiten::native::Json &args, const QString &actor = {});
    struct PlaylistRevision {
        QString label;
        QVector<Track> tracks;
    };
    const QVector<PlaylistRevision> &playlistRevisions() const { return m_playlistRevisions; }
    PlaylistSyncMode playlistSyncMode() const { return m_playlistSyncMode; }
    void setPlaylistSyncMode(PlaylistSyncMode mode);
    struct PlaylistDiffPrecondition {
        std::optional<Async::Revision> expectedQueueRevision;
        std::optional<Async::Revision> expectedPlaylistRevision;
    };
    enum class PreconditionStatus {
        Ok,
        StaleQueue,
        StalePlaylist,
        NotPlaylistSourced,
        Failed,
    };
    Async::Revision playlistRevision() const { return m_playlistRevision; }
    void bumpPlaylistRevision();
    QueuePlaylistDiffResult currentPlaylistDiff(bool includeEphemeral = false) const;
    bool applyTracksToBackingPlaylist(const QVector<Track> &targetTracks, const QString &revisionLabel = {});
    PreconditionStatus applyTracksToBackingPlaylistFenced(const QVector<Track> &targetTracks,
                                                          const PlaylistDiffPrecondition &precondition,
                                                          const QString &revisionLabel = {});
    bool forkQueueAsNewPlaylist(const QString &name, const QVector<Track> &tracks);
    void resetQueueToBasePlaylist();
    PreconditionStatus resetQueueToBasePlaylistFenced(const PlaylistDiffPrecondition &precondition,
                                                      const QString &actorId = {});
    void setPlaylistMirrorSuppressed(bool suppressed) { m_suppressPlaylistMirror = suppressed; }
    bool loadQueueState();
    void saveQueueState();
    void stopRefreshing();
    bool scheduleCoreSnapshotRefresh();
    bool coreSnapshotsLoaded() const { return m_coreSnapshotsLoaded; }
    std::uint64_t coreSnapshotRefreshCount() const { return m_coreSnapshotRefreshCount; }
    void flushCoreQueue(std::function<void(bool)> done);
    std::function<void(const muzaiten::domain::CoreCommandOutcome *)> beginExtensionEnqueue(bool playNext);
    void scheduleQueueStateSave(bool immediate = false, int delayMs = 500);
    muzaiten::native::Json queueSnapshotObject(const QString &, const QString & = {}) const;
    muzaiten::native::Json loadQueueSnapshotsRoot() const;
    void saveQueueSnapshotsRoot(const muzaiten::native::Json &);
    muzaiten::native::Json queueSnapshotByKey(const QString &) const;
    int savedQueueLimitSetting() const;
    int radioSavedQueueLimitSetting() const;
    bool savedQueueUnlimitedSetting() const;
    bool radioSavedQueueUnlimitedSetting() const;
    void ensureCurrentQueueIdentity();
    bool currentQueueBacklogEligible() const;
    muzaiten::native::Json captureCurrentQueueSnapshot(const QString &source = {});
    void pushQueueSnapshotToBacklog(const muzaiten::native::Json &snapshot);
    void pushCurrentQueueToBacklog(const QString &, const QString & = {});
    void snapshotCurrentQueueAsPrevious(const QString & = {});
    void markQueueAsSpontaneous(const QString &id = {}, bool preserveGenerated = true);
    void setServiceRoutingProvider(std::function<std::shared_ptr<const ServiceRoutingTable>()> routing)
    { m_serviceRouting = std::move(routing); }
    void serviceRoutingChanged();
    int mergeSnapshot(const muzaiten::native::Json &snapshot, const QString &actorId);
    QStringList enqueueEphemeral(QVector<Track> tracks, bool playNext, const QString &actorId);
    void restoreSnapshot(const muzaiten::native::Json &snapshot, const QString &snapshotKey, int playIndex);
    int removeSnapshots(const QStringList &keys);
    void applySavedQueueLimits(bool regularUnlimited, bool radioUnlimited,
                               int regularLimit = 15, int radioLimit = 15);
    void saveCurrentQueueAs(const QString &name);
    muzaiten::native::Signal<const QString &> failed;
    muzaiten::native::Signal<> sourceChanged;
    muzaiten::native::Signal<> autoplayRunChanged;
    muzaiten::native::Signal<> snapshotsChanged;
    muzaiten::native::Signal<> playlistItemsChanged;

private:
    void finishExtensionEnqueue(const muzaiten::domain::CoreCommandOutcome *outcome,
                               bool playNext, const QString &admittedKey, quint64 admittedRevision);
    void syncQueueIdentity();
    void refreshCoreSnapshots();
    bool submitCore(muzaiten::domain::CoreCommand command, bool current = false);
    void saveCoreQueueState();
    void restoreEphemeralIds(const muzaiten::native::Json &ids, const muzaiten::native::Json &generated,
                             const QString &autoplayRun = {}, const QString &autoplayVia = {},
                             const muzaiten::native::Json *generatedProvenance = nullptr);
    void writeGeneratedProvenance(muzaiten::native::Json &target, const muzaiten::native::Json &generated) const;
    void saveCoreEphemeralIds();
    void syncObservedQueue(qsizetype skipStart = 0, qsizetype skipCount = 0);
    void restoreObservedQueue();
    void saveObservedQueue();
    void unlinkObservedQueue();
    void projectObservedQueue(const QString &actor);
    void prepareQueueForTrackAddition(const QVector<Track> &tracks);
    void prepareQueueForLibraryInjection(const Track &track);
    QByteArray currentQueueStructureFingerprint() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    PlayerCore &m_player;
    Database &m_database;
    PlaylistDatabase &m_playlists;
    const bool m_legacyPlaylists;
    SettingsStore &m_state;
    muzaiten::native::NativeTimer m_saveTimer;
    QString m_queueId;
    QString m_queueSourceKind = QStringLiteral("queue");
    qint64 m_queueSourcePlaylistId = 0;
    QString m_queueSourceName;
    QString m_queueSourcePlaylistCoreId;
    muzaiten::domain::DomainCoordinator *m_core = nullptr;
    muzaiten::native::Json m_coreSnapshots = muzaiten::native::Json::object();
    struct HydratedSnapshotCache {
        QByteArray fingerprint;
        muzaiten::native::Json tracks = muzaiten::native::Json::array();
        bool hasExtensionTracks = false;
    };
    QHash<QString, HydratedSnapshotCache> m_hydratedSnapshots;
    std::optional<std::int64_t> m_hydratedSnapshotRevision;
    std::optional<bool> m_hydratedSnapshotPreferLocal;
    std::shared_ptr<const ServiceRoutingTable> m_hydratedSnapshotRouting;
    bool m_hydratedSnapshotHasExtensionTracks = false;
    bool m_coreSnapshotsLoaded = false;
    std::uint64_t m_coreSnapshotRefreshCount = 0;
    std::optional<std::vector<std::string>> m_coreSourceRoots;
    std::optional<std::pair<int, int>> m_coreCursor;
    std::uint64_t m_coreSaveSeq = 0;
    bool m_coreSaveFailed = false;
    QSet<QString> m_knownCoreOccurrences;
    int m_pendingExtensionEnqueues = 0;
    bool m_deferredQueueSave = false;
    bool m_coreSnapshotRefreshPending = false;
    bool m_refreshStopped = false;
    bool m_restored = false;
    bool m_suppressPlaylistMirror = false;
    PlaylistSyncMode m_playlistSyncMode = PlaylistSyncMode::Staged;
    Async::Revision m_playlistRevision = 1;
    PlaylistLinks m_playlistLinks;
    QVector<Track> m_basePlaylistTracks;
    QSet<QString> m_ephemeralOccurrenceIds;
    QSet<QString> m_explicitEphemeralIds;
    QSet<QString> m_generatedIds;
    QString m_autoplayRun;
    QString m_autoplayVia;
    QHash<QString, QPair<QString, QString>> m_generatedProvenance;
    muzaiten::native::Json m_observed = muzaiten::native::Json::object();
    muzaiten::native::Json m_savedObserved = muzaiten::native::Json::object();
    QString m_savedEphemeralJson;
    QStringList m_pendingEphemeralPaths;
    QVector<PlaylistRevision> m_playlistRevisions;
    QHash<qint64, ExtensionSuppliedDisplay> m_legacyExtensionSuppliedDisplay;
    // Empty until the first successful load or admitted structural save.
    QByteArray m_savedStructureFingerprint;
    std::function<std::shared_ptr<const ServiceRoutingTable>()> m_serviceRouting;
    std::function<void(QVector<Track> &)> m_extensionTrackHydrator;
    std::function<void()> m_extensionQueueRestored;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
