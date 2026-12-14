#pragma once

#include "core/ScanFile.h"
#include "core/Track.h"
#include "core/TrackFingerprint.h"
#include "domain/binding/FileContentProof.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/DirectoryWalker.h"
#include "domain/FilePlacements.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class ScanDelivery;

// Coordinates a fast, multi-threaded, cancellable library scan:
//   enumerate (DirectoryWalker) -> diff against DB fingerprints (skip unchanged)
//   -> parallel tag read + metadata-archive encode -> batched DB writes.
// Lives on its own control thread and owns no database connection: the
// selected store commits the emitted batches.
class ScanPipeline final : public QObject {
    Q_OBJECT

public:
    // Burst posture for the adaptive tag-reader. Background stays gentle; Balanced
    // ramps to the disk-appropriate thread count; Turbo over-provisions for SSDs.
    // All three back off automatically when per-file read latency climbs.
    enum class Profile { Background, Balanced, Turbo };

    using PlacementMap = std::unordered_map<std::string, ScanFileState>;

    struct Options {
        int walkerThreads = 0;   // 0 => auto from disk type
        int tagThreads = 0;      // 0 => auto from disk type
        int batchSize = 256;
        // New-file placeholders per enumeratedReady chunk, separate from the
        // tag batch size; values below 1 mean 1.
        int placeholderBatchSize = 512;
        bool lowPriority = true;
        bool forceFullRescan = false;  // ignore fingerprint skip, re-read everything
        bool guessPlaceholders = false;  // fill placeholder artist/album/title from the path
        Profile profile = Profile::Balanced;
        std::vector<std::string> excludedDirectories = muzaiten::scanner::defaultExcludedDirectories();
        // When set, each emitted batch waits
        // for the receiver's release of the previous one; tag reads wait for
        // the last placeholder chunk and finished for the last release. A
        // closed gate ends the run as canceled. Null emits unacknowledged.
        std::shared_ptr<ScanDelivery> delivery;
        // When set, the scan reads its fingerprints with this on the scan
        // thread before enumerating, replacing the constructor's map. A
        // failure emits fingerprintsUnavailable and ends the run canceled
        // without touching the filesystem.
        std::function<std::expected<QHash<QString, TrackFingerprint>, QString>()> loadFingerprints;
        // Selects directory enumeration with private placement deltas. The
        // producer opens one snapshot of the selected root and uses paths
        // relative to it. Requires a delivery gate.
        std::function<std::expected<PlacementMap, QString>()> loadFilePlacements;
        struct ObservePlacements {
            muzaiten::domain::FileScanToken token;
            std::function<void(muzaiten::domain::binding::PlacementWalk)> completed;
            std::function<void(muzaiten::domain::binding::RootIdentity)> enumerated = {};
        };
        // The receiver commits each batch for this token before releasing it.
        // The callback runs on the producer thread after complete delivery.
        std::optional<ObservePlacements> observePlacements;
    };

    // fingerprints is path -> {mtime,size,metadataScanned} of known tracks under
    // root; placeholders (metadataScanned == false) are always re-read.
    ScanPipeline(QString rootPath, int scanRootId,
                 QHash<QString, TrackFingerprint> fingerprints,
                 Options options, QObject *parent = nullptr);

    // Fill-only mode: read tags for an explicit set of paths (no enumeration, no
    // missing detection). Used to lazily fill placeholder rows in the background.
    // rootHint is used only for disk-type detection / thread sizing.
    ScanPipeline(QString rootHint, QStringList fillPaths,
                 Options options, QObject *parent = nullptr);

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

public slots:
    void run();
    void cancel();

signals:
    // Path-derived rows for brand-new files, emitted in chunks of at most
    // placeholderBatchSize after enumeration and before the tag read, so the
    // directory/file view can show them immediately. With a delivery gate each
    // chunk waits for the previous one's release, like batchReady.
    void enumeratedReady(QVector<Track> placeholders);
    void batchReady(QVector<Track> tracks);
    void fileScanStarted();
    void filePlacementsReady(ScanFileChanges changes);
    void fileReadReady(muzaiten::domain::PendingFileRead file, std::optional<ScanReadWitness> witness,
        std::shared_ptr<const Track> track, std::shared_ptr<const muzaiten::domain::binding::FileContentProof> content,
        std::optional<muzaiten::domain::binding::RootIdentity> rootIdentity);
    void progress(qint64 enumerated, qint64 toProcess, qint64 processed, QString phase);
    void missingReady(QStringList paths);
    void presentReady(QStringList paths);
    void enumerationIncomplete(QString reason, bool rootUnavailable = false);
    void fingerprintsUnavailable(QString error);
    void finished(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled);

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
};
