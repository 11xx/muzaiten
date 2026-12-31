#pragma once

#include "core/ScanFile.h"
#include "core/Track.h"
#include "core/TrackFingerprint.h"
#include "domain/FilePlacements.h"
#include "domain/binding/FileContentProof.h"
#include "native/Signal.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/DirectoryWalker.h"

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class ScanDelivery;

// Coordinates a fast, multi-threaded, cancellable library scan:
//   enumerate (DirectoryWalker) -> diff against DB fingerprints (skip unchanged)
//   -> parallel tag read + metadata-archive encode -> batched DB writes.
class ScanPipeline final {
public:
    enum class Profile { Background, Balanced, Turbo };

    using PlacementMap = std::unordered_map<std::string, ScanFileState>;

    struct Options {
        int walkerThreads = 0;
        int tagThreads = 0;
        int batchSize = 256;
        int placeholderBatchSize = 512;
        bool lowPriority = true;
        bool forceFullRescan = false;
        bool guessPlaceholders = false;
        Profile profile = Profile::Balanced;
        std::vector<std::string> excludedDirectories = muzaiten::scanner::defaultExcludedDirectories();
        std::shared_ptr<ScanDelivery> delivery;
        std::function<std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string>()> loadFingerprints;
        std::function<std::expected<PlacementMap, std::string>()> loadFilePlacements;
        struct ObservePlacements {
            muzaiten::domain::FileScanToken token;
            std::function<void(muzaiten::domain::binding::PlacementWalk)> completed;
            std::function<void(muzaiten::domain::binding::RootIdentity)> enumerated = {};
        };
        std::optional<ObservePlacements> observePlacements;
    };

    ScanPipeline(std::string rootPath, int scanRootId,
                 std::unordered_map<std::string, TrackFingerprint> fingerprints,
                 Options options);

    ScanPipeline(std::string rootHint, std::vector<std::string> fillPaths,
                 Options options);

    using FileReadList = std::vector<muzaiten::domain::PendingFileRead>;
    using PlacementLoader = std::function<std::expected<PlacementMap, std::string>()>;
    using FileReadLoader = std::function<std::expected<FileReadList, std::string>(const std::vector<std::string> &)>;
    void selectFilePlacements(PlacementLoader placements, FileReadLoader foreground);
    void selectPlacementObserver(std::function<std::optional<Options::ObservePlacements>()> observer)
    {
        m_placementObserver = std::move(observer);
    }
    void selectContentBudget(std::shared_ptr<std::atomic_uint64_t> budget) { m_contentBudget = std::move(budget); }
    void selectFileFill(FileReadLoader fill);

    int scanRootId() const { return m_scanRootId; }

    void run();
    void cancel();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<std::vector<Track>> enumeratedReady;
    muzaiten::native::Signal<std::vector<Track>> batchReady;
    muzaiten::native::Signal<> fileScanStarted;
    muzaiten::native::Signal<ScanFileChanges> filePlacementsReady;
    muzaiten::native::Signal<muzaiten::domain::PendingFileRead, std::optional<ScanReadWitness>,
                             std::shared_ptr<const Track>,
                             std::shared_ptr<const muzaiten::domain::binding::FileContentProof>,
                             std::optional<muzaiten::domain::binding::RootIdentity>> fileReadReady;
    // The file could not be opened, so nothing is known about its content.
    // Runs on the producer thread and takes no delivery slot.
    muzaiten::native::Signal<muzaiten::domain::PendingFileRead> fileUnread;
    muzaiten::native::Signal<std::int64_t, std::int64_t, std::int64_t, std::string> progress;
    muzaiten::native::Signal<std::vector<std::string>> missingReady;
    muzaiten::native::Signal<std::vector<std::string>> presentReady;
    muzaiten::native::Signal<std::string, bool> enumerationIncomplete;
    muzaiten::native::Signal<std::string> fingerprintsUnavailable;
    muzaiten::native::Signal<std::int64_t, std::int64_t, std::int64_t, bool> finished;

private:
    enum class Mode { Scan, Fill };

    void runScan();
    void runFill();
    std::int64_t deliverFilePlacements(std::string_view root, std::vector<DirectoryWalker::Found> &found,
        PlacementMap &unseen, bool incomplete, std::vector<std::string> &foreground,
        muzaiten::domain::binding::PlacementWalk *walk);
    int readerThreads(const FileReadList &files) const;
    std::int64_t processFileReads(FileReadList &files, std::int64_t enumerated = 0, std::int64_t overallTotal = 0,
        std::int64_t baseProcessed = 0, const std::string &phase = {});
    FileReadLoader m_fileReads;
    std::shared_ptr<std::atomic_uint64_t> m_contentBudget;
    std::function<std::optional<Options::ObservePlacements>()> m_placementObserver;
    std::int64_t processPaths(const std::vector<std::string> &paths, std::int64_t enumerated, const std::string &phase);
    bool acquireDelivery();
    bool drainDelivery();

    Mode m_mode = Mode::Scan;
    std::string m_rootPath;
    int m_scanRootId = 0;
    std::unordered_map<std::string, TrackFingerprint> m_fingerprints;
    std::vector<std::string> m_fillPaths;
    Options m_options;
    std::atomic_bool m_cancel = false;
    muzaiten::native::AliveGuard m_alive;
};
