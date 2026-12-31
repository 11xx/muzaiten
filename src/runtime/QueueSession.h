#pragma once

#include "core/AsyncResult.h"
#include "core/QueuePlaylistDiff.h"
#include "domain/DomainCommands.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
    void setCoreSourceDirectories(const std::vector<ScanRoot> &roots);
    void setExtensionTrackHydrator(std::function<void(std::vector<Track> &)> hydrate,
                                   std::function<void()> onRestored = {});
    std::string corePlaybackPath(const Track &track) const;
    // Finds the files of queue rows that Core could not place when it restored them.
    void locateQueueFiles();
    static muzaiten::native::Json snapshotTrackToJson(const Track &track, bool core, bool includeListingIdentity = false);
    static Track snapshotTrackFromJson(const muzaiten::native::Json &object);
    static void hydrateListingIdentity(const muzaiten::domain::CoreStore &core,
                                       const ServiceRoutingTable &routing, Track &track);

    std::string queueId() const { return m_queueId; }
    std::string sourceKind() const { return m_queueSourceKind; }
    std::int64_t sourcePlaylistId() const { return m_queueSourcePlaylistId; }
    std::string sourcePlaylistCoreId() const { return m_queueSourcePlaylistCoreId; }
    std::string sourceName() const { return m_queueSourceName; }
    void setQueueIdentity(const std::string &id, const std::string &kind = "queue",
                          std::int64_t playlistId = 0, const std::string &name = {}, const std::string &coreId = {},
                          bool preserveGenerated = false);
    using PlaylistLinks = std::unordered_map<std::string, std::string>; // Queue occurrence to backing playlist occurrence.
    const PlaylistLinks &playlistLinks() const { return m_playlistLinks; }
    void setPlaylistLinks(PlaylistLinks links);
    // Entries of the backing playlist that had no song to load into the queue. A save keeps them.
    const std::set<std::string> &playlistLeftOut() const { return m_playlistLeftOut; }
    void setPlaylistLeftOut(std::set<std::string> entries);
    // What Core was last given for each song of the current queue, by queue
    // occurrence. A save encodes and looks up only the songs that changed.
    struct SavedCoreRows {
        struct Row {
            std::size_t source; // Hash of everything the row was built from.
            muzaiten::musicdata::Bytes body;
            muzaiten::musicdata::Bytes privateHints;
        };
        std::unordered_map<std::string, Row> rows;
        std::uint64_t built = 0;
        std::uint64_t lookups = 0;
    };
    const SavedCoreRows &savedCoreRows() const { return m_savedCoreRows; }
    void setBasePlaylistTracks(const std::vector<Track> &tracks);
    const std::vector<Track> &basePlaylistTracks() const { return m_basePlaylistTracks; }
    const std::unordered_set<std::string> &ephemeralOccurrenceIds() const { return m_ephemeralOccurrenceIds; }
    const std::unordered_set<std::string> &generatedOccurrenceIds() const { return m_generatedIds; }
    std::string autoplayRun() const { return m_autoplayRun; }
    void beginGeneratedBatch(const std::string &via, bool newRun = false);
    void resetAutoplayRun();
    std::optional<muzaiten::domain::EntryProvenanceInput> entryProvenanceForTrack(const Track &track) const;
    std::optional<muzaiten::domain::EntryProvenanceInput> queueEntryProvenanceForTrack(const Track &track) const;
    static bool isValidEntryRunId(const std::string &run);
    static bool isValidEntryVia(const std::string &via);
    std::string observedId() const;
    bool hasObservedLink() const { return m_observed.is_object() && !m_observed.empty(); }
    struct RadioRollbackStash {
        std::string queueId;
        std::string sourceKind = "queue";
        std::int64_t sourcePlaylistId = 0;
        std::string sourceName;
        std::string sourcePlaylistCoreId;
        PlaylistSyncMode playlistSyncMode = PlaylistSyncMode::Staged;
        PlaylistLinks playlistLinks;
        std::set<std::string> playlistLeftOut;
        std::vector<Track> basePlaylistTracks;
        std::unordered_set<std::string> ephemeralOccurrenceIds;
        std::unordered_set<std::string> explicitEphemeralIds;
        std::unordered_set<std::string> generatedIds;
        std::string autoplayRun;
        std::string autoplayVia;
        std::unordered_map<std::string, std::pair<std::string, std::string>> generatedProvenance;
        muzaiten::native::Json observed = muzaiten::native::Json::object();
        muzaiten::native::Json savedObserved = muzaiten::native::Json::object();
        bool hadObservedLink = false;
    };
    RadioRollbackStash captureRadioRollbackStash();
    void restoreRadioRollbackStash(const RadioRollbackStash &stash);
    bool commitDetachedObservedStash(const muzaiten::native::Json &stashedObserved,
                                     bool removeObservedSetting = false);
    // Save the linked draft while the queue still describes the user's edits.
    bool detachObservedQueue();
    void linkObserved(const muzaiten::native::Json &record, const std::vector<std::string> &occurrenceKeys,
                      const std::vector<std::ptrdiff_t> &sourceRows = {}, bool exactOccurrences = false);
    std::string appendObservedPage(const ObservedPlaylists &store, const std::string &id, const std::string &revision,
                                   muzaiten::native::Json page, const std::vector<std::string> &addedIds,
                                   const std::vector<std::ptrdiff_t> &sourceRows);
    void markGenerated(const std::vector<std::string> &addedIds);
    void markDetours(const std::vector<std::string> &addedIds);
    muzaiten::native::Json observedDiff(const ObservedPlaylists &store, const muzaiten::native::Json &args, const std::string &actor = {});
    struct PlaylistRevision {
        std::string label;
        std::vector<Track> tracks;
    };
    const std::vector<PlaylistRevision> &playlistRevisions() const { return m_playlistRevisions; }
    PlaylistSyncMode playlistSyncMode() const { return m_playlistSyncMode; }
    void setPlaylistSyncMode(PlaylistSyncMode mode);
    struct PlaylistDiffPrecondition {
        std::optional<Async::Revision> expectedQueueRevision;
        std::optional<Async::Revision> expectedPlaylistRevision;
        // The revision that Core storage gave the playlist the listener saw.
        std::optional<std::string> storedRevision = {};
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
    // Core storage saves after the call returns, all changes or none. `done` then
    // gets an empty text, or the reason of a refusal, which otherwise goes to
    // `failed`. A refusal is outdated when the playlist had changed meanwhile.
    // `entries` is the saved order of the playlist.
    // The older storage has finished on return and does not call it.
    using PlaylistSaveDone = std::function<void(const std::string &error, bool outdated,
                                                const std::vector<std::string> &entries)>;
    bool applyTracksToBackingPlaylist(const std::vector<Track> &targetTracks, const std::string &revisionLabel = {},
                                      PlaylistSaveDone done = {}, std::optional<std::string> storedRevision = {});
    PreconditionStatus applyTracksToBackingPlaylistFenced(const std::vector<Track> &targetTracks,
                                                          const PlaylistDiffPrecondition &precondition,
                                                          const std::string &revisionLabel = {},
                                                          PlaylistSaveDone done = {});
    bool forkQueueAsNewPlaylist(const std::string &name, const std::vector<Track> &tracks);
    void resetQueueToBasePlaylist();
    PreconditionStatus resetQueueToBasePlaylistFenced(const PlaylistDiffPrecondition &precondition,
                                                      const std::string &actorId = {});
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
    muzaiten::native::Json queueSnapshotObject(const std::string &, const std::string & = {}) const;
    muzaiten::native::Json loadQueueSnapshotsRoot() const;
    static muzaiten::domain::CoreResult<muzaiten::native::Json> snapshotSummaries(const muzaiten::domain::CoreStore &);
    bool loadSnapshotTracks(muzaiten::native::Json &snapshot) const;
    bool requestCoreSnapshots();
    muzaiten::native::Signal<std::shared_ptr<const muzaiten::native::Json>> coreSnapshotsReady;
    void saveQueueSnapshotsRoot(const muzaiten::native::Json &);
    muzaiten::native::Json queueSnapshotByKey(const std::string &) const;
    int savedQueueLimitSetting() const;
    int radioSavedQueueLimitSetting() const;
    bool savedQueueUnlimitedSetting() const;
    bool radioSavedQueueUnlimitedSetting() const;
    void ensureCurrentQueueIdentity();
    bool currentQueueBacklogEligible() const;
    muzaiten::native::Json captureCurrentQueueSnapshot(const std::string &source = {});
    void pushQueueSnapshotToBacklog(const muzaiten::native::Json &snapshot);
    void pushCurrentQueueToBacklog(const std::string &, const std::string & = {});
    void snapshotCurrentQueueAsPrevious(const std::string & = {});
    void markQueueAsSpontaneous(const std::string &id = {}, bool preserveGenerated = true);
    void setServiceRoutingProvider(std::function<std::shared_ptr<const ServiceRoutingTable>()> routing)
    { m_serviceRouting = std::move(routing); }
    void serviceRoutingChanged();
    int mergeSnapshot(const muzaiten::native::Json &snapshot, const std::string &actorId);
    std::vector<std::string> enqueueEphemeral(std::vector<Track> tracks, bool playNext, const std::string &actorId);
    // Returns false when nothing was restored and the current queue stays.
    bool restoreSnapshot(const muzaiten::native::Json &snapshot, const std::string &snapshotKey, int playIndex);
    int removeSnapshots(const std::vector<std::string> &keys);
    void applySavedQueueLimits(bool regularUnlimited, bool radioUnlimited,
                               int regularLimit = 15, int radioLimit = 15);
    void saveCurrentQueueAs(const std::string &name);
    muzaiten::native::Signal<const std::string &> failed;
    muzaiten::native::Signal<> sourceChanged;
    muzaiten::native::Signal<> autoplayRunChanged;
    muzaiten::native::Signal<> snapshotsChanged;
    muzaiten::native::Signal<> playlistItemsChanged;

private:
    void finishExtensionEnqueue(const muzaiten::domain::CoreCommandOutcome *outcome,
                               bool playNext, const std::string &admittedKey, std::uint64_t admittedRevision);
    void syncQueueIdentity();
    void refreshCoreSnapshots();
    bool submitCore(muzaiten::domain::CoreCommand command, bool current = false);
    void saveCoreQueueState();
    void restoreEphemeralIds(const muzaiten::native::Json &ids, const muzaiten::native::Json &generated,
                             const std::string &autoplayRun = {}, const std::string &autoplayVia = {},
                             const muzaiten::native::Json *generatedProvenance = nullptr);
    void writeGeneratedProvenance(muzaiten::native::Json &target, const muzaiten::native::Json &generated) const;
    void saveCoreEphemeralIds();
    void syncObservedQueue(std::ptrdiff_t skipStart = 0, std::ptrdiff_t skipCount = 0);
    void restoreObservedQueue();
    void saveObservedQueue();
    void unlinkObservedQueue();
    void projectObservedQueue(const std::string &actor);
    void prepareQueueForTrackAddition(const std::vector<Track> &tracks);
    void prepareQueueForLibraryInjection(const Track &track);
    std::string currentQueueStructureFingerprint() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    PlayerCore &m_player;
    Database &m_database;
    PlaylistDatabase &m_playlists;
    const bool m_legacyPlaylists;
    SettingsStore &m_state;
    muzaiten::native::NativeTimer m_saveTimer;
    std::string m_queueId;
    std::string m_queueSourceKind = "queue";
    std::int64_t m_queueSourcePlaylistId = 0;
    std::string m_queueSourceName;
    std::string m_queueSourcePlaylistCoreId;
    muzaiten::domain::DomainCoordinator *m_core = nullptr;
    struct SnapshotRead;
    bool m_coreSnapshotsRequested = false;
    bool m_coreSnapshotReading = false;
    bool m_coreSnapshotsEmpty = false;
    struct HydratedSnapshotCache {
        std::string fingerprint;
        muzaiten::native::Json tracks = muzaiten::native::Json::array();
        bool hasExtensionTracks = false;
    };
    std::unordered_map<std::string, HydratedSnapshotCache> m_hydratedSnapshots;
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
    std::unordered_set<std::string> m_knownCoreOccurrences;
    SavedCoreRows m_savedCoreRows;
    int m_pendingExtensionEnqueues = 0;
    bool m_deferredQueueSave = false;
    bool m_coreSnapshotRefreshPending = false;
    bool m_refreshStopped = false;
    bool m_restored = false;
    bool m_suppressPlaylistMirror = false;
    PlaylistSyncMode m_playlistSyncMode = PlaylistSyncMode::Staged;
    Async::Revision m_playlistRevision = 1;
    PlaylistLinks m_playlistLinks;
    std::set<std::string> m_playlistLeftOut;
    bool m_playlistSaving = false;
    std::vector<Track> m_basePlaylistTracks;
    std::unordered_set<std::string> m_ephemeralOccurrenceIds;
    std::unordered_set<std::string> m_explicitEphemeralIds;
    std::unordered_set<std::string> m_generatedIds;
    std::string m_autoplayRun;
    std::string m_autoplayVia;
    std::unordered_map<std::string, std::pair<std::string, std::string>> m_generatedProvenance;
    muzaiten::native::Json m_observed = muzaiten::native::Json::object();
    muzaiten::native::Json m_savedObserved = muzaiten::native::Json::object();
    std::string m_savedEphemeralJson;
    // What belonged to a queue that was just emptied. Undo brings its rows back.
    std::optional<RadioRollbackStash> m_clearedQueue;
    bool restoreClearedQueue();
    std::vector<std::string> m_pendingEphemeralPaths;
    std::vector<PlaylistRevision> m_playlistRevisions;
    std::unordered_map<std::int64_t, ExtensionSuppliedDisplay> m_legacyExtensionSuppliedDisplay;
    // Empty until the first successful load or admitted structural save.
    std::string m_savedStructureFingerprint;
    std::function<std::shared_ptr<const ServiceRoutingTable>()> m_serviceRouting;
    std::function<void(std::vector<Track> &)> m_extensionTrackHydrator;
    std::function<void()> m_extensionQueueRestored;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
