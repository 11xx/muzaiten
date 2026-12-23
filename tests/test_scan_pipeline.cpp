#include "db/Database.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/DirectoryWalker.h"
#include "scanner/LibraryScanner.h"
#include "scanner/ScanDelivery.h"
#include "native/EventLoop.h"
#include "scanner/ScanPipeline.h"

#include <QByteArray>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QThread>
#include <unistd.h>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

// Integration test for the fast-first-pass scan: a real ScanPipeline drives a
// real Database over hand-written WAV files (no encoder dependency), exercising
// the deferred-placeholder partition, the fill-mode tag read, bit-depth
// extraction, browse isolation, and the incremental-rescan diff.
class ScanPipelineTest final : public QObject {
    Q_OBJECT

private slots:
    void fastFirstPassDefersThenFills();
    void turboFillReadsEveryFile();
    void audioExtensionsAreSupported();
    void unreadableDirectoryDoesNotMarkTracksMissing();
    void tagBatchesWaitForReceiverRelease_data();
    void tagBatchesWaitForReceiverRelease();
    void cancelWakesProducerParkedOnDelivery_data();
    void cancelWakesProducerParkedOnDelivery();
    void placeholderChunksFollowEnumeration_data();
    void placeholderChunksFollowEnumeration();
    void finishedWaitsForMissingRelease();
    void directoryExclusionsSkipTrashCustomGlobsUnreadableAndRetire();
    void failedPlacementUnchangedSignatureRetryPolicy();

private:
    static void writeWav(const QString &path, int sampleRate, int bitsPerSample, int channels, int frames);
};

namespace {

void appendLe16(QByteArray &b, quint16 v)
{
    b.append(static_cast<char>(v & 0xff));
    b.append(static_cast<char>((v >> 8) & 0xff));
}

void appendLe32(QByteArray &b, quint32 v)
{
    b.append(static_cast<char>(v & 0xff));
    b.append(static_cast<char>((v >> 8) & 0xff));
    b.append(static_cast<char>((v >> 16) & 0xff));
    b.append(static_cast<char>((v >> 24) & 0xff));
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
    pipeline.run();  // synchronous; direct connections fire inline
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
    QStringList received;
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
                for (const Track &track : tracks) received.append(QString::fromStdString(track.path));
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

void ScanPipelineTest::writeWav(const QString &path, int sampleRate, int bitsPerSample, int channels, int frames)
{
    const int bytesPerSample = bitsPerSample / 8;
    const int dataSize = frames * channels * bytesPerSample;
    const int byteRate = sampleRate * channels * bytesPerSample;

    QByteArray wav;
    wav.append("RIFF");
    appendLe32(wav, static_cast<quint32>(36 + dataSize));
    wav.append("WAVE");
    wav.append("fmt ");
    appendLe32(wav, 16);                                              // PCM fmt chunk size
    appendLe16(wav, 1);                                              // PCM
    appendLe16(wav, static_cast<quint16>(channels));
    appendLe32(wav, static_cast<quint32>(sampleRate));
    appendLe32(wav, static_cast<quint32>(byteRate));
    appendLe16(wav, static_cast<quint16>(channels * bytesPerSample)); // block align
    appendLe16(wav, static_cast<quint16>(bitsPerSample));
    wav.append("data");
    appendLe32(wav, static_cast<quint32>(dataSize));
    wav.append(QByteArray(dataSize, 0));

    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(wav), static_cast<qint64>(wav.size()));
    file.close();
}

void ScanPipelineTest::unreadableDirectoryDoesNotMarkTracksMissing()
{
    if (geteuid() == 0) QSKIP("Root bypasses directory permissions");
    QTemporaryDir root;
    const QString blocked = root.filePath(QStringLiteral("unreadable"));
    QVERIFY(QDir().mkpath(blocked));
    const auto restore = qScopeGuard([&] { QFile::setPermissions(blocked, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); });
    QVERIFY(QFile::setPermissions(blocked, {}));
    std::unordered_map<std::string, TrackFingerprint> fingerprints;
    fingerprints.emplace((blocked + QStringLiteral("/known.flac")).toStdString(), TrackFingerprint{});
    ScanPipeline pipeline(root.path().toStdString(), 0, fingerprints, {});
    const auto good = root.filePath(QStringLiteral("readable.wav"));
    writeWav(good, 44100, 16, 2, 32);
    int missingCount = 0;
    QStringList warnings;
    std::vector<std::vector<Track>> tags;
    auto c1 = pipeline.missingReady.connectScoped([&](const std::vector<std::string> &) { ++missingCount; });
    auto c2 = pipeline.enumerationIncomplete.connectScoped([&](const std::string &reason, bool) { warnings.append(QString::fromStdString(reason)); });
    auto c3 = pipeline.batchReady.connectScoped([&](std::vector<Track> batch) { tags.push_back(std::move(batch)); });
    pipeline.run();
    QCOMPARE(missingCount, 0);
    QCOMPARE(tags.size(), std::size_t{1});
    QCOMPARE(tags.front().front().path, good.toStdString());
    QCOMPARE(warnings.size(), 1);
    QVERIFY(warnings.first().contains(blocked));

    // A partial Core scan can capture new and previously pending sightings,
    // but cannot retire a placement behind the unreadable directory.
    const auto second = root.filePath(QStringLiteral("new.wav"));
    writeWav(second, 48000, 16, 2, 32);
    const auto observed = DirectoryWalker({1, false}).enumerate(root.path().toStdString());
    auto previous = std::ranges::find(observed, good.toStdString(), &DirectoryWalker::Found::path);
    QVERIFY(previous != observed.end());
    ScanPipeline::PlacementMap known{
        {"readable.wav", {previous->observed.signature, 1, true, false, {}, true}},
        {"unreadable/known.flac", {previous->observed.signature, 1, true, false, {}, true}}};
    ScanPipeline::Options options;
    options.delivery = std::make_shared<ScanDelivery>();
    ScanPipeline core(root.path().toStdString(), 0, {}, options);
    std::vector<std::string> reads;
    QStringList retired;
    core.selectFilePlacements([&] { return known; }, [&](const std::vector<std::string> &paths) {
        reads.insert(reads.end(), paths.begin(), paths.end());
        return ScanPipeline::FileReadList{};
    });
    auto sc1 = core.fileScanStarted.connectScoped([&] { options.delivery->release(); });
    auto sc2 = core.filePlacementsReady.connectScoped([&](const ScanFileChanges &changes) {
        for (const auto &change : changes)
            if (!change.signature) retired.append(QString::fromStdString(change.relativePath));
        options.delivery->release();
    });
    core.run();
    std::ranges::sort(reads);
    QVERIFY(reads == (std::vector<std::string>{"new.wav", "readable.wav"}));
    QVERIFY(retired.isEmpty());
}

void ScanPipelineTest::tagBatchesWaitForReceiverRelease_data()
{
    QTest::addColumn<bool>("fill");
    QTest::newRow("changed-file scan") << false;
    QTest::newRow("background fill") << true;
}

// Claim: a stalled receiver holds one emitted tag batch, not the whole read.
// Rejects a producer that keeps emitting batches nobody has committed.
void ScanPipelineTest::tagBatchesWaitForReceiverRelease()
{
    QFETCH(bool, fill);
    QTemporaryDir root;
    QVERIFY(root.isValid());
    std::unordered_map<std::string, TrackFingerprint> fingerprints;
    QStringList paths;
    std::vector<std::string> pathsStd;
    for (int i = 0; i < 40; ++i) {
        const QString path = root.filePath(QStringLiteral("%1.wav").arg(i, 2, 10, QLatin1Char('0')));
        writeWav(path, 44100, 16, 2, 32);
        paths.append(path);
        pathsStd.push_back(path.toStdString());
        // Known and scanned, but with a stale size: every file is re-read.
        fingerprints.emplace(path.toStdString(), TrackFingerprint{QFileInfo(path).lastModified().toSecsSinceEpoch(), -1, true});
    }
    ScanPipeline::Options options;
    options.walkerThreads = 1;
    options.tagThreads = 2;
    options.batchSize = 4;
    options.lowPriority = false;
    ThreadedRun run;
    options.delivery = run.delivery;
    run.start(fill ? new ScanPipeline(root.path().toStdString(), pathsStd, options)
                   : new ScanPipeline(root.path().toStdString(), 0, fingerprints, options));

    QVERIFY2(run.waitUntilParked(std::chrono::seconds(10)), "the producer never waited for a release");
    QCOMPARE(run.delivery->state().emitted, 1);
    QCOMPARE(run.delivery->state().released, 0);
    QCOMPARE(run.emittedRows.load(), 4);

    QTRY_COMPARE_WITH_TIMEOUT(run.finished, 1, 20000);
    QVERIFY(run.waitThread(5000));
    QVERIFY(!run.canceled);
    run.received.sort();
    QCOMPARE(run.received, paths);
    QCOMPARE(run.delivery->state().emitted, 10);
    QCOMPARE(run.delivery->state().released, 10);
    QCOMPARE(run.missingSignals.load(), 0);
}

void ScanPipelineTest::cancelWakesProducerParkedOnDelivery_data()
{
    QTest::addColumn<bool>("closeAsFailure");
    QTest::newRow("cancel") << false;
    QTest::newRow("receiver failure") << true;
}

// Claim: cancel or a receiver failure wakes a producer parked on an
// unreleased batch, and the run ends canceled without missing-file detection.
// Rejects a producer that only wakes when the receiver drains its queue.
void ScanPipelineTest::cancelWakesProducerParkedOnDelivery()
{
    QFETCH(bool, closeAsFailure);
    QTemporaryDir root;
    QVERIFY(root.isValid());
    std::unordered_map<std::string, TrackFingerprint> fingerprints;
    for (int i = 0; i < 24; ++i) {
        const QString path = root.filePath(QStringLiteral("%1.wav").arg(i));
        writeWav(path, 44100, 16, 2, 32);
        fingerprints.emplace(path.toStdString(), TrackFingerprint{0, -1, true});
    }
    fingerprints.emplace(root.filePath(QStringLiteral("absent.wav")).toStdString(), TrackFingerprint{0, 1, true});
    ScanPipeline::Options options;
    options.walkerThreads = 1;
    options.tagThreads = 2;
    options.batchSize = 4;
    options.lowPriority = false;
    ThreadedRun run;
    options.delivery = run.delivery;
    run.start(new ScanPipeline(root.path().toStdString(), 0, fingerprints, options));
    QVERIFY(run.waitUntilParked(std::chrono::seconds(10)));

    QElapsedTimer woke;
    woke.start();
    if (closeAsFailure) {
        run.delivery->close(true);
    } else {
        run.pipeline->cancel();
    }
    // The receiver still services nothing: the wake cannot come from it.
    QVERIFY(run.waitThread(5000));
    QVERIFY2(woke.elapsed() < 1000, qPrintable(QStringLiteral("woke after %1 ms").arg(woke.elapsed())));
    QCOMPARE(run.delivery->state().emitted, 1);
    QCOMPARE(run.missingSignals.load(), 0);
    QTRY_COMPARE(run.finished, 1);
    QVERIFY(run.canceled);
}

void ScanPipelineTest::placeholderChunksFollowEnumeration_data()
{
    QTest::addColumn<int>("chunkSize");
    QTest::newRow("one") << 1;
    QTest::newRow("remainder") << 3;
    QTest::newRow("zero means one") << 0;
    QTest::newRow("larger than the scan") << 512;
}

// Claim: placeholders arrive in chunks of at most placeholderBatchSize rows,
// in enumeration order, independent of the tag batch size; a cancel after a
// chunk emits no further chunk and no missing paths.
void ScanPipelineTest::placeholderChunksFollowEnumeration()
{
    QFETCH(int, chunkSize);
    QTemporaryDir root;
    QVERIFY(root.isValid());
    for (int i = 0; i < 11; ++i) {
        const QString directory = root.filePath(QStringLiteral("album-%1").arg(i % 3));
        QVERIFY(QDir().mkpath(directory));
        writeWav(directory + QStringLiteral("/%1.wav").arg(i), 44100, 16, 2, 32);
    }
    DirectoryWalker walker({1, false, nullptr, nullptr});
    QStringList expected;
    for (const auto &found : walker.enumerate(root.path().toStdString())) expected.append(QString::fromStdString(found.path));
    QCOMPARE(expected.size(), 11);
    ScanPipeline::Options options;
    options.walkerThreads = 1;
    options.batchSize = 2;
    options.placeholderBatchSize = chunkSize;
    options.lowPriority = false;
    const int cap = std::max(1, chunkSize);

    ScanPipeline pipeline(root.path().toStdString(), 0, {}, options);
    QStringList delivered;
    int chunks = 0;
    int oversized = 0;
    auto pc = pipeline.enumeratedReady.connectScoped([&](const std::vector<Track> &rows) {
        ++chunks;
        if (rows.empty() || rows.size() > static_cast<std::size_t>(cap)) ++oversized;
        for (const Track &track : rows) delivered.append(QString::fromStdString(track.path));
    });
    pipeline.run();
    QCOMPARE(delivered, expected);
    QCOMPARE(chunks, (11 + cap - 1) / cap);
    QCOMPARE(oversized, 0);

    const std::string absent = root.filePath(QStringLiteral("absent.wav")).toStdString();
    ScanPipeline canceled(root.path().toStdString(), 0, {{absent, {0, 1, true}}}, options);
    int missingCount = 0;
    QVector<bool> finishedCanceled;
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
    QCOMPARE(canceledChunks, 1);
    QCOMPARE(missingCount, 0);
    QCOMPARE(finishedCanceled.count(), 1);
    QVERIFY(finishedCanceled.first());
}

// Claim: missing paths are delivered through the gate like any other write,
// and finished is not emitted until the receiver has released them. Rejects a
// scan whose completion overtakes the commit of its missing marks.
void ScanPipelineTest::finishedWaitsForMissingRelease()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    std::unordered_map<std::string, TrackFingerprint> fingerprints;
    for (int i = 0; i < 2; ++i) {
        const QString path = root.filePath(QStringLiteral("%1.wav").arg(i));
        writeWav(path, 44100, 16, 2, 32);
        const QFileInfo info(path);
        fingerprints.emplace(path.toStdString(), TrackFingerprint{info.lastModified().toSecsSinceEpoch(), info.size(), true});
    }
    const std::string absent = root.filePath(QStringLiteral("absent.wav")).toStdString();
    fingerprints.emplace(absent, TrackFingerprint{0, 1, true});
    ScanPipeline::Options options;
    options.walkerThreads = 1;
    options.lowPriority = false;
    ThreadedRun run;
    options.delivery = run.delivery;
    std::vector<std::string> missing;
    run.start(new ScanPipeline(root.path().toStdString(), 0, fingerprints, options));
    auto missConn = run.pipeline->missingReady.connectScoped([&, loop = run.ownerLoop, tok = run.alive.token()](std::vector<std::string> paths) {
        muzaiten::native::postGuarded(*loop, tok, [&, paths = std::move(paths)]() { missing = paths; });
    });

    QVERIFY2(run.waitUntilParked(std::chrono::seconds(10)), "the producer never waited for the missing release");
    QTRY_COMPARE(missing, std::vector<std::string>{absent});
    QTest::qWait(100);
    QCOMPARE(run.finished, 0);
    run.delivery->release();
    QTRY_COMPARE_WITH_TIMEOUT(run.finished, 1, 5000);
    QVERIFY(!run.canceled);
    QCOMPARE(run.missingSignals.load(), 1);
}

void ScanPipelineTest::fastFirstPassDefersThenFills()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString musicRoot = temp.filePath(QStringLiteral("Music"));
    const QString albumDir = musicRoot + QStringLiteral("/Album");
    QVERIFY(QDir().mkpath(albumDir));
    const QString wav16 = albumDir + QStringLiteral("/01 a.wav");
    const QString wav24 = albumDir + QStringLiteral("/02 b.wav");
    writeWav(wav16, 44100, 16, 2, 64);
    writeWav(wav24, 48000, 24, 2, 64);

    const std::string connectionName = QStringLiteral("scan-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString();
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    // --- Foreground scan: new files become placeholders, tag read deferred. ---
    ScanPipeline::Options options;
    options.lowPriority = false;
    {
        ScanPipeline scan(musicRoot.toStdString(), 0, database.trackFingerprints().value(), options);
        const ScanRun run = runPipeline(scan, database, /*ingestPlaceholders=*/true);
        QCOMPARE(run.placeholderCount, 2);   // both files are new
        QCOMPARE(run.batchTrackCount, 0);    // nothing changed -> no foreground read
    }

    // Visible in the directory view, isolated from the artist/album browse.
    QCOMPARE(database.tracksForDirectory(albumDir.toStdString()).size(), std::size_t{2});
    QVERIFY(database.albumArtists().empty());
    QVERIFY(database.allTracksForSearch().empty());
    QCOMPARE(database.enumeratedOnlyPaths().size(), std::size_t{2});
    QCOMPARE(database.enumeratedOnlyPaths(albumDir.toStdString()).size(), std::size_t{2});
    QVERIFY(!database.trackFingerprints()->at(wav16.toStdString()).metadataScanned);

    // --- Background fill: read tags for the placeholder backlog. ---
    {
        const std::vector<std::string> pending = database.enumeratedOnlyPaths();
        ScanPipeline fill(albumDir.toStdString(), pending, options);
        const ScanRun run = runPipeline(fill, database, /*ingestPlaceholders=*/false);
        QCOMPARE(run.batchTrackCount, 2);
    }

    // Now in the artist/album browse with bit depth populated, no backlog left.
    QCOMPARE(database.albumArtists().size(), std::size_t{1});
    QVERIFY(database.enumeratedOnlyPaths().empty());
    QVERIFY(database.trackFingerprints()->at(wav16.toStdString()).metadataScanned);
    const std::vector<Search::SearchRecord> records = database.allTracksForSearch();
    QCOMPARE(records.size(), std::size_t{2});
    QList<int> depths;
    for (const Search::SearchRecord &record : records) {
        depths.append(record.bitDepth);
    }
    std::sort(depths.begin(), depths.end());
    QCOMPARE(depths, (QList<int>{16, 24}));

    // --- Rescan: unchanged + scanned -> all skipped, nothing re-read. ---
    {
        ScanPipeline rescan(musicRoot.toStdString(), 0, database.trackFingerprints().value(), options);
        const ScanRun run = runPipeline(rescan, database, /*ingestPlaceholders=*/true);
        QCOMPARE(run.placeholderCount, 0);
        QCOMPARE(run.batchTrackCount, 0);
    }
}

void ScanPipelineTest::turboFillReadsEveryFile()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString albumDir = temp.filePath(QStringLiteral("Music/Album"));
    QVERIFY(QDir().mkpath(albumDir));

    constexpr int kFiles = 50;
    for (int i = 0; i < kFiles; ++i) {
        writeWav(albumDir + QStringLiteral("/%1.wav").arg(i, 3, 10, QLatin1Char('0')), 44100, 16, 2, 32);
    }

    const std::string connectionName = QStringLiteral("scan-turbo-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString();
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    // Over-provisioned (Turbo) worker pool + the adaptive gate must read every file
    // exactly once with no lost rows or hang.
    ScanPipeline::Options options;
    options.lowPriority = false;
    options.profile = ScanPipeline::Profile::Turbo;
    options.batchSize = 4;  // many controller ticks

    std::vector<std::string> paths;
    for (int i = 0; i < kFiles; ++i) {
        paths.push_back((albumDir + QStringLiteral("/%1.wav").arg(i, 3, 10, QLatin1Char('0'))).toStdString());
    }
    ScanPipeline fill(albumDir.toStdString(), paths, options);
    const ScanRun run = runPipeline(fill, database, /*ingestPlaceholders=*/false);
    QCOMPARE(run.batchTrackCount, kFiles);
    QCOMPARE(database.allTracksForSearch().size(), static_cast<std::size_t>(kFiles));

    // The streaming cursor must yield the same rows, honoring the batch cap and
    // actually chunking (not one big read).
    auto cursor = database.beginTrackSearchStream();
    QVERIFY(cursor != nullptr);
    std::vector<Search::SearchRecord> batch;
    int streamed = 0;
    int batches = 0;
    while (cursor->nextBatch(7, batch)) {
        QVERIFY(!batch.empty());
        QVERIFY(batch.size() <= 7);
        streamed += static_cast<int>(batch.size());
        ++batches;
    }
    QVERIFY(batch.empty()); // drained
    QCOMPARE(streamed, kFiles);
    QVERIFY(batches > 1);
}

void ScanPipelineTest::audioExtensionsAreSupported()
{
    const QStringList supported = {
        QStringLiteral("aac"), QStringLiteral("aif"), QStringLiteral("aifc"),
        QStringLiteral("aiff"), QStringLiteral("ape"), QStringLiteral("dff"),
        QStringLiteral("dsdiff"), QStringLiteral("dsf"), QStringLiteral("flac"),
        QStringLiteral("m4a"),
        QStringLiteral("m4b"), QStringLiteral("mka"), QStringLiteral("mp2"),
        QStringLiteral("mp3"), QStringLiteral("mpc"),
        QStringLiteral("oga"), QStringLiteral("ogg"), QStringLiteral("ogx"),
        QStringLiteral("opus"), QStringLiteral("tta"), QStringLiteral("wav"),
        QStringLiteral("wma"), QStringLiteral("wv"),
    };
    for (const QString &extension : supported) {
        QVERIFY2(LibraryScanner::isSupportedAudioFile(
                     QStringLiteral("/music/example.%1").arg(extension.toUpper()).toStdString()),
                 qPrintable(extension));
    }

    QVERIFY(!LibraryScanner::isSupportedAudioFile("/music/example.ogx.txt"));
    QVERIFY(!LibraryScanner::isSupportedAudioFile("/music/example.mkv"));
    // Video containers stay out; MP4-family audio is reached through m4a/m4b.
    QVERIFY(!LibraryScanner::isSupportedAudioFile("/music/example.mp4"));
}

void ScanPipelineTest::directoryExclusionsSkipTrashCustomGlobsUnreadableAndRetire()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString root = tmp.filePath(QStringLiteral("library"));
    const std::string rootStd = root.toStdString();
    const QString keepDir = root + QStringLiteral("/Artist/Album");
    const QString trashUidDir = root + QStringLiteral("/.Trash-1000/files");
    const QString trashDotDir = root + QStringLiteral("/.Trash");
    const QString lostFoundDir = root + QStringLiteral("/lost+found");
    const QString customGlobDir = root + QStringLiteral("/tmp-staging");
    const QString archiveOldDir = root + QStringLiteral("/archive/old");
    const QString nestedArchiveOldDir = root + QStringLiteral("/keep/archive/old");
    for (const QString &d : {keepDir, trashUidDir, trashDotDir, lostFoundDir,
                             customGlobDir, archiveOldDir, nestedArchiveOldDir}) {
        QVERIFY(QDir().mkpath(d));
    }

    const QString keepWav = keepDir + QStringLiteral("/01.wav");
    const QString trashUidWav = trashUidDir + QStringLiteral("/deleted.wav");
    const QString trashDotWav = trashDotDir + QStringLiteral("/trash.wav");
    const QString lostFoundWav = lostFoundDir + QStringLiteral("/orphan.wav");
    const QString customGlobWav = customGlobDir + QStringLiteral("/wip.wav");
    const QString archiveOldWav = archiveOldDir + QStringLiteral("/old.wav");
    const QString nestedArchiveOldWav = nestedArchiveOldDir + QStringLiteral("/nested.wav");
    for (const QString &f : {keepWav, trashUidWav, trashDotWav, lostFoundWav,
                             customGlobWav, archiveOldWav, nestedArchiveOldWav}) {
        writeWav(f, 44100, 16, 2, 32);
    }
    const std::string keepWavStd = keepWav.toStdString();
    const std::string trashUidWavStd = trashUidWav.toStdString();
    const std::string trashDotWavStd = trashDotWav.toStdString();
    const std::string lostFoundWavStd = lostFoundWav.toStdString();
    const std::string customGlobWavStd = customGlobWav.toStdString();
    const std::string archiveOldWavStd = archiveOldWav.toStdString();
    const std::string nestedArchiveOldWavStd = nestedArchiveOldWav.toStdString();

    // 1. Default exclusions skip .Trash-1000, .Trash, and lost+found while indexing normal dirs.
    {
        Database db(QStringLiteral("excl-default-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(db.open(tmp.filePath(QStringLiteral("default.sqlite")).toStdString()));
        ScanPipeline::Options opts;
        opts.walkerThreads = 2;
        opts.tagThreads = 2;
        opts.lowPriority = false;
        ScanPipeline scan(rootStd, 0, {}, opts);
        int warningCount = 0;
        auto wc = scan.enumerationIncomplete.connectScoped([&](const std::string &, bool) { ++warningCount; });
        runPipeline(scan, db, /*ingestPlaceholders=*/true);
        QCOMPARE(warningCount, 0);

        const auto fps = db.trackFingerprints().value();
        QVERIFY(fps.contains(keepWavStd));
        QVERIFY(fps.contains(customGlobWavStd));
        QVERIFY(fps.contains(archiveOldWavStd));
        QVERIFY(fps.contains(nestedArchiveOldWavStd));
        QVERIFY(!fps.contains(trashUidWavStd));
        QVERIFY(!fps.contains(trashDotWavStd));
        QVERIFY(!fps.contains(lostFoundWavStd));
    }

    // 2. Custom glob (tmp-*) and root-relative path (archive/old, NOT keep/archive/old).
    {
        Database db(QStringLiteral("excl-custom-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(db.open(tmp.filePath(QStringLiteral("custom.sqlite")).toStdString()));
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
        QVERIFY(fps.contains(keepWavStd));
        QVERIFY(fps.contains(nestedArchiveOldWavStd));
        QVERIFY(!fps.contains(customGlobWavStd));
        QVERIFY(!fps.contains(archiveOldWavStd));
        QVERIFY(!fps.contains(trashUidWavStd));
    }

    // 3. Explicit empty list override scans .Trash-1000 and all system dirs.
    {
        Database db(QStringLiteral("excl-empty-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(db.open(tmp.filePath(QStringLiteral("empty.sqlite")).toStdString()));
        ScanPipeline::Options opts;
        opts.walkerThreads = 2;
        opts.tagThreads = 2;
        opts.lowPriority = false;
        opts.excludedDirectories = {};
        ScanPipeline scan(rootStd, 0, {}, opts);
        runPipeline(scan, db, /*ingestPlaceholders=*/true);

        const auto fps = db.trackFingerprints().value();
        QVERIFY(fps.contains(keepWavStd));
        QVERIFY(fps.contains(trashUidWavStd));
        QVERIFY(fps.contains(trashDotWavStd));
        QVERIFY(fps.contains(lostFoundWavStd));
        QVERIFY(fps.contains(customGlobWavStd));
        QVERIFY(fps.contains(archiveOldWavStd));
    }

    // 4. Rescan after adding a directory to excludedDirectories retains previously indexed tracks
    //    non-destructively (no false disappearance in Legacy or Core mode) while hiding them at read time.
    {
        Database db(QStringLiteral("excl-retain-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(db.open(tmp.filePath(QStringLiteral("retain.sqlite")).toStdString()));
        db.setGuessedPlaceholdersVisible(true);
        ScanRoot sr;
        sr.path = rootStd;
        sr.scanEnabled = true;
        sr.libraryEnabled = true;
        QVERIFY(db.saveScanRoot(sr));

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
        QVERIFY(db.trackFingerprints().value().contains(archiveOldWavStd));
        QVERIFY(db.trackFingerprints().value().at(keepWavStd).metadataScanned);
        QVERIFY(db.trackFingerprints().value().at(archiveOldWavStd).metadataScanned);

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
        QCOMPARE(warningCount, 0);
        QVERIFY(!std::ranges::contains(retired, archiveOldWavStd));
        QVERIFY(!std::ranges::contains(retired, keepWavStd));
        QVERIFY(!std::ranges::contains(retired, nestedArchiveOldWavStd));
        QVERIFY(db.trackFingerprints().value().contains(archiveOldWavStd));
        QVERIFY(!db.trackFingerprints().value().at(archiveOldWavStd).missing);

        // Read-time hiding in Database: excluded tracks vanish from browse/search/directories
        // immediately on setting change without rescanning, while direct lookup stays intact.
        const std::string searchTokenBefore = db.searchContentState().revisionToken;
        QVERIFY(db.setSetting("scan.excludedDirectories",
                              "[\".Trash-*\",\"archive/old\"]"));
        const std::string searchTokenAfter = db.searchContentState().revisionToken;
        QCOMPARE(searchTokenAfter.size(), std::size_t{32});
        QVERIFY(searchTokenAfter != searchTokenBefore);

        const auto searchRecords = db.allTracksForSearch();
        const auto hasSearchPath = [&](const std::string &p) {
            return std::ranges::any_of(searchRecords, [&](const Search::SearchRecord &r) { return r.path == p; });
        };
        QVERIFY(!hasSearchPath(archiveOldWavStd));
        QVERIFY(hasSearchPath(keepWavStd));
        QVERIFY(hasSearchPath(nestedArchiveOldWavStd));
        QVERIFY(!db.trackForPath(archiveOldWavStd).path.empty());
        QVERIFY(db.tracksForDirectory(rootStd + "/archive/old").empty());

        // Clearing the exclusion restores visibility immediately with zero rescan.
        QVERIFY(db.setSetting("scan.excludedDirectories", "[]"));
        const auto restoredRecords = db.allTracksForSearch();
        QVERIFY(std::ranges::any_of(restoredRecords,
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
        QStringList coreAbsent;
        auto fpc = coreScan.filePlacementsReady.connectScoped(
                [&](const ScanFileChanges &changes) {
            for (const auto &ch : changes) {
                if (!ch.signature.has_value()) {
                    coreAbsent.append(QString::fromStdString(ch.relativePath));
                }
            }
            coreOpts.delivery->release();
        });
        int coreDoneCount = 0;
        auto fdc = coreScan.finished.connectScoped([&](std::int64_t, std::int64_t, std::int64_t, bool) { ++coreDoneCount; });
        coreScan.run();
        QCOMPARE(coreDoneCount, 1);
        QVERIFY(!coreAbsent.contains(QStringLiteral("archive/old/d.wav")));
        QVERIFY(coreAbsent.contains(QStringLiteral("keep/deleted.wav")));
    }

    // 4b. Direct unit checks for DirectoryExclusionMatcher path/JSON helpers.
    {
        using muzaiten::scanner::DirectoryExclusionMatcher;
        const std::vector<std::string> patterns = {".Trash-*", "archive/old", "*/temp"};
        const DirectoryExclusionMatcher matcher(patterns);
        const std::optional<std::vector<std::string>> roots(
            std::in_place, std::vector<std::string>{"/music"});

        QVERIFY(matcher.matchesPathUnderRoot("archive/old/sub/track.flac", true));
        QVERIFY(matcher.matchesPathUnderRoot("archive/old", false));
        QVERIFY(!matcher.matchesPathUnderRoot("keep/archive/old/track.flac", true));
        QVERIFY(matcher.matchesPathUnderRoot("artist/temp/song.wav", true));
        QVERIFY(matcher.matchesPathUnderRoot("a/b/.Trash-1000/c.wav", true));
        QVERIFY(!matcher.matchesPathUnderRoot(".Trash-1000", true));

        QVERIFY(matcher.matchesAbsolutePath("/music/archive/old/sub/track.flac", roots, true));
        QVERIFY(!matcher.matchesAbsolutePath("/music/keep/archive/old/track.flac", roots, true));
        QVERIFY(matcher.matchesAbsolutePath("/music/sub/.Trash-1000/track.flac", roots, true));
        QVERIFY(!matcher.matchesAbsolutePath("/music/archive/old/track.flac", std::nullopt, true));
        QVERIFY(matcher.matchesAbsolutePath("/music/sub/.Trash-1000/track.flac", std::nullopt, true));

        QCOMPARE(DirectoryExclusionMatcher::canonicalKey({"b", "a", "b"}),
                 DirectoryExclusionMatcher::canonicalKey({"a", "b"}));
        QVERIFY(DirectoryExclusionMatcher::parseJsonArrayOrDefaults("[]").empty());
        QCOMPARE(DirectoryExclusionMatcher::parseJsonArrayOrDefaults(""),
                 muzaiten::scanner::defaultExcludedDirectories());
        QCOMPARE(DirectoryExclusionMatcher::parseJsonArrayOrDefaults("[\"archive/old\", \".Trash-*\"]"),
                 (std::vector<std::string>{"archive/old", ".Trash-*"}));
    }

    // 5. Unreadable 0000-mode excluded directory does NOT trip enumerationIncomplete.
    if (geteuid() != 0) {
        const QString lockedTrash = root + QStringLiteral("/.Trash-1000");
        const auto restore = qScopeGuard([&] {
            QFile::setPermissions(lockedTrash,
                                  QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        });
        QVERIFY(QFile::setPermissions(lockedTrash, {}));

        Database db(QStringLiteral("excl-locked-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(db.open(tmp.filePath(QStringLiteral("locked_trash.sqlite")).toStdString()));
        ScanPipeline::Options opts;
        opts.walkerThreads = 2;
        opts.tagThreads = 2;
        opts.lowPriority = false;
        ScanPipeline scan(rootStd, 0, {}, opts);
        int warningCount = 0;
        auto wc = scan.enumerationIncomplete.connectScoped([&](const std::string &, bool) { ++warningCount; });
        runPipeline(scan, db, /*ingestPlaceholders=*/true);
        QCOMPARE(warningCount, 0);

        const auto fps = db.trackFingerprints().value();
        QVERIFY(fps.contains(keepWavStd));
        QVERIFY(!fps.contains(trashUidWavStd));
    }
}

void ScanPipelineTest::failedPlacementUnchangedSignatureRetryPolicy()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());

    const QString failedUnchanged = root.filePath(QStringLiteral("failed_unchanged.wav"));
    const QString failedCurrentOnly = root.filePath(QStringLiteral("failed_current_only.wav"));
    const QString failedModified = root.filePath(QStringLiteral("failed_modified.wav"));
    const QString staleFailure = root.filePath(QStringLiteral("stale_failure.wav"));

    writeWav(failedUnchanged, 44100, 16, 2, 32);
    writeWav(failedCurrentOnly, 44100, 16, 2, 48);
    writeWav(failedModified, 44100, 16, 2, 64);
    writeWav(staleFailure, 44100, 16, 2, 80);

    const auto observed = DirectoryWalker({1, false}).enumerate(root.path().toStdString());
    const auto findObserved = [&](const QString &absPath) -> std::optional<ScanReadWitness> {
        const auto it = std::ranges::find(observed, absPath.toStdString(), &DirectoryWalker::Found::path);
        if (it == observed.end()) return std::nullopt;
        return it->observed;
    };

    const auto obsUnchanged = findObserved(failedUnchanged);
    const auto obsCurrentOnly = findObserved(failedCurrentOnly);
    const auto obsModified = findObserved(failedModified);
    const auto obsStale = findObserved(staleFailure);
    QVERIFY(obsUnchanged.has_value());
    QVERIFY(obsCurrentOnly.has_value());
    QVERIFY(obsModified.has_value());
    QVERIFY(obsStale.has_value());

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
        qint64 skipped = -1;
    };

    const auto runCoreScan = [&](bool forceFullRescan) {
        RunResult result;
        ScanPipeline::Options options;
        options.walkerThreads = 1;
        options.tagThreads = 1;
        options.lowPriority = false;
        options.forceFullRescan = forceFullRescan;
        options.delivery = std::make_shared<ScanDelivery>();

        ScanPipeline core(root.path().toStdString(), 0, {}, options);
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
            QVERIFY(!canceled);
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
    QCOMPARE(normal.skipped, qint64(2));
    QVERIFY(normal.reads == (std::vector<std::string>{"failed_modified.wav", "stale_failure.wav"}));
    QVERIFY(normal.emittedPaths == (std::vector<std::string>{"failed_modified.wav", "stale_failure.wav"}));
    QVERIFY(std::ranges::find(normal.rereadPaths, std::string("stale_failure.wav")) != normal.rereadPaths.end());

    // Forced rescan retries every file, including unchanged current-version failures.
    const auto forced = runCoreScan(/*forceFullRescan=*/true);
    const std::vector<std::string> allFour{
        "failed_current_only.wav", "failed_modified.wav", "failed_unchanged.wav", "stale_failure.wav"};
    QCOMPARE(forced.skipped, qint64(0));
    QVERIFY(forced.reads == allFour);
    QVERIFY(forced.emittedPaths == allFour);
    QVERIFY(forced.rereadPaths == allFour);
}

QTEST_MAIN(ScanPipelineTest)
#include "test_scan_pipeline.moc"
