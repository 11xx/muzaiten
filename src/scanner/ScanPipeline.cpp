#include "scanner/ScanPipeline.h"

#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "fs/MediaProbe.h"
#include "scanner/DirectoryWalker.h"
#include "scanner/PathMetadataGuesser.h"
#include "scanner/ScanDelivery.h"
#include "scanner/TagReader.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>

#include <sys/resource.h>
#include <sys/stat.h>

namespace {

struct ThreadCounts {
    int walkers;
    int tags;
};

ThreadCounts resolveThreads(const QString &root, const ScanPipeline::Options &options)
{
    const int cores = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
    int walkers = options.walkerThreads;
    int tags = options.tagThreads;
    if (walkers > 0 && tags > 0) {
        return {walkers, tags};
    }

    // Network mounts start as conservatively as spinning disks: neither
    // rewards concurrent seeks, and the runtime latency controller raises
    // the worker count again when the medium turns out to be fast.
    if (MediaProbe::seekSensitive(MediaProbe::classify(root.toStdString()))) {
        if (walkers <= 0) {
            walkers = 2;
        }
        if (tags <= 0) {
            tags = 2;
        }
    } else {
        if (walkers <= 0) {
            walkers = std::clamp(cores / 2, 2, 8);
        }
        if (tags <= 0) {
            tags = std::clamp(cores, 2, 12);
        }
    }
    return {walkers, tags};
}

} // namespace

ScanPipeline::ScanPipeline(QString rootPath, int scanRootId,
                           QHash<QString, TrackFingerprint> fingerprints,
                           Options options)
    : m_rootPath(std::move(rootPath))
    , m_scanRootId(scanRootId)
    , m_fingerprints(std::move(fingerprints))
    , m_options(options)
{
}

ScanPipeline::ScanPipeline(QString rootHint, QStringList fillPaths,
                           Options options)
    : m_mode(Mode::Fill)
    , m_rootPath(std::move(rootHint))
    , m_fillPaths(std::move(fillPaths))
    , m_options(options)
{
}

void ScanPipeline::run()
{
    const int testHoldMs = qEnvironmentVariableIntValue("MUZAITEN_TEST_SCAN_HOLD_MS");
    if (testHoldMs > 0 && m_mode == Mode::Scan) {
        const QByteArray markerPath = qgetenv("MUZAITEN_TEST_SCAN_MARKER");
        if (!markerPath.isEmpty()) {
            const int fd = ::open(markerPath.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd >= 0) {
                (void)::write(fd, "held\n", 5);
                ::close(fd);
            }
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(testHoldMs);
        while (!m_cancel && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (m_mode == Mode::Fill) {
        runFill();
    } else {
        runScan();
    }
}

void ScanPipeline::cancel()
{
    m_cancel = true;
    if (m_options.delivery) {
        m_options.delivery->close();
    }
}

bool ScanPipeline::acquireDelivery()
{
    if (!m_options.delivery || m_options.delivery->acquire(m_cancel)) {
        return true;
    }
    // A closed gate (cancel, receiver failure or teardown) ends the run like a
    // cancel: no further batches, no missing-file detection.
    m_cancel = true;
    return false;
}

bool ScanPipeline::drainDelivery()
{
    if (!m_options.delivery || m_options.delivery->drain(m_cancel)) {
        return true;
    }
    m_cancel = true;
    return false;
}

void ScanPipeline::selectFilePlacements(PlacementLoader placements, FileReadLoader foreground)
{
    m_options.loadFilePlacements = std::move(placements);
    m_fileReads = std::move(foreground);
}

void ScanPipeline::selectFileFill(FileReadLoader fill)
{
    m_fileReads = std::move(fill);
}

void ScanPipeline::runScan()
{
    PlacementMap placements;
    if (m_options.loadFilePlacements) {
        if (!m_options.delivery) {
            fingerprintsUnavailable(QStringLiteral("File placement enumeration requires acknowledged delivery"));
            finished(0, 0, 0, true);
            return;
        }
        if (m_fileReads) {
            if (acquireDelivery()) fileScanStarted();
            if (!drainDelivery()) {
                finished(0, 0, 0, true);
                return;
            }
        }
        auto loaded = m_options.loadFilePlacements();
        if (!loaded) {
            fingerprintsUnavailable(loaded.error());
            finished(0, 0, 0, true);
            return;
        }
        placements = std::move(*loaded);
    } else if (m_options.loadFingerprints) {
        auto loaded = m_options.loadFingerprints();
        if (!loaded) {
            fingerprintsUnavailable(loaded.error());
            finished(0, 0, 0, true);
            return;
        }
        m_fingerprints = std::move(*loaded);
    }
    if (m_cancel) {
        finished(0, 0, 0, true);
        return;
    }

    const QByteArray rawRootUtf8 = m_rootPath.toUtf8();
    const std::filesystem::path rawRootFs(
        std::string(rawRootUtf8.constData(), static_cast<std::size_t>(rawRootUtf8.size())));
    std::error_code rootAbsEc;
    std::filesystem::path absRootFs = std::filesystem::absolute(rawRootFs, rootAbsEc);
    std::string walkRoot = (rootAbsEc ? rawRootFs : absRootFs).lexically_normal().string();
    while (walkRoot.size() > 2 && walkRoot.ends_with("/.")) {
        walkRoot.resize(walkRoot.size() - 2);
    }
    if (walkRoot == "/.") {
        walkRoot = "/";
    }
    while (walkRoot.size() > 1 && walkRoot.ends_with('/')) {
        walkRoot.pop_back();
    }
    struct stat rootBefore {};
    const int initialStatus = lstat(walkRoot.c_str(), &rootBefore);
    if (initialStatus != 0 || !S_ISDIR(rootBefore.st_mode)) {
        const bool unavailable = initialStatus == 0 || errno == ENOENT || errno == ENOTDIR;
        enumerationIncomplete(QStringLiteral("Source directory is unavailable. Missing-file detection was skipped"),
            unavailable);
        finished(0, 0, 0, false);
        return;
    }

    progress(0, 0, 0, QStringLiteral("enumerating"));

    const ThreadCounts threads = resolveThreads(m_rootPath, m_options);
    bool incomplete = false;
    std::vector<std::string> toRead;
    QStringList missing;
    qint64 enumerated = 0;
    qint64 skipped = 0;
    {
        DirectoryWalker::ReadIssue issue;
        DirectoryWalker walker({threads.walkers, m_options.lowPriority, &m_cancel, &issue,
                                m_options.excludedDirectories});
        std::vector<DirectoryWalker::Found> found = walker.enumerate(walkRoot);
        enumerated = static_cast<qint64>(found.size());

        if (m_cancel) {
            finished(enumerated, 0, 0, true);
            return;
        }

        struct stat rootAfter {};
        const int finalStatus = lstat(walkRoot.c_str(), &rootAfter);
        if (finalStatus != 0 || rootBefore.st_dev != rootAfter.st_dev || rootBefore.st_ino != rootAfter.st_ino) {
            const bool unavailable = finalStatus == 0 ? !S_ISDIR(rootAfter.st_mode) : errno == ENOENT || errno == ENOTDIR;
            enumerationIncomplete(QStringLiteral("Source directory changed during enumeration. Missing-file detection was skipped"),
                unavailable);
            finished(enumerated, 0, 0, false);
            return;
        }
        incomplete = issue.count != 0;
        if (incomplete) {
            const auto reason = std::error_code(issue.error, std::generic_category()).message();
            enumerationIncomplete(QStringLiteral("%1 could not be read (%2). Scan errors: %3. "
                "Readable files will be indexed. Unseen library entries were kept.")
                .arg(QString::fromUtf8(issue.path.data(), static_cast<qsizetype>(issue.path.size())),
                     QString::fromStdString(reason))
                .arg(issue.count), false);
        }
        if (found.empty() && (!m_fingerprints.isEmpty() || !placements.empty()) && !incomplete) {
            enumerationIncomplete(QStringLiteral("Source directory is unavailable (no audio files found). Missing-file detection was skipped"),
                true);
            finished(0, 0, 0, false);
            return;
        }

        if (m_options.loadFilePlacements) {
            using namespace muzaiten::domain::binding;
            const auto observer = m_placementObserver ? m_placementObserver() : m_options.observePlacements;
            const RootIdentity enumeratedRoot{rootBefore.st_dev, rootBefore.st_ino};
            if (observer && observer->enumerated)
                observer->enumerated(enumeratedRoot);
            auto observed = observer && observer->completed && !incomplete
                ? std::optional(PlacementWalk(observer->token, walkRoot, enumeratedRoot)) : std::nullopt;
            std::vector<std::string> foreground;
            skipped = deliverFilePlacements(walkRoot, found, placements, incomplete, foreground,
                observed ? &*observed : nullptr);
            qint64 indexed = 0;
            const auto totalForeground = static_cast<qint64>(foreground.size());
            const QString readingPhase = QStringLiteral("reading");
            progress(enumerated, totalForeground, 0, readingPhase);
            constexpr std::size_t page = 128;
            for (std::size_t first = 0; !m_cancel && first < foreground.size(); first += page) {
                const auto last = std::min(first + page, foreground.size());
                std::vector<std::string> paths(std::make_move_iterator(foreground.begin() + first),
                    std::make_move_iterator(foreground.begin() + last));
                auto reads = m_fileReads(paths);
                if (!reads) {
                    fingerprintsUnavailable(reads.error());
                    m_cancel = true;
                    break;
                }
                const auto pageBase = static_cast<qint64>(first);
                const auto pageCount = static_cast<qint64>(reads->size());
                indexed += processFileReads(*reads, enumerated, totalForeground, pageBase, readingPhase);
                const auto pageEnd = static_cast<qint64>(last);
                if (!m_cancel && (pageCount == 0 || pageCount % 16 != 0 || pageBase + pageCount < pageEnd)) {
                    progress(enumerated, totalForeground, pageEnd, readingPhase);
                }
            }
            if (observed && !m_cancel) {
                std::ranges::sort(observed->observed, {}, &ScanFileChange::relativePath);
                observer->completed(std::move(*observed));
            }
            finished(enumerated, indexed, skipped, m_cancel);
            return;
        }

        // Known paths left in this map after the partition were not found on
        // disk; only they can become missing. run() is single-shot, so the
        // scan's own map is consumed instead of copied.
        QHash<QString, TrackFingerprint> unseen = std::move(m_fingerprints);
        toRead.reserve(std::min(found.size(), static_cast<std::size_t>(unseen.size())));
        const qsizetype chunkSize = std::max(1, m_options.placeholderBatchSize);
        QVector<Track> placeholders;
        placeholders.reserve(chunkSize);
        constexpr qsizetype presenceBatchSize = 256;
        QStringList present;
        // Partition the enumeration: new files become directory-view placeholders now
        // and defer their tag read to the background fill ("lazy"); changed files are
        // re-read in the foreground (the fast incremental rescan); unchanged scanned
        // files are skipped; existing placeholders are left for the fill. Deferring new
        // files is what keeps a first scan fast — the foreground only does enumeration
        // plus a handful of changed reads.
        for (DirectoryWalker::Found &item : found) {
            if (m_cancel) {
                break;
            }
            const QString path = QString::fromUtf8(item.path.data(), static_cast<qsizetype>(item.path.size()));
            const auto it = unseen.find(path);
            if (it == unseen.end()) {
                const std::filesystem::path itemFs(item.path);
                const std::string parentUtf8 = itemFs.parent_path().string();
                const std::string fileNameUtf8 = itemFs.filename().string();
                const QString fileName = QString::fromUtf8(fileNameUtf8.data(), static_cast<qsizetype>(fileNameUtf8.size()));
                const qsizetype dot = fileName.lastIndexOf(QLatin1Char('.'));
                Track placeholder;
                placeholder.path = path;
                placeholder.parentDir = QString::fromUtf8(parentUtf8.data(), static_cast<qsizetype>(parentUtf8.size()));
                placeholder.filename = fileName;
                placeholder.title = dot >= 0 ? fileName.left(dot) : fileName;
                placeholder.fileSize = item.observed.signature.size;
                placeholder.fileMtime = item.observed.signature.mtimeSeconds;
                if (m_options.guessPlaceholders) {
                    // Best-effort path parse so the row can show in the artist/album
                    // browse before its real tags are read (see PathMetadataGuesser).
                    const GuessedMetadata guessed = PathMetadataGuesser::guess(path, m_rootPath);
                    if (!guessed.title.isEmpty()) {
                        placeholder.title = guessed.title;
                    }
                    placeholder.artistName = guessed.artist;
                    placeholder.albumArtistName = guessed.albumArtist;
                    placeholder.albumTitle = guessed.album;
                    placeholder.trackNumber = guessed.trackNumber;
                }
                if (incomplete) toRead.push_back(std::move(item.path));
                placeholders.push_back(std::move(placeholder));
                if (placeholders.size() >= chunkSize) {
                    if (!acquireDelivery()) {
                        break;
                    }
                    enumeratedReady(placeholders);
                    placeholders = QVector<Track>();
                    placeholders.reserve(chunkSize);
                }
                continue;
            }
            const TrackFingerprint fingerprint = it.value();
            unseen.erase(it);
            if (fingerprint.missing) {
                present.append(path);
                if (present.size() == presenceBatchSize) {
                    if (!acquireDelivery()) break;
                    presentReady(std::exchange(present, {}));
                }
            }
            if (!fingerprint.metadataScanned) {
                if (incomplete) toRead.push_back(std::move(item.path));
                continue;
            }
            if (m_options.forceFullRescan || fingerprint.mtime != item.observed.signature.mtimeSeconds
                || fingerprint.size != item.observed.signature.size) {
                toRead.push_back(std::move(item.path));
            } else {
                ++skipped;
            }
        }
        if (!m_cancel && !placeholders.isEmpty() && acquireDelivery()) {
            enumeratedReady(placeholders);
        }
        if (!m_cancel && !present.isEmpty() && acquireDelivery()) {
            presentReady(std::move(present));
        }
        // Barrier: tag reads, missing detection and finished never overtake a
        // placeholder chunk the receiver has not committed.
        drainDelivery();
        if (!m_cancel && !incomplete) {
            const muzaiten::scanner::DirectoryExclusionMatcher excludedMatcher(m_options.excludedDirectories);
            const std::optional<std::vector<std::string>> rootVec(
                std::in_place, std::vector<std::string>{walkRoot});
            for (auto it = unseen.cbegin(); it != unseen.cend(); ++it) {
                if (m_cancel) break;
                if (it->missing) continue;
                if (!excludedMatcher.empty()
                    && excludedMatcher.matchesAbsolutePath(
                        it.key().toUtf8().toStdString(), rootVec, /*isFile=*/true)) {
                    continue;
                }
                missing.append(it.key());
            }
        }
    }

    progress(enumerated, static_cast<qint64>(toRead.size()), 0, QStringLiteral("reading"));
    const qint64 indexed = m_cancel ? 0 : processPaths(toRead, enumerated, QStringLiteral("reading"));
    drainDelivery();

    if (!m_cancel && !incomplete && !missing.isEmpty() && acquireDelivery()) {
        missingReady(missing);
        // Marking is a write too: finished never overtakes its commit.
        drainDelivery();
    }

    finished(enumerated, indexed, skipped, m_cancel);
}

qint64 ScanPipeline::deliverFilePlacements(std::string_view root,
    std::vector<DirectoryWalker::Found> &found, PlacementMap &unseen, bool incomplete,
    std::vector<std::string> &foreground, muzaiten::domain::binding::PlacementWalk *walk)
{
    ScanFileChanges batch;
    const auto deliver = [&] {
        if (batch.empty()) return true;
        if (!acquireDelivery()) return false;
        filePlacementsReady(std::exchange(batch, {}));
        return true;
    };
    const auto append = [&](ScanFileChange change) {
        if (walk && !walk->overflow) {
            if (walk->observed.size() < muzaiten::domain::binding::maxLocalBindingChanges)
                walk->observed.push_back(change);
            else
                walk->overflow = true;
        }
        if (batch.empty()) batch.reserve(maxScanFileChanges);
        batch.push_back(std::move(change));
        return batch.size() < maxScanFileChanges || deliver();
    };

    const auto prefix = root.size() + !root.ends_with('/');
    qint64 unchanged = 0;
    for (auto &item : found) {
        if (m_cancel) break;
        item.path.erase(0, prefix);
        const auto old = unseen.find(item.path);
        std::optional<std::int64_t> version;
        bool reread = m_fileReads && m_options.forceFullRescan;
        if (old != unseen.end()) {
            const auto observed = old->second;
            unseen.erase(old);
            const bool skipFailedUnchanged = !m_options.forceFullRescan
                && observed.failedCurrent && observed.present
                && observed.signature == item.observed.signature;
            if (!skipFailedUnchanged) {
                reread = reread || (m_fileReads && (observed.retry
                    || (observed.captured && !scanWitnessMatchesPersisted(*observed.captured, item.observed))));
            }
            if (!reread && observed.present && observed.signature == item.observed.signature) {
                if (incomplete && observed.pending && m_fileReads) foreground.push_back(item.path);
                else ++unchanged;
                continue;
            }
            version = observed.version;
        }
        if (m_fileReads && (reread || version || incomplete))
            foreground.push_back(item.path);
        if (!append({std::move(item.path), version, item.observed.signature, reread})) break;
    }
    if (!m_cancel && deliver() && !incomplete) {
        // A partial walk can establish a sighting, never a disappearance.
        // Excluded directories are retained non-destructively so existing
        // placements and bindings stay intact without recording absence.
        const muzaiten::scanner::DirectoryExclusionMatcher excludedMatcher(m_options.excludedDirectories);
        for (const auto &[path, old] : unseen) {
            if (m_cancel) break;
            if (!excludedMatcher.empty() && excludedMatcher.matchesPathUnderRoot(path, /*isFile=*/true))
                continue;
            if (old.present && !append({path, old.version, std::nullopt})) break;
        }
        if (!m_cancel) deliver();
    }
    drainDelivery();
    return unchanged;
}

void ScanPipeline::runFill()
{
    std::vector<std::string> paths;
    paths.reserve(static_cast<std::size_t>(m_fillPaths.size()));
    for (qsizetype i = 0; i < m_fillPaths.size(); ++i) {
        if (m_cancel) break;
        paths.push_back(m_fillPaths.at(i).toStdString());
    }
    if (m_fileReads && !m_cancel) {
        auto selected = m_fileReads(paths);
        if (!selected) {
            fingerprintsUnavailable(selected.error());
            finished(0, 0, 0, true);
            return;
        }
        const auto total = static_cast<qint64>(selected->size());
        const QString fillingPhase = QStringLiteral("filling");
        progress(total, total, 0, fillingPhase);
        const auto indexed = processFileReads(*selected, total, total, 0, fillingPhase);
        finished(total, indexed, 0, m_cancel);
        return;
    }
    const qint64 total = static_cast<qint64>(paths.size());
    progress(total, total, 0, QStringLiteral("filling"));
    const qint64 indexed = m_cancel ? 0 : processPaths(paths, total, QStringLiteral("filling"));
    drainDelivery();
    finished(total, indexed, 0, m_cancel);
}

qint64 ScanPipeline::processFileReads(FileReadList &files, qint64 enumerated, qint64 overallTotal,
    qint64 baseProcessed, const QString &phase)
{
    TagReader reader;
    qint64 read = 0, processed = 0;
    const auto total = static_cast<qint64>(files.size());
    const qint64 reportTotal = overallTotal > 0 ? overallTotal : total;
    const qint64 reportEnumerated = enumerated > 0 ? enumerated : reportTotal;
    const QString reportPhase = phase.isEmpty()
        ? (m_mode == Mode::Fill ? QStringLiteral("filling") : QStringLiteral("reading"))
        : phase;
    for (auto &file : files) {
        if (m_cancel) break;
        auto track = std::make_shared<Track>();
        MetadataBlob::FullMetadata metadata;
        auto witness = reader.readObserved(file.absolutePath, file.target.signature, *track, metadata);
        if (witness) {
            const auto encoded = MetadataBlob::encode(metadata);
            track->fullMetadataBlob = QByteArray(reinterpret_cast<const char *>(encoded.data.data()),
                                                 static_cast<qsizetype>(encoded.data.size()));
            track->fullMetadataRawSize = encoded.rawSize;
        }
        const auto content = witness && m_contentBudget
            ? muzaiten::domain::binding::FileContentProof::read(file, *witness, *track, *m_contentBudget,
                [this] { return m_cancel.load(); })
            : nullptr;
        const std::optional<muzaiten::domain::binding::RootIdentity> rootIdentity = content
            ? std::optional(content->root())
            : (witness ? muzaiten::domain::binding::FileContentProof::observeRoot(file, *witness) : std::nullopt);
        if (!acquireDelivery()) break;
        fileReadReady(std::move(file), witness, witness ? std::move(track) : nullptr, content, rootIdentity);
        read += witness.has_value();
        ++processed;
        if (processed % 16 == 0 || (m_mode == Mode::Fill && processed == total)) {
            const qint64 currentProcessed = std::min(reportTotal, baseProcessed + processed);
            progress(reportEnumerated, reportTotal, currentProcessed, reportPhase);
        }
    }
    drainDelivery();
    return read;
}

qint64 ScanPipeline::processPaths(const std::vector<std::string> &paths, qint64 enumerated, const QString &phase)
{
    const std::size_t total = paths.size();
    if (total == 0) {
        return 0;
    }

    // Profile-driven floor/ceiling for the adaptive burst engine. We over-provision
    // `ceiling` worker threads but gate how many actually consume work via
    // activeTarget: the controller raises it toward ceiling while reads are fast and
    // lowers it toward floor when per-file latency climbs (a slow/HDD/network mount
    // saturating). Starting at ceiling = burst by default; nice(10) keeps it gentle
    // so it never starves the rest of the system.
    const ThreadCounts threads = resolveThreads(m_rootPath, m_options);
    const int cores = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
    int floorWorkers = 1;
    int desiredCeiling = std::max(1, threads.tags);
    switch (m_options.profile) {
    case Profile::Background:
        floorWorkers = 1;
        desiredCeiling = 2;
        break;
    case Profile::Balanced:
        floorWorkers = 2;
        desiredCeiling = std::max(2, threads.tags);
        break;
    case Profile::Turbo:
        floorWorkers = std::max(2, threads.tags);
        desiredCeiling = std::clamp(cores * 2, 4, 16);
        break;
    }
    const int ceilingWorkers = static_cast<int>(
        std::min<std::size_t>(static_cast<std::size_t>(std::max(1, desiredCeiling)), total));
    floorWorkers = std::clamp(floorWorkers, 1, ceilingWorkers);
    const int workerCount = ceilingWorkers;
    const std::size_t highWater = static_cast<std::size_t>(std::max(m_options.batchSize * 4, 1024));

    std::deque<Track> results;
    std::mutex mutex;
    std::condition_variable notEmpty;
    std::condition_variable notFull;
    std::atomic<std::size_t> nextIndex = 0;
    std::atomic<int> activeWorkers = workerCount;
    bool producersDone = false;

    // Adaptive gate + latency signal (separate mutex from the results deque, so the
    // two never nest).
    std::mutex gateMutex;
    std::condition_variable gateCv;
    std::atomic<int> activeTarget = ceilingWorkers;  // start at burst
    std::atomic<bool> workExhausted = false;
    std::atomic<double> avgReadMs = 0.0;

    const auto recordLatency = [&](double ms) {
        double prev = avgReadMs.load(std::memory_order_relaxed);
        double next;
        do {
            next = prev <= 0.0 ? ms : (prev * 0.8 + ms * 0.2);
        } while (!avgReadMs.compare_exchange_weak(prev, next, std::memory_order_relaxed));
    };

    const TagReader reader;

    const auto workerFn = [&](int ordinal) {
        if (m_options.lowPriority) {
            setpriority(PRIO_PROCESS, 0, 10);
        }
        for (;;) {
            if (m_cancel) {
                break;
            }
            // Park while this worker is above the active target. The 100ms timeout
            // re-checks even if a notify is missed, and the predicate also wakes for
            // cancel / exhaustion so parked workers always exit (no join() hang).
            if (ordinal >= activeTarget.load()) {
                std::unique_lock<std::mutex> lock(gateMutex);
                gateCv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                    return ordinal < activeTarget.load() || m_cancel || workExhausted.load();
                });
                if (m_cancel || workExhausted.load()) {
                    break;
                }
                if (ordinal >= activeTarget.load()) {
                    continue;
                }
            }

            const std::size_t i = nextIndex.fetch_add(1);
            if (i >= total) {
                workExhausted.store(true);
                gateCv.notify_all();
                break;
            }

            const auto start = std::chrono::steady_clock::now();
            MetadataBlob::FullMetadata full;
            Track track = reader.read(QString::fromStdString(paths[i]), &full);
            if (!MetadataBlob::isEmpty(full)) {
                const MetadataBlob::Encoded encoded = MetadataBlob::encode(full);
                track.fullMetadataBlob = QByteArray(reinterpret_cast<const char *>(encoded.data.data()),
                                                    static_cast<qsizetype>(encoded.data.size()));
                track.fullMetadataRawSize = encoded.rawSize;
            }
            recordLatency(std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - start)
                              .count());

            std::unique_lock<std::mutex> lock(mutex);
            // wait_for, not wait: cancel() flips the atomic m_cancel from another
            // thread but cannot notify this (function-local) condition variable,
            // so re-check the predicate periodically to keep cancellation prompt
            // even when the consumer has stopped draining. The highWater cap is
            // still honored — we only proceed once results.size() < highWater or
            // we are cancelling.
            while (!notFull.wait_for(lock, std::chrono::milliseconds(100),
                                     [&]() { return results.size() < highWater || m_cancel; })) {
            }
            results.push_back(std::move(track));
            notEmpty.notify_one();
        }

        if (activeWorkers.fetch_sub(1) == 1) {
            std::lock_guard<std::mutex> lock(mutex);
            producersDone = true;
            notEmpty.notify_all();
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(workerCount));
    for (int i = 0; i < workerCount; ++i) {
        workers.emplace_back(workerFn, i);
    }

    // Controller: nudge activeTarget from the measured read-latency EWMA. Read cost
    // includes the metadata-archive encode, so it reflects real per-file work.
    constexpr double kRampUpBelowMs = 25.0;    // fast reads -> add a worker
    constexpr double kBackOffAboveMs = 120.0;  // slow reads (disk saturating) -> drop one
    const auto adjustActiveTarget = [&]() {
        const double avg = avgReadMs.load(std::memory_order_relaxed);
        if (avg <= 0.0) {
            return;
        }
        const int target = activeTarget.load();
        if (avg > kBackOffAboveMs && target > floorWorkers) {
            activeTarget.store(target - 1);
        } else if (avg < kRampUpBelowMs && target < ceilingWorkers) {
            activeTarget.store(target + 1);
            gateCv.notify_all();
        }
    };

    qint64 processed = 0;
    QVector<Track> batch;
    batch.reserve(m_options.batchSize);
    for (;;) {
        Track track;
        {
            std::unique_lock<std::mutex> lock(mutex);
            notEmpty.wait(lock, [&]() { return !results.empty() || producersDone; });
            if (results.empty() && producersDone) {
                break;
            }
            track = std::move(results.front());
            results.pop_front();
            notFull.notify_one();
        }

        batch.push_back(std::move(track));
        ++processed;
        if (batch.size() >= m_options.batchSize) {
            if (!acquireDelivery()) {
                break;
            }
            batchReady(batch);
            batch.clear();
            progress(enumerated, static_cast<qint64>(total), processed, phase);
            adjustActiveTarget();
        }
    }

    if (!batch.isEmpty() && acquireDelivery()) {
        batchReady(batch);
    }
    progress(enumerated, static_cast<qint64>(total), processed, phase);

    for (std::thread &worker : workers) {
        worker.join();
    }
    return processed;
}
