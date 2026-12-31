#pragma once

#include "core/ScanRoot.h"
#include "core/Track.h"
#include "core/TrackFingerprint.h"
#include "native/Signal.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class ScanDelivery;
class ScanPipeline;

// Reads and commits for a single selected scan store. The root and the paths
// within it locate files. They do not assign identities to music or occurrences.
class ScanStore {
public:
    enum class Kind { Directory, MetadataFill };
    struct Run {
        std::uint64_t id;
        Kind kind;
        std::string rootPath;
        int rootId;
        std::string priorityDirectory;
    };

    ScanStore() = default;
    virtual ~ScanStore() = default;

    ScanStore(const ScanStore &) = delete;
    ScanStore &operator=(const ScanStore &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    virtual std::vector<ScanRoot> enabledRoots() const = 0;
    // Paths under the excluded roots do not count towards the limit. An included
    // root inside an excluded one is read all the same.
    virtual std::vector<std::string> pendingPaths(const std::string &directory, int limit,
        const std::vector<std::string> &excludedRoots, const std::vector<std::string> &includedRoots) const = 0;
    virtual int pendingCount() const = 0;
    virtual void clearPendingFill(std::function<void(bool ok, std::string error)> done) { if (done) done(true, {}); }
    // Called on the producer thread. Open any thread-local reader there.
    virtual std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> fingerprints(
        const std::string &root) const = 0;

    virtual bool ownsFilePlacements() const { return false; }
    virtual std::int64_t committedCaptures(std::uint64_t) const { return 0; }
    virtual std::int64_t deferredCaptures(std::uint64_t) const { return 0; }
    virtual void cancelRun(std::uint64_t) {}
    virtual void beginSession() = 0;
    virtual void endSession() = 0;
    Run attach(ScanPipeline *pipeline, Kind kind, const std::string &rootPath, int rootId,
               const std::shared_ptr<ScanDelivery> &delivery, const std::string &priorityDirectory = {});
    virtual void configurePipeline(ScanPipeline *, const Run &, const std::shared_ptr<ScanDelivery> &) {}

    // Submissions run on the producer thread and enqueue work on the selected
    // store. A refusal emits failed and closes the gate before releasing its slot.
    virtual void submitPlaceholders(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) = 0;
    virtual void submitTracks(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) = 0;
    virtual void submitMissing(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) = 0;
    virtual void submitPresent(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) = 0;

    // After a complete directory scan, reconcile dependent views from committed
    // evidence before the root stamp and finished receipt.
    virtual void reconcileAvailability(const Run &, const std::shared_ptr<ScanDelivery> &) {}
    virtual void stampRoot(const Run &run, std::string error, ScanRootAvailability availability) = 0;
    // Whether the last directory walk found more changes than it can certify.
    // Its files are committed, and another walk can certify the directory.
    virtual bool walkNeedsRecheck() const { return false; }
    // On the owner thread, after preceding writes and their receipts settle.
    virtual void settleBindings(std::uint64_t, bool, std::function<void()> done) { done(); }
    virtual void whenCommitted(std::function<void()> done) = 0;
    virtual void shutdown() = 0;
    virtual bool isStopped() const = 0;

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<std::uint64_t, std::size_t> placeholdersCommitted;
    muzaiten::native::Signal<std::uint64_t, std::vector<Track>> tracksCommitted;
    muzaiten::native::Signal<std::vector<std::string>> missingCommitted;
    muzaiten::native::Signal<std::vector<std::string>> presentCommitted;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<std::uint64_t, std::string> failed;
    muzaiten::native::Signal<std::string> bindingNotice;

protected:
    void invalidateAlive() noexcept { m_alive.invalidate(); }

private:
    std::uint64_t m_lastRun = 0;
    muzaiten::native::AliveGuard m_alive;
};
