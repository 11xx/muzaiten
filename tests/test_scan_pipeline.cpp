#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "native/EventLoop.h"
#include "native/Utf8.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/DirectoryWalker.h"
#include "scanner/LibraryScanner.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

void appendLe16(std::vector<std::uint8_t> &b, std::uint16_t v)
{
    b.push_back(static_cast<std::uint8_t>(v & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
}

void appendLe32(std::vector<std::uint8_t> &b, std::uint32_t v)
{
    b.push_back(static_cast<std::uint8_t>(v & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffu));
}

void appendTag(std::vector<std::uint8_t> &b, const char (&tag)[5])
{
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(tag[i]));
}

void writeWav(const std::filesystem::path &path, int sampleRate, int bitsPerSample, int channels, int frames)
{
    const int bytesPerSample = bitsPerSample / 8;
    const int dataSize = frames * channels * bytesPerSample;
    const int byteRate = sampleRate * channels * bytesPerSample;

    std::vector<std::uint8_t> wav;
    wav.reserve(static_cast<std::size_t>(44 + dataSize));
    appendTag(wav, "RIFF");
    appendLe32(wav, static_cast<std::uint32_t>(36 + dataSize));
    appendTag(wav, "WAVE");
    appendTag(wav, "fmt ");
    appendLe32(wav, 16); // PCM fmt chunk size
    appendLe16(wav, 1);  // PCM
    appendLe16(wav, static_cast<std::uint16_t>(channels));
    appendLe32(wav, static_cast<std::uint32_t>(sampleRate));
    appendLe32(wav, static_cast<std::uint32_t>(byteRate));
    appendLe16(wav, static_cast<std::uint16_t>(channels * bytesPerSample)); // block align
    appendLe16(wav, static_cast<std::uint16_t>(bitsPerSample));
    appendTag(wav, "data");
    appendLe32(wav, static_cast<std::uint32_t>(dataSize));
    wav.insert(wav.end(), static_cast<std::size_t>(dataSize), 0);

    NT_VERIFY(nt::writeFile(path, wav));
}

struct FileStatInfo {
    std::int64_t mtimeSecs = 0;
    std::int64_t size = 0;
};

FileStatInfo statFile(const std::filesystem::path &path)
{
    struct stat st {};
    NT_COMPARE(::stat(path.c_str(), &st), 0);
    return {static_cast<std::int64_t>(st.st_mtime), static_cast<std::int64_t>(st.st_size)};
}

// Drive a synchronous scan, collecting placeholders + ingested tracks via direct
// (same-thread) signal connections, and upserting batches into the database.
struct ScanRun {
    int placeholderCount = 0;
    int batchTrackCount = 0;
};

ScanRun runPipeline(ScanPipeline &pipeline, Database &database, bool ingestPlaceholders)
{
    ScanRun run;
    auto c1 = pipeline.enumeratedReady.connectScoped(
        [&](const std::vector<Track> &placeholders) {
            run.placeholderCount += static_cast<int>(placeholders.size());
            if (ingestPlaceholders) {
                database.insertEnumeratedPlaceholders(placeholders);
            }
        });
    auto c2 = pipeline.batchReady.connectScoped(
        [&](const std::vector<Track> &tracks) {
            run.batchTrackCount += static_cast<int>(tracks.size());
            database.beginTransaction();
            for (const Track &track : tracks) {
                database.upsertTrack(track);
            }
            database.commitTransaction();
        });
    pipeline.run(); // synchronous; direct connections fire inline
    return run;
}

// A pipeline on its own thread whose receiver (this thread) only services
// events when the test spins the loop, so an unspun loop is a stalled receiver.
struct ThreadedRun {
    std::jthread thread;
    std::unique_ptr<ScanPipeline> pipeline;
    std::shared_ptr<ScanDelivery> delivery = std::make_shared<ScanDelivery>();
    std::atomic_int emittedRows = 0;
    std::atomic_int missingSignals = 0;
    std::atomic_bool doneThread = false;
    std::vector<std::string> received;
    int finished = 0;
    bool canceled = false;
    muzaiten::native::EventLoop *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    muzaiten::native::AliveGuard alive;

    void start(ScanPipeline *created)
    {
        pipeline.reset(created);
        const auto token = alive.token();
        pipeline->batchReady.connect(token,
            [this](const std::vector<Track> &tracks) { emittedRows += static_cast<int>(tracks.size()); });
        pipeline->missingReady.connect(token,
            [this](const std::vector<std::string> &) { ++missingSignals; });
        pipeline->batchReady.connect(token, [this, token](std::vector<Track> tracks) {
            muzaiten::native::postGuarded(*ownerLoop, token, [this, tracks = std::move(tracks)]() {
                for (const Track &track : tracks) received.push_back(track.path);
                delivery->release();
            });
        });
        pipeline->finished.connect(token, [this, token](std::int64_t, std::int64_t, std::int64_t, bool wasCanceled) {
            muzaiten::native::postGuarded(*ownerLoop, token, [this, wasCanceled]() {
                ++finished;
                canceled = wasCanceled;
            });
        });
        thread = std::jthread([this]() {
            pipeline->run();
            doneThread.store(true, std::memory_order_release);
        });
    }

    bool waitThread(int timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (!doneThread.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!doneThread.load(std::memory_order_acquire)) return false;
        if (thread.joinable()) thread.join();
        return true;
    }

    // Blocks without spinning the event loop, as a stalled GUI thread would.
    bool waitUntilParked(std::chrono::milliseconds timeout) const
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            const ScanDelivery::State state = delivery->state();
            if (state.inFlight && state.waiting) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    ~ThreadedRun()
    {
        alive.invalidate();
        delivery->close();
        if (thread.joinable()) thread.join();
        pipeline.reset();
    }
};

} // namespace

// Integration test for the fast-first-pass scan: a real ScanPipeline drives a
// real Database over hand-written WAV files (no encoder dependency), exercising
// the deferred-placeholder partition, the fill-mode tag read, bit-depth
// extraction, browse isolation, and the incremental-rescan diff.
class ScanPipelineTest final {
public:
    NT_SUITE(ScanPipelineTest)
        NT_CASE(fastFirstPassDefersThenFills)
        NT_CASE(turboFillReadsEveryFile)
        NT_CASE(audioExtensionsAreSupported)
        NT_CASE(unreadableDirectoryDoesNotMarkTracksMissing)
        NT_DATA_CASE(tagBatchesWaitForReceiverRelease)
        NT_DATA_CASE(cancelWakesProducerParkedOnDelivery)
        NT_DATA_CASE(placeholderChunksFollowEnumeration)
        NT_CASE(finishedWaitsForMissingRelease)
        NT_CASE(directoryExclusionsSkipTrashCustomGlobsUnreadableAndRetire)
        NT_CASE(failedPlacementUnchangedSignatureRetryPolicy)
        NT_CASE(coreReadsRunAheadOfTheWriter)
    NT_END_SUITE()

    void unreadableDirectoryDoesNotMarkTracksMissing()
    {
        if (::geteuid() == 0) NT_SKIP("Root bypasses directory permissions");
        nt::TempDir root("scan-pipeline-unreadable-");
        NT_VERIFY(root.isValid());
        const auto blocked = root.filePath("unreadable");
        NT_VERIFY(root.mkpath("unreadable"));
        const auto restore = nt::makeScopeGuard([&] { (void)::chmod(blocked.c_str(), 0700); });
        NT_COMPARE(::chmod(blocked.c_str(), 0), 0);
        std::unordered_map<std::string, TrackFingerprint> fingerprints;
        fingerprints.emplace((blocked / "known.flac").string(), TrackFingerprint{});
        ScanPipeline pipeline(root.pathString(), 0, fingerprints, {});
        const auto good = root.filePath("readable.wav");
        writeWav(good, 44100, 16, 2, 32);
        int missingCount = 0;
        std::vector<std::string> warnings;
        std::vector<std::vector<Track>> tags;
        auto c1 = pipeline.missingReady.connectScoped([&](const std::vector<std::string> &) { ++missingCount; });
        auto c2 = pipeline.enumerationIncomplete.connectScoped([&](const std::string &reason, bool) { warnings.push_back(reason); });
        auto c3 = pipeline.batchReady.connectScoped([&](std::vector<Track> batch) { tags.push_back(std::move(batch)); });
        pipeline.run();
        NT_COMPARE(missingCount, 0);
        NT_COMPARE(tags.size(), std::size_t{1});
        NT_COMPARE(tags.front().front().path, good.string());
        NT_COMPARE(warnings.size(), std::size_t{1});
        NT_VERIFY(warnings.front().find(blocked.string()) != std::string::npos);

        // A partial Core scan can capture new and previously pending sightings,
        // but cannot retire a placement behind the unreadable directory.
        const auto second = root.filePath("new.wav");
        writeWav(second, 48000, 16, 2, 32);
        const auto observed = DirectoryWalker({1, false}).enumerate(root.pathString());
        auto previous = std::ranges::find(observed, good.string(), &DirectoryWalker::Found::path);
        NT_VERIFY(previous != observed.end());
        ScanPipeline::PlacementMap known{
            {"readable.wav", {previous->observed.signature, 1, true, false, {}, true}},
            {"unreadable/known.flac", {previous->observed.signature, 1, true, false, {}, true}}};
        ScanPipeline::Options options;
        options.delivery = std::make_shared<ScanDelivery>();
        ScanPipeline core(root.pathString(), 0, {}, options);
        std::vector<std::string> reads;
        std::vector<std::string> retired;
        core.selectFilePlacements([&] { return known; }, [&](const std::vector<std::string> &paths) {
            reads.insert(reads.end(), paths.begin(), paths.end());
            return ScanPipeline::FileReadList{};
        });
        auto sc1 = core.fileScanStarted.connectScoped([&] { options.delivery->release(); });
        auto sc2 = core.filePlacementsReady.connectScoped([&](const ScanFileChanges &changes) {
            for (const auto &change : changes)
                if (!change.signature) retired.push_back(change.relativePath);
            options.delivery->release();
        });
        core.run();
        std::ranges::sort(reads);
        NT_VERIFY(reads == (std::vector<std::string>{"new.wav", "readable.wav"}));
        NT_VERIFY(retired.empty());
    }

    void tagBatchesWaitForReceiverRelease_data()
    {
        nt::addRow("changed-file scan", false);
        nt::addRow("background fill", true);
    }

    // Claim: a stalled receiver holds one emitted tag batch, not the whole read.
    // Rejects a producer that keeps emitting batches nobody has committed.
    void tagBatchesWaitForReceiverRelease()
    {
        const bool fill = nt::fetch<bool>();
        nt::TempDir root("scan-pipeline-release-");
        NT_VERIFY(root.isValid());
        std::unordered_map<std::string, TrackFingerprint> fingerprints;
        std::vector<std::string> paths;
        char buf[16];
        for (int i = 0; i < 40; ++i) {
            std::snprintf(buf, sizeof(buf), "%02d.wav", i);
            const auto path = root.filePath(buf);
            writeWav(path, 44100, 16, 2, 32);
            paths.push_back(path.string());
            // Known and scanned, but with a stale size: every file is re-read.
            fingerprints.emplace(path.string(), TrackFingerprint{statFile(path).mtimeSecs, -1, true});
        }
        ScanPipeline::Options options;
        options.walkerThreads = 1;
        options.tagThreads = 2;
        options.batchSize = 4;
        options.lowPriority = false;
        ThreadedRun run;
        options.delivery = run.delivery;
        run.start(fill ? new ScanPipeline(root.pathString(), paths, options)
                       : new ScanPipeline(root.pathString(), 0, fingerprints, options));

        NT_VERIFY2(run.waitUntilParked(std::chrono::seconds(10)), "the producer never waited for a release");
        NT_COMPARE(run.delivery->state().emitted, 1);
        NT_COMPARE(run.delivery->state().released, 0);
        NT_COMPARE(run.emittedRows.load(), 4);

        NT_TRY_COMPARE_WITH_TIMEOUT(run.finished, 1, 20000);
        NT_VERIFY(run.waitThread(5000));
        NT_VERIFY(!run.canceled);
        std::sort(run.received.begin(), run.received.end());
        NT_COMPARE(run.received, paths);
        NT_COMPARE(run.delivery->state().emitted, 10);
        NT_COMPARE(run.delivery->state().released, 10);
        NT_COMPARE(run.missingSignals.load(), 0);
    }

    void cancelWakesProducerParkedOnDelivery_data()
    {
        nt::addRow("cancel", false);
        nt::addRow("receiver failure", true);
    }

    // Claim: cancel or a receiver failure wakes a producer parked on an
    // unreleased batch, and the run ends canceled without missing-file detection.
    // Rejects a producer that only wakes when the receiver drains its queue.
    void cancelWakesProducerParkedOnDelivery()
    {
        const bool closeAsFailure = nt::fetch<bool>();
        nt::TempDir root("scan-pipeline-cancel-");
        NT_VERIFY(root.isValid());
        std::unordered_map<std::string, TrackFingerprint> fingerprints;
        for (int i = 0; i < 24; ++i) {
            const auto path = root.filePath(std::to_string(i) + ".wav");
            writeWav(path, 44100, 16, 2, 32);
            fingerprints.emplace(path.string(), TrackFingerprint{0, -1, true});
        }
        fingerprints.emplace(root.filePathString("absent.wav"), TrackFingerprint{0, 1, true});
        ScanPipeline::Options options;
        options.walkerThreads = 1;
        options.tagThreads = 2;
        options.batchSize = 4;
        options.lowPriority = false;
        ThreadedRun run;
        options.delivery = run.delivery;
        run.start(new ScanPipeline(root.pathString(), 0, fingerprints, options));
        NT_VERIFY(run.waitUntilParked(std::chrono::seconds(10)));

        const auto wokeStart = std::chrono::steady_clock::now();
        if (closeAsFailure) {
            run.delivery->close(true);
        } else {
            run.pipeline->cancel();
        }
        // The receiver still services nothing: the wake cannot come from it.
        NT_VERIFY(run.waitThread(5000));
        const auto wokeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - wokeStart).count();
        NT_VERIFY2(wokeMs < 1000, "woke after " + std::to_string(wokeMs) + " ms");
        NT_COMPARE(run.delivery->state().emitted, 1);
        NT_COMPARE(run.missingSignals.load(), 0);
        NT_TRY_COMPARE(run.finished, 1);
        NT_VERIFY(run.canceled);
    }

    void placeholderChunksFollowEnumeration_data()
    {
        nt::addRow("one", 1);
        nt::addRow("remainder", 3);
        nt::addRow("zero means one", 0);
        nt::addRow("larger than the scan", 512);
    }

    // Claim: placeholders arrive in chunks of at most placeholderBatchSize rows,
    // in enumeration order, independent of the tag batch size; a cancel after a
    // chunk emits no further chunk and no missing paths.
    void placeholderChunksFollowEnumeration()
    {
        const int chunkSize = nt::fetch<int>();
        nt::TempDir root("scan-pipeline-chunks-");
        NT_VERIFY(root.isValid());
        for (int i = 0; i < 11; ++i) {
            const std::string sub = "album-" + std::to_string(i % 3);
            NT_VERIFY(root.mkpath(sub));
            writeWav(root.filePath(sub + "/" + std::to_string(i) + ".wav"), 44100, 16, 2, 32);
        }
        DirectoryWalker walker({1, false, nullptr, nullptr});
        std::vector<std::string> expected;
        for (const auto &found : walker.enumerate(root.pathString())) expected.push_back(found.path);
        NT_COMPARE(expected.size(), std::size_t{11});
        ScanPipeline::Options options;
        options.walkerThreads = 1;
        options.batchSize = 2;
        options.placeholderBatchSize = chunkSize;
        options.lowPriority = false;
        const int cap = std::max(1, chunkSize);

        ScanPipeline pipeline(root.pathString(), 0, {}, options);
        std::vector<std::string> delivered;
        int chunks = 0;
        int oversized = 0;
        auto pc = pipeline.enumeratedReady.connectScoped([&](const std::vector<Track> &rows) {
            ++chunks;
            if (rows.empty() || rows.size() > static_cast<std::size_t>(cap)) ++oversized;
            for (const Track &track : rows) delivered.push_back(track.path);
        });
        pipeline.run();
        NT_COMPARE(delivered, expected);
        NT_COMPARE(chunks, (11 + cap - 1) / cap);
        NT_COMPARE(oversized, 0);

        const std::string absent = root.filePathString("absent.wav");
        ScanPipeline canceled(root.pathString(), 0, {{absent, {0, 1, true}}}, options);
        int missingCount = 0;
        std::vector<bool> finishedCanceled;
        auto mc = canceled.missingReady.connectScoped([&](const std::vector<std::string> &) { ++missingCount; });
        auto fc = canceled.finished.connectScoped([&](std::int64_t, std::int64_t, std::int64_t, bool wasCanceled) {
            finishedCanceled.push_back(wasCanceled);
        });
        int canceledChunks = 0;
        auto ec = canceled.enumeratedReady.connectScoped([&](const std::vector<Track> &) {
            ++canceledChunks;
            canceled.cancel();
        });
        canceled.run();
        NT_COMPARE(canceledChunks, 1);
        NT_COMPARE(missingCount, 0);
        NT_COMPARE(finishedCanceled.size(), std::size_t{1});
        NT_VERIFY(finishedCanceled.front());
    }

    // Claim: missing paths are delivered through the gate like any other write,
    // and finished is not emitted until the receiver has released them. Rejects a
    // scan whose completion overtakes the commit of its missing marks.
    void finishedWaitsForMissingRelease()
    {
        nt::TempDir root("scan-pipeline-missing-");
        NT_VERIFY(root.isValid());
        std::unordered_map<std::string, TrackFingerprint> fingerprints;
        for (int i = 0; i < 2; ++i) {
            const auto path = root.filePath(std::to_string(i) + ".wav");
            writeWav(path, 44100, 16, 2, 32);
            const auto info = statFile(path);
            fingerprints.emplace(path.string(), TrackFingerprint{info.mtimeSecs, info.size, true});
        }
        const std::string absent = root.filePathString("absent.wav");
        fingerprints.emplace(absent, TrackFingerprint{0, 1, true});
        ScanPipeline::Options options;
        options.walkerThreads = 1;
        options.lowPriority = false;
        ThreadedRun run;
        options.delivery = run.delivery;
        std::vector<std::string> missing;
        run.start(new ScanPipeline(root.pathString(), 0, fingerprints, options));
        auto missConn = run.pipeline->missingReady.connectScoped([&, loop = run.ownerLoop, tok = run.alive.token()](std::vector<std::string> paths) {
            muzaiten::native::postGuarded(*loop, tok, [&, paths = std::move(paths)]() { missing = paths; });
        });

        NT_VERIFY2(run.waitUntilParked(std::chrono::seconds(10)), "the producer never waited for the missing release");
        NT_TRY_COMPARE(missing, (std::vector<std::string>{absent}));
        NT_WAIT(100);
        NT_COMPARE(run.finished, 0);
        run.delivery->release();
        NT_TRY_COMPARE_WITH_TIMEOUT(run.finished, 1, 5000);
        NT_VERIFY(!run.canceled);
        NT_COMPARE(run.missingSignals.load(), 1);
    }

    void fastFirstPassDefersThenFills()
    {
        nt::TempDir temp("scan-pipeline-fast-");
        NT_VERIFY(temp.isValid());

        const auto musicRoot = temp.filePath("Music");
        const auto albumDir = musicRoot / "Album";
        NT_VERIFY(temp.mkpath("Music/Album"));
        const auto wav16 = albumDir / "01 a.wav";
        const auto wav24 = albumDir / "02 b.wav";
        writeWav(wav16, 44100, 16, 2, 64);
        writeWav(wav24, 48000, 24, 2, 64);

        const std::string connectionName = "scan-test-" + nt::randomUuid();
        Database database(connectionName);
        NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

        // Foreground scan: new files become placeholders, tag read deferred.
        ScanPipeline::Options options;
        options.lowPriority = false;
        {
            ScanPipeline scan(musicRoot.string(), 0, database.trackFingerprints().value(), options);
            const ScanRun run = runPipeline(scan, database, /*ingestPlaceholders=*/true);
            NT_COMPARE(run.placeholderCount, 2); // both files are new
            NT_COMPARE(run.batchTrackCount, 0);  // nothing changed -> no foreground read
        }

        // Visible in the directory view, isolated from the artist/album browse.
        NT_COMPARE(database.tracksForDirectory(albumDir.string()).size(), std::size_t{2});
        NT_VERIFY(database.albumArtists().empty());
        NT_VERIFY(database.allTracksForSearch().empty());
        NT_COMPARE(database.enumeratedOnlyPaths().size(), std::size_t{2});
        NT_COMPARE(database.enumeratedOnlyPaths(albumDir.string()).size(), std::size_t{2});
        NT_VERIFY(!database.trackFingerprints()->at(wav16.string()).metadataScanned);

        // Background fill: read tags for the placeholder backlog.
        {
            const std::vector<std::string> pending = database.enumeratedOnlyPaths();
            ScanPipeline fill(albumDir.string(), pending, options);
            const ScanRun run = runPipeline(fill, database, /*ingestPlaceholders=*/false);
            NT_COMPARE(run.batchTrackCount, 2);
        }

        // Now in the artist/album browse with bit depth populated, no backlog left.
        NT_COMPARE(database.albumArtists().size(), std::size_t{1});
        NT_VERIFY(database.enumeratedOnlyPaths().empty());
        NT_VERIFY(database.trackFingerprints()->at(wav16.string()).metadataScanned);
        const std::vector<Search::SearchRecord> records = database.allTracksForSearch();
        NT_COMPARE(records.size(), std::size_t{2});
        std::vector<int> depths;
        for (const Search::SearchRecord &record : records) {
            depths.push_back(record.bitDepth);
        }
        std::sort(depths.begin(), depths.end());
        NT_COMPARE(depths, (std::vector<int>{16, 24}));

        // Rescan: unchanged + scanned -> all skipped, nothing re-read.
        {
            ScanPipeline rescan(musicRoot.string(), 0, database.trackFingerprints().value(), options);
            const ScanRun run = runPipeline(rescan, database, /*ingestPlaceholders=*/true);
            NT_COMPARE(run.placeholderCount, 0);
            NT_COMPARE(run.batchTrackCount, 0);
        }
    }

    void turboFillReadsEveryFile()
    {
        nt::TempDir temp("scan-pipeline-turbo-");
        NT_VERIFY(temp.isValid());
        const auto albumDir = temp.filePath("Music/Album");
        NT_VERIFY(temp.mkpath("Music/Album"));

        constexpr int kFiles = 50;
        char buf[16];
        for (int i = 0; i < kFiles; ++i) {
            std::snprintf(buf, sizeof(buf), "%03d.wav", i);
            writeWav(albumDir / buf, 44100, 16, 2, 32);
        }

        const std::string connectionName = "scan-turbo-" + nt::randomUuid();
        Database database(connectionName);
        NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

        // Over-provisioned (Turbo) worker pool + the adaptive gate must read every file
        // exactly once with no lost rows or hang.
        ScanPipeline::Options options;
        options.lowPriority = false;
        options.profile = ScanPipeline::Profile::Turbo;
        options.batchSize = 4; // many controller ticks

        std::vector<std::string> paths;
        for (int i = 0; i < kFiles; ++i) {
            std::snprintf(buf, sizeof(buf), "%03d.wav", i);
            paths.push_back((albumDir / buf).string());
        }
        ScanPipeline fill(albumDir.string(), paths, options);
        const ScanRun run = runPipeline(fill, database, /*ingestPlaceholders=*/false);
        NT_COMPARE(run.batchTrackCount, kFiles);
        NT_COMPARE(database.allTracksForSearch().size(), static_cast<std::size_t>(kFiles));

        // The streaming cursor must yield the same rows, honoring the batch cap and
        // actually chunking (not one big read).
        auto cursor = database.beginTrackSearchStream();
        NT_VERIFY(cursor != nullptr);
        std::vector<Search::SearchRecord> batch;
        int streamed = 0;
        int batches = 0;
        while (cursor->nextBatch(7, batch)) {
            NT_VERIFY(!batch.empty());
            NT_VERIFY(batch.size() <= 7);
            streamed += static_cast<int>(batch.size());
            ++batches;
        }
        NT_VERIFY(batch.empty()); // drained
        NT_COMPARE(streamed, kFiles);
        NT_VERIFY(batches > 1);
    }

    void audioExtensionsAreSupported()
    {
        const std::vector<std::string> supported = {
            "aac", "aif", "aifc", "aiff", "ape", "dff", "dsdiff", "dsf", "flac",
            "m4a", "m4b", "mka", "mp2", "mp3", "mpc", "oga", "ogg", "ogx",
            "opus", "tta", "wav", "wma", "wv",
        };
        for (const std::string &extension : supported) {
            NT_VERIFY2(LibraryScanner::isSupportedAudioFile(
                           "/music/example." + muzaiten::native::toUpperAscii(extension)),
                       extension);
        }

        NT_VERIFY(!LibraryScanner::isSupportedAudioFile("/music/example.ogx.txt"));
        NT_VERIFY(!LibraryScanner::isSupportedAudioFile("/music/example.mkv"));
        // Video containers stay out; MP4-family audio is reached through m4a/m4b.
        NT_VERIFY(!LibraryScanner::isSupportedAudioFile("/music/example.mp4"));
    }

    void directoryExclusionsSkipTrashCustomGlobsUnreadableAndRetire()
    {
        nt::TempDir tmp("scan-pipeline-excl-");
        NT_VERIFY(tmp.isValid());
        const auto root = tmp.filePath("library");
        const std::string rootStd = root.string();
        const auto keepDir = root / "Artist/Album";
        const auto trashUidDir = root / ".Trash-1000/files";
        const auto trashDotDir = root / ".Trash";
        const auto lostFoundDir = root / "lost+found";
        const auto customGlobDir = root / "tmp-staging";
        const auto archiveOldDir = root / "archive/old";
        const auto nestedArchiveOldDir = root / "keep/archive/old";
        for (const std::string_view rel : {"library/Artist/Album", "library/.Trash-1000/files",
                                           "library/.Trash", "library/lost+found",
                                           "library/tmp-staging", "library/archive/old",
                                           "library/keep/archive/old"}) {
            NT_VERIFY(tmp.mkpath(rel));
        }

        const auto keepWav = keepDir / "01.wav";
        const auto trashUidWav = trashUidDir / "deleted.wav";
        const auto trashDotWav = trashDotDir / "trash.wav";
        const auto lostFoundWav = lostFoundDir / "orphan.wav";
        const auto customGlobWav = customGlobDir / "wip.wav";
        const auto archiveOldWav = archiveOldDir / "old.wav";
        const auto nestedArchiveOldWav = nestedArchiveOldDir / "nested.wav";
        for (const auto &f : {keepWav, trashUidWav, trashDotWav, lostFoundWav,
                              customGlobWav, archiveOldWav, nestedArchiveOldWav}) {
            writeWav(f, 44100, 16, 2, 32);
        }
        const std::string keepWavStd = keepWav.string();
        const std::string trashUidWavStd = trashUidWav.string();
        const std::string trashDotWavStd = trashDotWav.string();
        const std::string lostFoundWavStd = lostFoundWav.string();
        const std::string customGlobWavStd = customGlobWav.string();
        const std::string archiveOldWavStd = archiveOldWav.string();
        const std::string nestedArchiveOldWavStd = nestedArchiveOldWav.string();

        // 1. Default exclusions skip .Trash-1000, .Trash, and lost+found while indexing normal dirs.
        {
            Database db("excl-default-" + nt::randomUuid());
            NT_VERIFY(db.open(tmp.filePathString("default.sqlite")));
            ScanPipeline::Options opts;
            opts.walkerThreads = 2;
            opts.tagThreads = 2;
            opts.lowPriority = false;
            ScanPipeline scan(rootStd, 0, {}, opts);
            int warningCount = 0;
            auto wc = scan.enumerationIncomplete.connectScoped([&](const std::string &, bool) { ++warningCount; });
            runPipeline(scan, db, /*ingestPlaceholders=*/true);
            NT_COMPARE(warningCount, 0);

            const auto fps = db.trackFingerprints().value();
            NT_VERIFY(fps.contains(keepWavStd));
            NT_VERIFY(fps.contains(customGlobWavStd));
            NT_VERIFY(fps.contains(archiveOldWavStd));
            NT_VERIFY(fps.contains(nestedArchiveOldWavStd));
            NT_VERIFY(!fps.contains(trashUidWavStd));
            NT_VERIFY(!fps.contains(trashDotWavStd));
            NT_VERIFY(!fps.contains(lostFoundWavStd));
        }

        // 2. Custom glob (tmp-*) and root-relative path (archive/old, NOT keep/archive/old).
        {
            Database db("excl-custom-" + nt::randomUuid());
            NT_VERIFY(db.open(tmp.filePathString("custom.sqlite")));
            ScanPipeline::Options opts;
            opts.walkerThreads = 2;
            opts.tagThreads = 2;
            opts.lowPriority = false;
            opts.excludedDirectories = muzaiten::scanner::defaultExcludedDirectories();
            opts.excludedDirectories.push_back(" tmp-* ");
            opts.excludedDirectories.push_back("/archive/old/");
            ScanPipeline scan(rootStd, 0, {}, opts);
            runPipeline(scan, db, /*ingestPlaceholders=*/true);

            const auto fps = db.trackFingerprints().value();
            NT_VERIFY(fps.contains(keepWavStd));
            NT_VERIFY(fps.contains(nestedArchiveOldWavStd));
            NT_VERIFY(!fps.contains(customGlobWavStd));
            NT_VERIFY(!fps.contains(archiveOldWavStd));
            NT_VERIFY(!fps.contains(trashUidWavStd));
        }

        // 3. Explicit empty list override scans .Trash-1000 and all system dirs.
        {
            Database db("excl-empty-" + nt::randomUuid());
            NT_VERIFY(db.open(tmp.filePathString("empty.sqlite")));
            ScanPipeline::Options opts;
            opts.walkerThreads = 2;
            opts.tagThreads = 2;
            opts.lowPriority = false;
            opts.excludedDirectories = {};
            ScanPipeline scan(rootStd, 0, {}, opts);
            runPipeline(scan, db, /*ingestPlaceholders=*/true);

            const auto fps = db.trackFingerprints().value();
            NT_VERIFY(fps.contains(keepWavStd));
            NT_VERIFY(fps.contains(trashUidWavStd));
            NT_VERIFY(fps.contains(trashDotWavStd));
            NT_VERIFY(fps.contains(lostFoundWavStd));
            NT_VERIFY(fps.contains(customGlobWavStd));
            NT_VERIFY(fps.contains(archiveOldWavStd));
        }

        // 4. Rescan after adding a directory to excludedDirectories retains previously indexed tracks
        //    non-destructively (no false disappearance in Legacy or Core mode) while hiding them at read time.
        {
            Database db("excl-retain-" + nt::randomUuid());
            NT_VERIFY(db.open(tmp.filePathString("retain.sqlite")));
            db.setGuessedPlaceholdersVisible(true);
            ScanRoot sr;
            sr.path = rootStd;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            NT_VERIFY(db.saveScanRoot(sr));

            ScanPipeline::Options opts;
            opts.walkerThreads = 2;
            opts.tagThreads = 2;
            opts.lowPriority = false;
            opts.profile = ScanPipeline::Profile::Turbo;
            opts.guessPlaceholders = true;
            ScanPipeline initial(rootStd, 0, {}, opts);
            runPipeline(initial, db, /*ingestPlaceholders=*/true);
            ScanPipeline fill(rootStd, std::vector<std::string>{keepWavStd, archiveOldWavStd, nestedArchiveOldWavStd}, opts);
            runPipeline(fill, db, /*ingestPlaceholders=*/false);
            NT_VERIFY(db.trackFingerprints().value().contains(archiveOldWavStd));
            NT_VERIFY(db.trackFingerprints().value().at(keepWavStd).metadataScanned);
            NT_VERIFY(db.trackFingerprints().value().at(archiveOldWavStd).metadataScanned);

            // Legacy rescan must NOT mark excluded tracks as missing.
            opts.excludedDirectories.push_back("archive/old");
            ScanPipeline rescan(rootStd, 0, db.trackFingerprints().value(), opts);
            std::vector<std::string> retired;
            int warningCount = 0;
            auto wc = rescan.enumerationIncomplete.connectScoped([&](const std::string &, bool) { ++warningCount; });
            auto mc = rescan.missingReady.connectScoped([&](const std::vector<std::string> &paths) {
                retired.insert(retired.end(), paths.begin(), paths.end());
            });
            runPipeline(rescan, db, /*ingestPlaceholders=*/true);
            NT_COMPARE(warningCount, 0);
            NT_VERIFY(!std::ranges::contains(retired, archiveOldWavStd));
            NT_VERIFY(!std::ranges::contains(retired, keepWavStd));
            NT_VERIFY(!std::ranges::contains(retired, nestedArchiveOldWavStd));
            NT_VERIFY(db.trackFingerprints().value().contains(archiveOldWavStd));
            NT_VERIFY(!db.trackFingerprints().value().at(archiveOldWavStd).missing);

            // Read-time hiding in Database: excluded tracks vanish from browse/search/directories
            // immediately on setting change without rescanning, while direct lookup stays intact.
            const std::string searchTokenBefore = db.searchContentState().revisionToken;
            NT_VERIFY(db.setSetting("scan.excludedDirectories",
                                    "[\".Trash-*\",\"archive/old\"]"));
            const std::string searchTokenAfter = db.searchContentState().revisionToken;
            NT_COMPARE(searchTokenAfter.size(), std::size_t{32});
            NT_VERIFY(searchTokenAfter != searchTokenBefore);

            const auto searchRecords = db.allTracksForSearch();
            const auto hasSearchPath = [&](const std::string &p) {
                return std::ranges::any_of(searchRecords, [&](const Search::SearchRecord &r) { return r.path == p; });
            };
            NT_VERIFY(!hasSearchPath(archiveOldWavStd));
            NT_VERIFY(hasSearchPath(keepWavStd));
            NT_VERIFY(hasSearchPath(nestedArchiveOldWavStd));
            NT_VERIFY(!db.trackForPath(archiveOldWavStd).path.empty());
            NT_VERIFY(db.tracksForDirectory(rootStd + "/archive/old").empty());

            // Clearing the exclusion restores visibility immediately with zero rescan.
            NT_VERIFY(db.setSetting("scan.excludedDirectories", "[]"));
            const auto restoredRecords = db.allTracksForSearch();
            NT_VERIFY(std::ranges::any_of(restoredRecords,
                [&](const Search::SearchRecord &r) { return r.path == archiveOldWavStd; }));

            // Core placement mode rescan must NOT emit an absence sighting (std::nullopt) for excluded paths.
            ScanPipeline::Options coreOpts;
            coreOpts.walkerThreads = 2;
            coreOpts.tagThreads = 2;
            coreOpts.lowPriority = false;
            coreOpts.excludedDirectories = muzaiten::scanner::defaultExcludedDirectories();
            coreOpts.excludedDirectories.push_back("archive/old");
            coreOpts.delivery = std::make_shared<ScanDelivery>();
            coreOpts.loadFilePlacements = [&]() -> std::expected<ScanPipeline::PlacementMap, std::string> {
                ScanPipeline::PlacementMap map;
                ScanFileState present;
                present.version = 1;
                present.present = true;
                present.signature = {100, 1000, 0};
                map.emplace("archive/old/d.wav", present);
                map.emplace("keep/deleted.wav", present);
                return map;
            };
            ScanPipeline coreScan(rootStd, 0, {}, coreOpts);
            std::vector<std::string> coreAbsent;
            auto fpc = coreScan.filePlacementsReady.connectScoped(
                    [&](const ScanFileChanges &changes) {
                for (const auto &ch : changes) {
                    if (!ch.signature.has_value()) {
                        coreAbsent.push_back(ch.relativePath);
                    }
                }
                coreOpts.delivery->release();
            });
            int coreDoneCount = 0;
            auto fdc = coreScan.finished.connectScoped([&](std::int64_t, std::int64_t, std::int64_t, bool) { ++coreDoneCount; });
            coreScan.run();
            NT_COMPARE(coreDoneCount, 1);
            NT_VERIFY(!std::ranges::contains(coreAbsent, std::string("archive/old/d.wav")));
            NT_VERIFY(std::ranges::contains(coreAbsent, std::string("keep/deleted.wav")));
        }

        // 4b. Direct unit checks for DirectoryExclusionMatcher path/JSON helpers.
        {
            using muzaiten::scanner::DirectoryExclusionMatcher;
            const std::vector<std::string> patterns = {".Trash-*", "archive/old", "*/temp"};
            const DirectoryExclusionMatcher matcher(patterns);
            const std::optional<std::vector<std::string>> roots(
                std::in_place, std::vector<std::string>{"/music"});

            NT_VERIFY(matcher.matchesPathUnderRoot("archive/old/sub/track.flac", true));
            NT_VERIFY(matcher.matchesPathUnderRoot("archive/old", false));
            NT_VERIFY(!matcher.matchesPathUnderRoot("keep/archive/old/track.flac", true));
            NT_VERIFY(matcher.matchesPathUnderRoot("artist/temp/song.wav", true));
            NT_VERIFY(matcher.matchesPathUnderRoot("a/b/.Trash-1000/c.wav", true));
            NT_VERIFY(!matcher.matchesPathUnderRoot(".Trash-1000", true));

            NT_VERIFY(matcher.matchesAbsolutePath("/music/archive/old/sub/track.flac", roots, true));
            NT_VERIFY(!matcher.matchesAbsolutePath("/music/keep/archive/old/track.flac", roots, true));
            NT_VERIFY(matcher.matchesAbsolutePath("/music/sub/.Trash-1000/track.flac", roots, true));
            NT_VERIFY(!matcher.matchesAbsolutePath("/music/archive/old/track.flac", std::nullopt, true));
            NT_VERIFY(matcher.matchesAbsolutePath("/music/sub/.Trash-1000/track.flac", std::nullopt, true));

            NT_COMPARE(DirectoryExclusionMatcher::canonicalKey({"b", "a", "b"}),
                       DirectoryExclusionMatcher::canonicalKey({"a", "b"}));
            NT_VERIFY(DirectoryExclusionMatcher::parseJsonArrayOrDefaults("[]").empty());
            NT_COMPARE(DirectoryExclusionMatcher::parseJsonArrayOrDefaults(""),
                       muzaiten::scanner::defaultExcludedDirectories());
            NT_COMPARE(DirectoryExclusionMatcher::parseJsonArrayOrDefaults("[\"archive/old\", \".Trash-*\"]"),
                       (std::vector<std::string>{"archive/old", ".Trash-*"}));
        }

        // 5. Unreadable 0000-mode excluded directory does NOT trip enumerationIncomplete.
        if (::geteuid() != 0) {
            const auto lockedTrash = root / ".Trash-1000";
            const auto restore = nt::makeScopeGuard([&] {
                (void)::chmod(lockedTrash.c_str(), 0700);
            });
            NT_COMPARE(::chmod(lockedTrash.c_str(), 0), 0);

            Database db("excl-locked-" + nt::randomUuid());
            NT_VERIFY(db.open(tmp.filePathString("locked_trash.sqlite")));
            ScanPipeline::Options opts;
            opts.walkerThreads = 2;
            opts.tagThreads = 2;
            opts.lowPriority = false;
            ScanPipeline scan(rootStd, 0, {}, opts);
            int warningCount = 0;
            auto wc = scan.enumerationIncomplete.connectScoped([&](const std::string &, bool) { ++warningCount; });
            runPipeline(scan, db, /*ingestPlaceholders=*/true);
            NT_COMPARE(warningCount, 0);

            const auto fps = db.trackFingerprints().value();
            NT_VERIFY(fps.contains(keepWavStd));
            NT_VERIFY(!fps.contains(trashUidWavStd));
        }
    }

    // Claim: Core reads run ahead of a busy writer, up to a limit, and arrive in
    // file order. Rejects a reader that opens the next file only once the writer
    // took the last one, and a reader that piles up results.
    void coreReadsRunAheadOfTheWriter()
    {
        constexpr int count = 60;
        nt::TempDir root("scan-pipeline-ahead-");
        NT_VERIFY(root.isValid());
        std::vector<muzaiten::domain::PendingFileRead> files;
        std::vector<std::string> names;
        for (int i = 0; i < count; ++i) {
            const auto name = std::format("{:02d}.wav", i);
            writeWav(root.filePath(name), 44100, 16, 2, 2048);
            const auto seen = scanPathWitness(root.filePathString(name));
            NT_VERIFY(seen);
            files.push_back({{{1, 1, "generation"}, name, {"file-" + name, 1}, seen->signature}, root.filePathString(name)});
            names.push_back(name);
        }
        const int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        NT_VERIFY(watch >= 0);
        NT_VERIFY(inotify_add_watch(watch, root.pathString().c_str(), IN_OPEN) >= 0);
        std::set<std::string> opened;
        const auto look = [&] {
            alignas(inotify_event) std::array<char, 16384> buffer;
            for (ssize_t size; (size = ::read(watch, buffer.data(), buffer.size())) > 0;) {
                for (ssize_t at = 0; at < size;) {
                    const auto *event = reinterpret_cast<const inotify_event *>(buffer.data() + at);
                    if (event->len) opened.insert(event->name);
                    at += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
                }
            }
            return opened.size();
        };

        ScanPipeline::Options options;
        options.tagThreads = 4;
        options.walkerThreads = 1;
        options.lowPriority = false;
        options.delivery = std::make_shared<ScanDelivery>();
        for (const bool cancel : {false, true}) {
            options.delivery = std::make_shared<ScanDelivery>();
            look();
            opened.clear();
            ScanPipeline fill(root.pathString(), {}, options);
            fill.selectFileFill([page = files](const std::vector<std::string> &) mutable { return std::exchange(page, {}); });
            std::vector<std::string> order;
            std::atomic_bool taking = false, done = false, failed = false;
            const auto received = fill.fileReadReady.connectScoped([&](const muzaiten::domain::PendingFileRead &file,
                const std::optional<ScanReadWitness> &witness, const auto &...) {
                failed = failed || !witness;
                order.push_back(file.target.relativePath);
                if (taking) options.delivery->release();
            });
            const auto finished = fill.finished.connectScoped([&](std::int64_t, std::int64_t, std::int64_t, bool canceled) {
                failed = failed || canceled != cancel;
                done = true;
            });
            std::jthread producer([&] { fill.run(); });
            // A failed check must still let the producer end.
            const auto stop = std::unique_ptr<ScanPipeline, void (*)(ScanPipeline *)>(
                &fill, [](ScanPipeline *pipeline) { pipeline->cancel(); });
            NT_VERIFY2(nt::waitFor([&] { return look() >= 6; }, 5000), "reads stopped at the first undelivered song");
            // Give a reader without a limit time to open everything.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            NT_VERIFY2(look() <= 16, "finished reads piled up behind the writer");
            if (cancel) {
                fill.cancel();
                NT_VERIFY(nt::waitFor([&] { return done.load(); }, 5000));
                producer.join();
                NT_COMPARE(order.size(), std::size_t{1});
            } else {
                taking = true;
                options.delivery->release();
                NT_VERIFY(nt::waitFor([&] { return done.load(); }, 10000));
                producer.join();
                NT_COMPARE(order, names);
            }
            NT_VERIFY(!failed);
        }
        ::close(watch);
    }

    void failedPlacementUnchangedSignatureRetryPolicy()
    {
        nt::TempDir root("scan-pipeline-retry-");
        NT_VERIFY(root.isValid());

        const auto failedUnchanged = root.filePath("failed_unchanged.wav");
        const auto failedCurrentOnly = root.filePath("failed_current_only.wav");
        const auto failedModified = root.filePath("failed_modified.wav");
        const auto staleFailure = root.filePath("stale_failure.wav");

        writeWav(failedUnchanged, 44100, 16, 2, 32);
        writeWav(failedCurrentOnly, 44100, 16, 2, 48);
        writeWav(failedModified, 44100, 16, 2, 64);
        writeWav(staleFailure, 44100, 16, 2, 80);

        const auto observed = DirectoryWalker({1, false}).enumerate(root.pathString());
        const auto findObserved = [&](const std::filesystem::path &absPath) -> std::optional<ScanReadWitness> {
            const auto it = std::ranges::find(observed, absPath.string(), &DirectoryWalker::Found::path);
            if (it == observed.end()) return std::nullopt;
            return it->observed;
        };

        const auto obsUnchanged = findObserved(failedUnchanged);
        const auto obsCurrentOnly = findObserved(failedCurrentOnly);
        const auto obsModified = findObserved(failedModified);
        const auto obsStale = findObserved(staleFailure);
        NT_VERIFY(obsUnchanged.has_value());
        NT_VERIFY(obsCurrentOnly.has_value());
        NT_VERIFY(obsModified.has_value());
        NT_VERIFY(obsStale.has_value());

        // Build an older captured witness that differs from the current file on disk,
        // simulating a previously captured file that was later edited and failed capture.
        ScanReadWitness olderWitness = *obsUnchanged;
        olderWitness.signature.size = obsUnchanged->signature.size > 0 ? obsUnchanged->signature.size - 1 : 1;
        olderWitness.ctimeSeconds = obsUnchanged->ctimeSeconds - 10;

        ScanFileSignature modifiedSignature = obsModified->signature;
        modifiedSignature.size = obsModified->signature.size > 0 ? obsModified->signature.size - 1 : 1;

        const ScanPipeline::PlacementMap known{
            {"failed_unchanged.wav",
                {obsUnchanged->signature, 3, true, true, olderWitness, false, true}},
            {"failed_current_only.wav",
                {obsCurrentOnly->signature, 3, true, false, olderWitness, false, true}},
            {"failed_modified.wav",
                {modifiedSignature, 3, true, true, std::nullopt, false, true}},
            {"stale_failure.wav",
                {obsStale->signature, 3, true, true, std::nullopt, false, false}},
        };

        struct RunResult {
            std::vector<std::string> reads;
            std::vector<std::string> emittedPaths;
            std::vector<std::string> rereadPaths;
            std::int64_t skipped = -1;
        };

        const auto runCoreScan = [&](bool forceFullRescan) {
            RunResult result;
            ScanPipeline::Options options;
            options.walkerThreads = 1;
            options.tagThreads = 1;
            options.lowPriority = false;
            options.forceFullRescan = forceFullRescan;
            options.delivery = std::make_shared<ScanDelivery>();

            ScanPipeline core(root.pathString(), 0, {}, options);
            core.selectFilePlacements([&] { return known; }, [&](const std::vector<std::string> &paths) {
                result.reads.insert(result.reads.end(), paths.begin(), paths.end());
                return ScanPipeline::FileReadList{};
            });
            auto sc1 = core.fileScanStarted.connectScoped([&] { options.delivery->release(); });
            auto sc2 = core.filePlacementsReady.connectScoped([&](const ScanFileChanges &changes) {
                for (const auto &change : changes) {
                    result.emittedPaths.push_back(change.relativePath);
                    if (change.reread) result.rereadPaths.push_back(change.relativePath);
                }
                options.delivery->release();
            });
            auto sc3 = core.finished.connectScoped([&](std::int64_t, std::int64_t, std::int64_t skipped, bool canceled) {
                NT_VERIFY(!canceled);
                result.skipped = skipped;
            });
            core.run();
            std::ranges::sort(result.reads);
            std::ranges::sort(result.emittedPaths);
            std::ranges::sort(result.rereadPaths);
            return result;
        };

        // Normal scan skips unchanged current-version failures (even with an older captured witness),
        // while still retrying modified failed files and stale failure rows.
        const auto normal = runCoreScan(/*forceFullRescan=*/false);
        NT_COMPARE(normal.skipped, std::int64_t{2});
        NT_VERIFY(normal.reads == (std::vector<std::string>{"failed_modified.wav", "stale_failure.wav"}));
        NT_VERIFY(normal.emittedPaths == (std::vector<std::string>{"failed_modified.wav", "stale_failure.wav"}));
        NT_VERIFY(std::ranges::find(normal.rereadPaths, std::string("stale_failure.wav")) != normal.rereadPaths.end());

        // Forced rescan retries every file, including unchanged current-version failures.
        const auto forced = runCoreScan(/*forceFullRescan=*/true);
        const std::vector<std::string> allFour{
            "failed_current_only.wav", "failed_modified.wav", "failed_unchanged.wav", "stale_failure.wav"};
        NT_COMPARE(forced.skipped, std::int64_t{0});
        NT_VERIFY(forced.reads == allFour);
        NT_VERIFY(forced.emittedPaths == allFour);
        NT_VERIFY(forced.rereadPaths == allFour);
    }
};

NT_MAIN(ScanPipelineTest)
