#pragma once

#include "core/ScanFile.h"
#include "core/Track.h"
#include "core/TrackFingerprint.h"
#include "domain/binding/FileContentProof.h"
#include "native/Signal.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/DirectoryWalker.h"
#include "domain/FilePlacements.h"

#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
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
        std::function<std::expected<QHash<QString, TrackFingerprint>, QString>()> loadFingerprints;
        std::function<std::expected<PlacementMap, QString>()> loadFilePlacements;
        struct ObservePlacements {
            muzaiten::domain::FileScanToken token;
            std::function<void(muzaiten::domain::binding::PlacementWalk)> completed;
            std::function<void(muzaiten::domain::binding::RootIdentity)> enumerated = {};
        };
        std::optional<ObservePlacements> observePlacements;
    };

    ScanPipeline(QString rootPath, int scanRootId,
                 QHash<QString, TrackFingerprint> fingerprints,
                 Options options);

    ScanPipeline(QString rootHint, QStringList fillPaths,
                 Options options);

    using FileReadList = std::vector<muzaiten::domain::PendingFileRead>;
    using PlacementLoader = std::function<std::expected<PlacementMap, QString>()>;
    using FileReadLoader = std::function<std::expected<FileReadList, QString>(const std::vector<std::string> &)>;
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

    muzaiten::native::Signal<QVector<Track>> enumeratedReady;
    muzaiten::native::Signal<QVector<Track>> batchReady;
    muzaiten::native::Signal<> fileScanStarted;
    muzaiten::native::Signal<ScanFileChanges> filePlacementsReady;
    muzaiten::native::Signal<muzaiten::domain::PendingFileRead, std::optional<ScanReadWitness>,
                             std::shared_ptr<const Track>,
                             std::shared_ptr<const muzaiten::domain::binding::FileContentProof>,
                             std::optional<muzaiten::domain::binding::RootIdentity>> fileReadReady;
    muzaiten::native::Signal<qint64, qint64, qint64, QString> progress;
    muzaiten::native::Signal<QStringList> missingReady;
    muzaiten::native::Signal<QStringList> presentReady;
    muzaiten::native::Signal<QString, bool> enumerationIncomplete;
    muzaiten::native::Signal<QString> fingerprintsUnavailable;
    muzaiten::native::Signal<qint64, qint64, qint64, bool> finished;

private:
    enum class Mode { Scan, Fill };

    void runScan();
    void runFill();
    qint64 deliverFilePlacements(std::string_view root, std::vector<DirectoryWalker::Found> &found,
        PlacementMap &unseen, bool incomplete, std::vector<std::string> &foreground,
        muzaiten::domain::binding::PlacementWalk *walk);
    qint64 processFileReads(FileReadList &files, qint64 enumerated = 0, qint64 overallTotal = 0,
        qint64 baseProcessed = 0, const QString &phase = {});
    FileReadLoader m_fileReads;
    std::shared_ptr<std::atomic_uint64_t> m_contentBudget;
    std::function<std::optional<Options::ObservePlacements>()> m_placementObserver;
    qint64 processPaths(const std::vector<std::string> &paths, qint64 enumerated, const QString &phase);
    bool acquireDelivery();
    bool drainDelivery();

    Mode m_mode = Mode::Scan;
    QString m_rootPath;
    int m_scanRootId = 0;
    QHash<QString, TrackFingerprint> m_fingerprints;
    QStringList m_fillPaths;
    Options m_options;
    std::atomic_bool m_cancel = false;
    muzaiten::native::AliveGuard m_alive;
};
