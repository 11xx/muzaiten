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
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <limits>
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

int envIntValue(const char *name)
{
    const char *raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return 0;
    int value = 0;
    const auto [ptr, ec] = std::from_chars(raw, raw + std::strlen(raw), value);
    return ec == std::errc() ? value : 0;
}

ThreadCounts resolveThreads(const std::string &root, const ScanPipeline::Options &options)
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
    if (MediaProbe::seekSensitive(MediaProbe::classify(root))) {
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

// Tells a file nobody could look at (the drive is gone, permission is denied,
// the read failed) from one whose content was examined and refused.
bool cannotExamine(const muzaiten::domain::PendingFileRead &file)
{
    struct stat info {};
    if (lstat(file.absolutePath.c_str(), &info) != 0) return true;
    const auto now = scanReadWitness(info);
    // The next scan sees a changed signature by itself.
    if (!now || now->signature != file.target.signature) return false;
    const int fd = open(file.absolutePath.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return true;
    close(fd);
    return false;
}

} // namespace

ScanPipeline::ScanPipeline(std::string rootPath, int scanRootId,
                           std::unordered_map<std::string, TrackFingerprint> fingerprints,
                           Options options)
    : m_rootPath(std::move(rootPath))
    , m_scanRootId(scanRootId)
    , m_fingerprints(std::move(fingerprints))
    , m_options(std::move(options))
{
}

ScanPipeline::ScanPipeline(std::string rootHint, std::vector<std::string> fillPaths,
                           Options options)
    : m_mode(Mode::Fill)
    , m_rootPath(std::move(rootHint))
    , m_fillPaths(std::move(fillPaths))
    , m_options(std::move(options))
{
}

void ScanPipeline::run()
{
    const int testHoldMs = envIntValue("MUZAITEN_TEST_SCAN_HOLD_MS");
    if (testHoldMs > 0 && m_mode == Mode::Scan) {
        const char *markerPath = std::getenv("MUZAITEN_TEST_SCAN_MARKER");
        if (markerPath != nullptr && *markerPath != '\0') {
            const int fd = ::open(markerPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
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
            fingerprintsUnavailable("File placement enumeration requires acknowledged delivery");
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

    const std::filesystem::path rawRootFs(m_rootPath);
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
        enumerationIncomplete("Source directory is unavailable. Missing-file detection was skipped",
            unavailable);
        finished(0, 0, 0, false);
        return;
    }

    progress(0, 0, 0, "enumerating");

    const ThreadCounts threads = resolveThreads(m_rootPath, m_options);
    bool incomplete = false;
    std::vector<std::string> toRead;
    std::vector<std::string> missing;
    std::int64_t enumerated = 0;
    std::int64_t skipped = 0;
    {
        DirectoryWalker::ReadIssue issue;
        DirectoryWalker walker({threads.walkers, m_options.lowPriority, &m_cancel, &issue,
                                m_options.excludedDirectories});
        std::vector<DirectoryWalker::Found> found = walker.enumerate(walkRoot);
        enumerated = static_cast<std::int64_t>(found.size());

        if (m_cancel) {
            finished(enumerated, 0, 0, true);
            return;
        }

        struct stat rootAfter {};
        const int finalStatus = lstat(walkRoot.c_str(), &rootAfter);
        if (finalStatus != 0 || rootBefore.st_dev != rootAfter.st_dev || rootBefore.st_ino != rootAfter.st_ino) {
            const bool unavailable = finalStatus == 0 ? !S_ISDIR(rootAfter.st_mode) : errno == ENOENT || errno == ENOTDIR;
            enumerationIncomplete("Source directory changed during enumeration. Missing-file detection was skipped",
                unavailable);
            finished(enumerated, 0, 0, false);
            return;
        }
        incomplete = issue.count != 0;
        if (incomplete) {
            const auto reason = std::error_code(issue.error, std::generic_category()).message();
            enumerationIncomplete(issue.path + " could not be read (" + reason + "). Scan errors: "
                + std::to_string(issue.count) + ". Readable files will be indexed. Unseen library entries were kept.",
                false);
        }
        if (found.empty() && (!m_fingerprints.empty() || !placements.empty()) && !incomplete) {
            enumerationIncomplete("Source directory is unavailable (no audio files found). Missing-file detection was skipped",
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
            std::int64_t indexed = 0;
            const auto totalForeground = static_cast<std::int64_t>(foreground.size());
            const std::string readingPhase = "reading";
            progress(enumerated, totalForeground, 0, readingPhase);
            constexpr std::size_t page = 128;
            for (std::size_t first = 0; !m_cancel && first < foreground.size(); first += page) {
                const auto last = std::min(first + page, foreground.size());
                std::vector<std::string> paths(std::make_move_iterator(foreground.begin() + static_cast<std::ptrdiff_t>(first)),
                    std::make_move_iterator(foreground.begin() + static_cast<std::ptrdiff_t>(last)));
                auto reads = m_fileReads(paths);
                if (!reads) {
                    fingerprintsUnavailable(reads.error());
                    m_cancel = true;
                    break;
                }
                const auto pageBase = static_cast<std::int64_t>(first);
                const auto pageCount = static_cast<std::int64_t>(reads->size());
                indexed += processFileReads(*reads, enumerated, totalForeground, pageBase, readingPhase);
                const auto pageEnd = static_cast<std::int64_t>(last);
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
        std::unordered_map<std::string, TrackFingerprint> unseen = std::move(m_fingerprints);
        toRead.reserve(std::min(found.size(), unseen.size()));
        const std::size_t chunkSize = static_cast<std::size_t>(std::max(1, m_options.placeholderBatchSize));
        std::vector<Track> placeholders;
        placeholders.reserve(chunkSize);
        constexpr std::size_t presenceBatchSize = 256;
        std::vector<std::string> present;
        // Partition the enumeration: new files become directory-view placeholders now
        // and defer their tag read to the background fill ("lazy"); changed files are
        // re-read in the foreground (the fast incremental rescan); unchanged scanned
        // files are skipped; existing placeholders are left for the fill. Deferring new
        // files is what keeps a first scan fast: the foreground only does enumeration
        // plus a handful of changed reads.
        for (DirectoryWalker::Found &item : found) {
            if (m_cancel) {
                break;
            }
            const auto it = unseen.find(item.path);
            if (it == unseen.end()) {
                const std::filesystem::path itemFs(item.path);
                const std::string parentUtf8 = itemFs.parent_path().string();
                const std::string fileNameUtf8 = itemFs.filename().string();
                const std::size_t dot = fileNameUtf8.rfind('.');
                Track placeholder;
                placeholder.path = item.path;
                placeholder.parentDir = parentUtf8;
                placeholder.filename = fileNameUtf8;
                placeholder.title = dot != std::string::npos ? fileNameUtf8.substr(0, dot) : fileNameUtf8;
                placeholder.fileSize = item.observed.signature.size;
                placeholder.fileMtime = item.observed.signature.mtimeSeconds;
                if (m_options.guessPlaceholders) {
                    // Best-effort path parse so the row can show in the artist/album
                    // browse before its real tags are read (see PathMetadataGuesser).
                    const GuessedMetadata guessed = PathMetadataGuesser::guess(item.path, m_rootPath);
                    if (!guessed.title.empty()) {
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
                    placeholders = std::vector<Track>();
                    placeholders.reserve(chunkSize);
                }
                continue;
            }
            const TrackFingerprint fingerprint = it->second;
            unseen.erase(it);
            if (fingerprint.missing) {
                present.push_back(item.path);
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
        if (!m_cancel && !placeholders.empty() && acquireDelivery()) {
            enumeratedReady(placeholders);
        }
        if (!m_cancel && !present.empty() && acquireDelivery()) {
            presentReady(std::move(present));
        }
        // Barrier: tag reads, missing detection and finished never overtake a
        // placeholder chunk the receiver has not committed.
        drainDelivery();
        if (!m_cancel && !incomplete) {
            const muzaiten::scanner::DirectoryExclusionMatcher excludedMatcher(m_options.excludedDirectories);
            const std::optional<std::vector<std::string>> rootVec(
                std::in_place, std::vector<std::string>{walkRoot});
            for (const auto &[path, fp] : unseen) {
                if (m_cancel) break;
                if (fp.missing) continue;
                if (!excludedMatcher.empty()
                    && excludedMatcher.matchesAbsolutePath(path, rootVec, /*isFile=*/true)) {
                    continue;
                }
                missing.push_back(path);
            }
        }
    }

    progress(enumerated, static_cast<std::int64_t>(toRead.size()), 0, "reading");
    const std::int64_t indexed = m_cancel ? 0 : processPaths(toRead, enumerated, "reading");
    drainDelivery();

    if (!m_cancel && !incomplete && !missing.empty() && acquireDelivery()) {
        missingReady(missing);
        // Marking is a write too: finished never overtakes its commit.
        drainDelivery();
    }

    finished(enumerated, indexed, skipped, m_cancel);
}

std::int64_t ScanPipeline::deliverFilePlacements(std::string_view root,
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
    std::int64_t unchanged = 0;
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
    const std::vector<std::string> &paths = m_fillPaths;
    if (m_fileReads && !m_cancel) {
        auto selected = m_fileReads(paths);
        if (!selected) {
            fingerprintsUnavailable(selected.error());
            finished(0, 0, 0, true);
            return;
        }
        const auto total = static_cast<std::int64_t>(selected->size());
        const std::string fillingPhase = "filling";
        progress(total, total, 0, fillingPhase);
        const auto indexed = processFileReads(*selected, total, total, 0, fillingPhase);
        finished(total, indexed, 0, m_cancel);
        return;
    }
    const std::int64_t total = static_cast<std::int64_t>(paths.size());
    progress(total, total, 0, "filling");
    const std::int64_t indexed = m_cancel ? 0 : processPaths(paths, total, "filling");
    drainDelivery();
    finished(total, indexed, 0, m_cancel);
}

int ScanPipeline::readerThreads(const FileReadList &files) const
{
    // One page can span several sources. The slowest medium sets the pace.
    int threads = std::numeric_limits<int>::max();
    std::optional<std::int64_t> root;
    for (const auto &file : files) {
        if (root == file.target.scan.root) continue;
        root = file.target.scan.root;
        const auto folder = std::filesystem::path(file.absolutePath).parent_path().string();
        threads = std::min(threads, resolveThreads(folder, m_options).tags);
    }
    return std::max(1, m_options.profile == Profile::Background ? std::min(2, threads) : threads);
}

std::int64_t ScanPipeline::processFileReads(FileReadList &files, std::int64_t enumerated, std::int64_t overallTotal,
    std::int64_t baseProcessed, const std::string &phase)
{
    const TagReader reader;
    std::int64_t read = 0, processed = 0;
    const auto total = static_cast<std::int64_t>(files.size());
    const std::int64_t reportTotal = overallTotal > 0 ? overallTotal : total;
    const std::int64_t reportEnumerated = enumerated > 0 ? enumerated : reportTotal;
    const std::string reportPhase = phase.empty()
        ? (m_mode == Mode::Fill ? std::string("filling") : std::string("reading"))
        : phase;
    // Workers read ahead of the writer. Results leave in file order, so the
    // content budget goes to the same files at any thread count.
    struct Read {
        std::optional<ScanReadWitness> witness;
        std::shared_ptr<Track> track;
        bool inconclusive = false;
    };
    const auto workerCount = std::min<std::size_t>(static_cast<std::size_t>(readerThreads(files)), files.size());
    const std::size_t readAhead = 2 * workerCount;
    std::vector<std::optional<Read>> results(files.size());
    std::mutex mutex;
    std::condition_variable room, ready;
    std::size_t next = 0, taken = 0;
    const auto work = [&] {
        if (m_options.lowPriority) setpriority(PRIO_PROCESS, 0, 10);
        std::unique_lock lock(mutex);
        while (next < files.size()) {
            // cancel() sets a flag and cannot notify, so look at it now and then.
            if (!room.wait_for(lock, std::chrono::milliseconds(100),
                    [&] { return m_cancel || next < taken + readAhead || next >= files.size(); })) continue;
            if (m_cancel || next >= files.size()) return;
            const auto index = next++;
            const auto &file = files[index];
            lock.unlock();
            Read result{{}, std::make_shared<Track>()};
            MetadataBlob::FullMetadata metadata;
            result.witness = reader.readObserved(file.absolutePath, file.target.signature, *result.track, metadata,
                false, &result.inconclusive);
            if (result.witness) {
                const auto encoded = MetadataBlob::encode(metadata);
                result.track->fullMetadataBlob = encoded.data;
                result.track->fullMetadataRawSize = encoded.rawSize;
            }
            lock.lock();
            results[index] = std::move(result);
            ready.notify_one();
        }
    };
    std::vector<std::jthread> workers;
    workers.reserve(workerCount);
    for (std::size_t i = 0; i < workerCount; ++i) workers.emplace_back(work);

    for (auto &file : files) {
        std::optional<Read> taking;
        {
            std::unique_lock lock(mutex);
            auto &slot = results[taken];
            while (!m_cancel && !slot) ready.wait_for(lock, std::chrono::milliseconds(100));
            if (m_cancel) break;
            taking = std::exchange(slot, std::nullopt);
            ++taken;
        }
        room.notify_all();
        auto &[witness, track, inconclusive] = *taking;
        const auto content = witness && m_contentBudget
            ? muzaiten::domain::binding::FileContentProof::read(file, *witness, *track, *m_contentBudget,
                [this] { return m_cancel.load(); })
            : nullptr;
        const std::optional<muzaiten::domain::binding::RootIdentity> rootIdentity = content
            ? std::optional(content->root())
            : (witness ? muzaiten::domain::binding::FileContentProof::observeRoot(file, *witness) : std::nullopt);
        if (!witness && (inconclusive || cannotExamine(file))) {
            fileUnread(std::move(file));
        } else {
            if (!acquireDelivery()) break;
            fileReadReady(std::move(file), witness, witness ? std::move(track) : nullptr, content, rootIdentity);
        }
        read += witness.has_value();
        ++processed;
        if (processed % 16 == 0 || (m_mode == Mode::Fill && processed == total)) {
            const std::int64_t currentProcessed = std::min(reportTotal, baseProcessed + processed);
            progress(reportEnumerated, reportTotal, currentProcessed, reportPhase);
        }
    }
    {
        const std::scoped_lock lock(mutex);
        next = files.size();
    }
    room.notify_all();
    drainDelivery();
    return read;
}

std::int64_t ScanPipeline::processPaths(const std::vector<std::string> &paths, std::int64_t enumerated, const std::string &phase)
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
            Track track = reader.read(paths[i], &full);
            if (!MetadataBlob::isEmpty(full)) {
                const MetadataBlob::Encoded encoded = MetadataBlob::encode(full);
                track.fullMetadataBlob = encoded.data;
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
            // still honored: we only proceed once results.size() < highWater or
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

    std::int64_t processed = 0;
    std::vector<Track> batch;
    batch.reserve(static_cast<std::size_t>(std::max(1, m_options.batchSize)));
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
        if (static_cast<int>(batch.size()) >= m_options.batchSize) {
            if (!acquireDelivery()) {
                break;
            }
            batchReady(batch);
            batch.clear();
            progress(enumerated, static_cast<std::int64_t>(total), processed, phase);
            adjustActiveTarget();
        }
    }

    if (!batch.empty() && acquireDelivery()) {
        batchReady(batch);
    }
    progress(enumerated, static_cast<std::int64_t>(total), processed, phase);

    for (std::thread &worker : workers) {
        worker.join();
    }
    return processed;
}
