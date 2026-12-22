#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "harness/FaultInjectingTransport.h"
#include "harness/ProcessResourceProbe.h"
#include "harness/SqliteScaleProbe.h"
#include "harness/SurfaceRepairTracker.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "projections/CatalogueSnapshot.h"
#include "projections/PresentationManifest.h"
#include "projections/ProjectionDelta.h"
#include "search/SearchRecord.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>
#include <sqlite3.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <semaphore>
#include <thread>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace muzaiten::projections;
using namespace muzaiten::p4;

namespace {

CatalogueBuildTrack makeBuildTrack(const QString &path, const QString &title, int rating,
                                   const QString &recId)
{
    CatalogueBuildTrack t;
    auto &r = t.record;
    r.path = path;
    r.filename = path.section(QLatin1Char('/'), -1);
    r.title = title;
    r.artistName = QStringLiteral("Artist");
    r.albumArtistName = QStringLiteral("Artist");
    r.albumTitle = QStringLiteral("Album");
    r.date = QStringLiteral("2025");
    r.codec = QStringLiteral("flac");
    r.rating0To100 = rating;
    r.durationMs = 180000;
    r.sampleRateHz = 44100;
    r.bitrateKbps = 900;
    r.channels = 2;
    r.bitDepth = 16;
    r.source = Search::TrackSource::Local;
    LocalFileIdentity lf;
    lf.id = QStringLiteral("file_") + recId;
    lf.placementVersion = 1;
    r.localFile = lf;
    LocalCatalogueIdentity lc;
    lc.recording = recId;
    lc.canonicalRecording = recId;
    lc.observedRecording = recId;
    lc.artistKey = QStringLiteral("artist/1");
    lc.albumKey = QStringLiteral("album/1");
    r.localCatalogue = lc;
    Search::foldRecordFields(r);
    t.fileRating = rating;
    t.hasUserRating = rating >= 0;
    return t;
}

bool containsKey(const KeyedDeltaRecord &delta, DeltaKeyKind kind, std::string_view key)
{
    for (const auto &k : delta.keys) {
        if (k.kind == kind && k.key == key) return true;
    }
    return false;
}

AdmitCatalogue oneRecording(std::string_view id)
{
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "title", stringValue("Synthetic Track"));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
    return batch;
}

ListenCommand makeListen(std::string id, std::string recording, std::uint64_t utcMs)
{
    return {
        std::move(id),
        std::move(recording),
        buildTwinRecord("{\"utc\":" + std::to_string(utcMs)
                        + ",\"precision\":\"millisecond\",\"anchor\":\"start\"}\n"),
        {},
        std::nullopt,
    };
}

} // namespace

class P4ProjectionsAndCutsTest final : public QObject {
    Q_OBJECT

private:
    std::unique_ptr<QTemporaryDir> m_tempDir;
    std::unique_ptr<DomainCoordinator> m_coordinator;

    void closeCoordinator()
    {
        if (!m_coordinator) return;
        bool closed = false;
        QEventLoop loop;
        m_coordinator->close([&closed, &loop] {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            QTimer::singleShot(10000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        m_coordinator.reset();
        QVERIFY(closed);
    }

private slots:
    void initTestCase()
    {
        m_tempDir = std::make_unique<QTemporaryDir>();
        QVERIFY(m_tempDir->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_tempDir->path().toUtf8());

        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), gen);
        QVERIFY2(pair.has_value(), pair ? "" : pair.error().detail.c_str());

        std::optional<CoreResult<void>> opened;
        QEventLoop openLoop;
        m_coordinator = std::make_unique<DomainCoordinator>(
            *pair, DomainOpen::InitializePair,
            [&opened, &openLoop](CoreResult<void> res) {
                opened = std::move(res);
                openLoop.quit();
            });
        if (!opened.has_value()) {
            QTimer::singleShot(10000, &openLoop, &QEventLoop::quit);
            openLoop.exec();
        }
        QVERIFY(opened.has_value());
        QVERIFY2(opened->has_value(), *opened ? "" : opened->error().detail.c_str());
    }

    void cleanupTestCase()
    {
        closeCoordinator();
        m_tempDir.reset();
    }

    // ---- I4: Copy-on-write CatalogueDelta snapshots never tear under concurrent edits ----
    void catalogueDeltaCowSnapshotsDoNotTear()
    {
        CatalogueBuildInput input;
        input.searchCacheFormatVersion = 1;
        input.foldVersion = 1;
        input.schemaVersion = 1;
        input.catalogueRevision = 1;
        input.tracks.push_back(makeBuildTrack(QStringLiteral("/lib/a.flac"), QStringLiteral("A"), 40, QStringLiteral("rec_a")));
        input.tracks.push_back(makeBuildTrack(QStringLiteral("/lib/b.flac"), QStringLiteral("B"), 60, QStringLiteral("rec_b")));

        const QString idxPath = m_tempDir->filePath(QStringLiteral("catalogue-cow.idx"));
        QString err;
        QVERIFY2(writeCatalogueProjection(idxPath, "stamp-1", input, {}, &err), qPrintable(err));
        const auto base = CatalogueSnapshot::open(idxPath, "stamp-1");
        QVERIFY(base != nullptr);

        CatalogueDelta delta;
        delta.setRatingByPath("/lib/a.flac", 80, true);
        delta.setFlagBySubject("rec_a", true, false, std::nullopt);
        const CatalogueDelta::Snapshot pinnedV1 = delta.snapshot();
        QCOMPARE(pinnedV1.version(), std::uint64_t{2});

        // Writer commits 100 concurrent edits across rating & flag keys while reader pins v1.
        std::atomic<bool> startWrite{false};
        std::thread writer([&] {
            while (!startWrite.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 100; ++i) {
                delta.setRatingByPath("/lib/a.flac", (i % 5) * 20, true);
                delta.setRatingByRecording("rec_b", 100 - (i % 5) * 10, true);
                delta.setFlagBySubject("rec_a", (i % 2) == 0, (i % 3) == 0, (i % 4) == 0);
            }
        });

        startWrite.store(true, std::memory_order_release);
        for (int iter = 0; iter < 200; ++iter) {
            const Track tA = base->materializeTrack(0, pinnedV1);
            QCOMPARE(tA.effectiveRating0To100, 80);
            QVERIFY(tA.hasUserRating);
            bool neverRadio = false, noLearn = false, contentPin = false;
            base->resolveCanonicalRadioFlags(0, pinnedV1, neverRadio, noLearn, contentPin);
            QVERIFY(neverRadio);
            QVERIFY(!noLearn);
        }
        writer.join();

        QCOMPARE(pinnedV1.version(), std::uint64_t{2});
        QCOMPARE(delta.version(), std::uint64_t{302});
        // Latest snapshot reflects the final committed edits.
        const CatalogueDelta::Snapshot latest = delta.snapshot();
        QCOMPARE(latest.version(), std::uint64_t{302});
        const Track latestA = base->materializeTrack(0, latest);
        QCOMPARE(latestA.effectiveRating0To100, (99 % 5) * 20);
    }

    // ---- I4: Keyed deltas emit entity, range, membership, absence, alias & trust keys ----
    void deltaEmitsEntityRangeAndMembershipKeys()
    {
        LogicalCatalogueDeltaTracker tracker(/*topN=*/2);
        QVERIFY(tracker.queryByGenre("jazz").empty());

        // 1. Insert into an empty filter -> emits Entity + Membership + Absence keys.
        const KeyedDeltaRecord d1 = tracker.upsertItem({"rec-1", "jazz", 70, "local"});
        QVERIFY(containsKey(d1, DeltaKeyKind::Entity, "rec:rec-1"));
        QVERIFY(containsKey(d1, DeltaKeyKind::Membership, "genre:jazz"));
        QVERIFY(containsKey(d1, DeltaKeyKind::Absence, "genre:jazz"));
        QCOMPARE(tracker.queryByGenre("jazz"), (std::vector<std::string>{"rec-1"}));

        // 2. Round-trip serialize/deserialize stays compact O(changed keys).
        const auto bytes = d1.serialize();
        QVERIFY(bytes.size() < 256);
        const auto decoded = KeyedDeltaRecord::deserialize(bytes);
        QVERIFY(decoded.has_value());
        QCOMPARE(decoded->domainSeq, d1.domainSeq);
        QCOMPARE(decoded->keys, d1.keys);

        // 3. Shifting top-N sorted order emits Range key alongside Entity key.
        (void)tracker.upsertItem({"rec-2", "rock", 80, "local"});
        const KeyedDeltaRecord d3 = tracker.upsertItem({"rec-3", "rock", 95, "local"});
        QVERIFY(containsKey(d3, DeltaKeyKind::Entity, "rec:rec-3"));
        QVERIFY(containsKey(d3, DeltaKeyKind::Range, "topN:rating_desc"));
        QCOMPARE(tracker.queryTopRated(), (std::vector<std::string>{"rec-3", "rec-2"}));

        // 4. Changing genre alias without changing rec_id emits AliasContext + Membership + Absence.
        const KeyedDeltaRecord dAlias = tracker.updateGenreAlias("jazz", "improvised");
        QVERIFY(containsKey(dAlias, DeltaKeyKind::AliasContext, "alias:jazz"));
        QVERIFY(containsKey(dAlias, DeltaKeyKind::Membership, "genre:jazz"));
        QVERIFY(containsKey(dAlias, DeltaKeyKind::Membership, "genre:improvised"));
        QVERIFY(containsKey(dAlias, DeltaKeyKind::Absence, "genre:improvised"));
        QCOMPARE(tracker.queryByGenre("improvised"), (std::vector<std::string>{"rec-1"}));

        // 5. Changing principal trust context without changing rec_id emits TrustContext + Range.
        const KeyedDeltaRecord dTrust = tracker.updatePrincipalTrust("local", false);
        QVERIFY(containsKey(dTrust, DeltaKeyKind::TrustContext, "principal:local"));
        QVERIFY(containsKey(dTrust, DeltaKeyKind::Range, "topN:rating_desc"));
        QVERIFY(tracker.queryTopRated().empty());
    }

    // ---- I4: Hash-slot collision stores monotonic domain seq and never under-invalidates ----
    void hashSlotCollisionUsesMonotonicDomainSeq()
    {
        // Force two completely distinct keys into the exact same slot (slot 3).
        HashSlotVersionTable table(16, [](const DeltaKey &) -> std::uint64_t { return 3; });
        const DeltaKey keyA{DeltaKeyKind::Entity, "catalogue", "rec:alpha"};
        const DeltaKey keyB{DeltaKeyKind::Entity, "catalogue", "rec:beta"};
        QCOMPARE(table.slotOf(keyA), table.slotOf(keyB));

        table.recordChange(10, keyA);
        QCOMPARE(table.slotVersion(3), std::uint64_t{10});
        QVERIFY(table.needsInvalidation(keyA, 9));
        QVERIFY(!table.needsInvalidation(keyA, 10));

        // Older sequence arriving out-of-order MUST NOT regress the monotonic slot seq.
        table.recordChange(7, keyB);
        QCOMPARE(table.slotVersion(3), std::uint64_t{10});

        // Newer change on colliding keyB advances slot to max(10, 15) = 15:
        // conservative over-invalidation for keyA, NEVER under-invalidation for either key!
        table.recordChange(15, keyB);
        QCOMPARE(table.slotVersion(3), std::uint64_t{15});
        QVERIFY(table.needsInvalidation(keyB, 14));
        QVERIFY(table.needsInvalidation(keyA, 10));
        QVERIFY(!table.needsInvalidation(keyB, 15));
    }

    // ---- I4: Chunked queue projection rechunking preserves logical order without drift ----
    void chunkedQueueRechunkingPreservesSemantics()
    {
        QVector<Track> rows;
        rows.reserve(600);
        for (int i = 0; i < 600; ++i) {
            Track t;
            t.path = QStringLiteral("/q/%1.flac").arg(i);
            t.title = QStringLiteral("Track %1").arg(i);
            t.queueOccurrenceId = QStringLiteral("occ-%1").arg(i);
            rows.push_back(std::move(t));
        }

        const auto proj256 = ChunkedQueueProjection::fromTracks(rows, 256);
        QCOMPARE(proj256.size(), std::size_t{600});
        QCOMPARE(proj256.chunkCount(), std::size_t{3});

        const auto proj64 = proj256.rechunk(64);
        QCOMPARE(proj64.size(), std::size_t{600});
        QCOMPARE(proj64.chunkCount(), std::size_t{10});
        QCOMPARE(proj64.occurrenceIds(), proj256.occurrenceIds());

        const auto sliceA = proj256.slice(240, 32);
        const auto sliceB = proj64.slice(240, 32);
        QCOMPARE(sliceA.size(), 32);
        QCOMPARE(sliceB.size(), 32);
        for (int i = 0; i < 32; ++i) {
            QCOMPARE(sliceA.at(i).queueOccurrenceId, sliceB.at(i).queueOccurrenceId);
            QCOMPARE(sliceA.at(i).path, sliceB.at(i).path);
        }
    }

    // ---- I5: Frame pins manifest without blocking on stalled domains ----
    void framePinsManifestWithoutCrossDomainBarrier()
    {
        FaultInjectingTransport transport(QStringLiteral("gen-1"));
        transport.publishDomain(QStringLiteral("catalogue"), 1, 10);
        transport.publishDomain(QStringLiteral("source_index"), 1, 5);
        transport.publishDomain(QStringLiteral("transport"), 1, 1);

        // Stall catalogue compaction and delay source_index: transport manifest MUST still advance!
        transport.setDomainStalled(QStringLiteral("catalogue"), true);
        transport.publishDomain(QStringLiteral("transport"), 1, 2);

        const auto pinned = transport.pinManifest();
        QVERIFY(pinned != nullptr);
        QCOMPARE(pinned->domain(QStringLiteral("transport"))->sequence, quint64{2});
        QVERIFY(pinned->domain(QStringLiteral("catalogue"))->stalled);

        // Concurrent later publications + reversed domain acks do not mutate the pinned frame manifest.
        transport.enqueueDomainAck(QStringLiteral("transport"), 1, 3);
        transport.enqueueDomainAck(QStringLiteral("transport"), 1, 5);
        transport.flushDomainAcksReversed();

        QCOMPARE(pinned->domain(QStringLiteral("transport"))->sequence, quint64{2});
        const auto newer = transport.pinManifest();
        QCOMPARE(newer->domain(QStringLiteral("transport"))->sequence, quint64{5});

        // Delta drop triggers explicit compaction rebase requirement.
        transport.setDropNextDeltas(1);
        QVERIFY(!transport.deliverDelta(QStringLiteral("catalogue"), 11));
        QVERIFY(transport.needsRebase(QStringLiteral("catalogue")));
        transport.triggerCompactionRebase(QStringLiteral("catalogue"), 2);
        transport.acknowledgeRebase(QStringLiteral("catalogue"));
        QVERIFY(!transport.needsRebase(QStringLiteral("catalogue")));
        QCOMPARE(transport.pinManifest()->domain(QStringLiteral("catalogue"))->baseGeneration, quint64{2});
    }

    // ---- I5: Delayed or unarrived remote/async domain rows render Pending, never Empty ----
    void missingOrDelayedDomainRendersPendingNeverEmpty()
    {
        FaultInjectingTransport transport(QStringLiteral("gen-1"));
        Track t1;
        t1.path = QStringLiteral("/music/r1.flac");
        t1.title = QStringLiteral("Row 1");
        t1.queueOccurrenceId = QStringLiteral("occ-1");

        Track t2;
        t2.path = QStringLiteral("/music/r2.flac");
        t2.title = QStringLiteral("Row 2");
        t2.queueOccurrenceId = QStringLiteral("occ-2");

        transport.seedRow(QStringLiteral("occ-1"), t1);
        transport.setRowPageLatencyEnabled(true);
        transport.seedRow(QStringLiteral("occ-2"), t2);

        // Ready row returns exact Track; delayed row returns explicit RowState::Pending with ticket.
        const RowSlot slot1 = transport.fetchRow(QStringLiteral("occ-1"));
        QCOMPARE(slot1.state, RowState::Ready);
        QVERIFY(slot1.track.has_value());
        QCOMPARE(slot1.track->queueOccurrenceId, QStringLiteral("occ-1"));

        const RowSlot slot2Pending = transport.fetchRow(QStringLiteral("occ-2"));
        QCOMPARE(slot2Pending.state, RowState::Pending);
        QVERIFY(slot2Pending.ticket > 0);
        QCOMPARE(slot2Pending.occurrenceId, QStringLiteral("occ-2"));
        QVERIFY(!slot2Pending.track.has_value());

        // Unarrived remote row under latency also surfaces Pending (never misattributed to occ-1).
        const RowSlot slotRemote = transport.fetchRow(QStringLiteral("occ-remote"));
        QCOMPARE(slotRemote.state, RowState::Pending);
        QCOMPARE(slotRemote.occurrenceId, QStringLiteral("occ-remote"));

        // Completing occ-2's ticket transitions Pending -> Ready with exact occurrence attribution.
        QVERIFY(transport.completeTicket(slot2Pending.ticket));
        const RowSlot slot2Ready = transport.fetchRow(QStringLiteral("occ-2"));
        QCOMPARE(slot2Ready.state, RowState::Ready);
        QVERIFY(slot2Ready.track.has_value());
        QCOMPARE(slot2Ready.track->queueOccurrenceId, QStringLiteral("occ-2"));
        QCOMPARE(slot2Ready.track->title, QStringLiteral("Row 2"));
    }

    // ---- I6: DomainCoordinator::readPair pins validated Core+History cut under concurrent writes ----
    void readPairPinsValidatedCutUnderConcurrentWrites()
    {
        // Seed one recording in Core and one listen in History.
        const std::string recId = TypeId::mint("recording").format();
        const std::string listenId = TypeId::mint("listen").format();
        const std::string cmdId = TypeId::mint("edit").format();

        bool coreDone = false;
        QEventLoop coreLoop;
        const auto coreAdmit = m_coordinator->submit(
            m_coordinator->aliveToken(),
            muzaiten::domain::CoreCommand{cmdId, oneRecording(recId), {}},
            [&coreDone, &coreLoop](CoreResult<CoreCommandOutcome> res) {
                QVERIFY2(res.has_value(), res ? "" : res.error().detail.c_str());
                coreDone = true;
                coreLoop.quit();
            });
        QVERIFY(coreAdmit.has_value());
        if (!coreDone) {
            QTimer::singleShot(5000, &coreLoop, &QEventLoop::quit);
            coreLoop.exec();
        }
        QVERIFY(coreDone);

        bool histDone = false;
        QEventLoop histLoop;
        const auto histAdmit = m_coordinator->submit(
            m_coordinator->aliveToken(),
            makeListen(listenId, recId, 1700000001000ULL),
            [&histDone, &histLoop](CoreResult<NativeListenOutcome> res) {
                QVERIFY2(res.has_value(), res ? "" : res.error().detail.c_str());
                histDone = true;
                histLoop.quit();
            });
        QVERIFY(histAdmit.has_value());
        if (!histDone) {
            QTimer::singleShot(5000, &histLoop, &QEventLoop::quit);
            histLoop.exec();
        }
        QVERIFY(histDone);

        // Pin a validated paired cut, hold the scan briefly while submitting concurrent Core+History writes,
        // and verify the pinned cut sees exact mutually consistent frontiers and pre-concurrent-write state!
        std::binary_semaphore scanEntered{0};
        std::binary_semaphore releaseScan{0};
        std::optional<PairedCut> observedInScan;
        std::optional<CoreResult<PairedCut>> readOutcome;
        QEventLoop readLoop;
        bool sawInitialRec = false;
        bool sawConcurrentRec = false;

        const std::string rec2Id = TypeId::mint("recording").format();
        const auto readReq = m_coordinator->readPair(
            m_coordinator->aliveToken(),
            [&](const PairedRead &read, const std::function<bool()> &) -> CoreResult<void> {
                observedInScan = read.cut;
                scanEntered.release();
                releaseScan.acquire();
                const auto r1 = read.core.find(recId);
                const auto r2 = read.core.find(rec2Id);
                sawInitialRec = r1 && r1->has_value();
                sawConcurrentRec = r2 && r2->has_value();
                return {};
            },
            [&](CoreResult<PairedCut> cut) {
                readOutcome = std::move(cut);
                readLoop.quit();
            });
        QVERIFY(readReq.has_value());

        // Wait until the paired read has pinned both snapshots and resumed writers.
        QVERIFY(scanEntered.try_acquire_for(std::chrono::seconds(5)));

        // Submit concurrent write while readPair scan is still active (must not deadlock writers!).
        bool write2Done = false;
        QEventLoop write2Loop;
        const auto w2 = m_coordinator->submit(
            m_coordinator->aliveToken(),
            muzaiten::domain::CoreCommand{TypeId::mint("edit").format(), oneRecording(rec2Id), {}},
            [&write2Done, &write2Loop](CoreResult<CoreCommandOutcome> res) {
                QVERIFY2(res.has_value(), res ? "" : res.error().detail.c_str());
                write2Done = true;
                write2Loop.quit();
            });
        QVERIFY(w2.has_value());
        if (!write2Done) {
            QTimer::singleShot(5000, &write2Loop, &QEventLoop::quit);
            write2Loop.exec();
        }
        QVERIFY(write2Done);

        releaseScan.release();
        if (!readOutcome.has_value()) {
            QTimer::singleShot(5000, &readLoop, &QEventLoop::quit);
            readLoop.exec();
        }
        QVERIFY(readOutcome.has_value());
        QVERIFY(readOutcome->has_value());
        QVERIFY(observedInScan.has_value());
        QVERIFY(sawInitialRec);
        QVERIFY(!sawConcurrentRec); // Snapshot pinned BEFORE concurrent write committed!
        QVERIFY(observedInScan->applied <= observedInScan->coreFrontier);
        QVERIFY(m_coordinator->currentCut().has_value());
    }

    // ---- I6: readPair queues FIFO up to maxPending=16 and returns CoreErrorCode::Busy on 17th ----
    void readPairQueuesFifoAndReturnsBusyAtCap()
    {
        std::binary_semaphore firstEntered{0};
        std::binary_semaphore releaseFirst{0};
        QVector<int> completionOrder;
        QEventLoop fifoLoop;

        // 1 active read pinned on reader lane.
        const auto r0 = m_coordinator->readPair(
            m_coordinator->aliveToken(),
            [&](const PairedRead &, const std::function<bool()> &) -> CoreResult<void> {
                firstEntered.release();
                releaseFirst.acquire();
                return {};
            },
            [&completionOrder, &fifoLoop](CoreResult<PairedCut> cut) {
                if (cut) completionOrder.push_back(0);
                if (completionOrder.size() == 17) fifoLoop.quit();
            });
        QVERIFY(r0.has_value());
        QVERIFY(firstEntered.try_acquire_for(std::chrono::seconds(5)));

        // Enqueue 16 pending reads (exact maxPending capacity).
        for (int i = 1; i <= 16; ++i) {
            const auto req = m_coordinator->readPair(
                m_coordinator->aliveToken(),
                {},
                [i, &completionOrder, &fifoLoop](CoreResult<PairedCut> cut) {
                    if (cut) completionOrder.push_back(i);
                    if (completionOrder.size() == 17) fifoLoop.quit();
                });
            QVERIFY2(req.has_value(), qPrintable(QStringLiteral("Pending read %1 refused early").arg(i)));
        }

        // 17th queued read MUST synchronously refuse with CoreErrorCode::Busy!
        const auto overflow = m_coordinator->readPair(m_coordinator->aliveToken(), {}, [](CoreResult<PairedCut>) {});
        QVERIFY(!overflow.has_value());
        QCOMPARE(overflow.error().code, CoreErrorCode::Busy);

        // Release first read -> all 17 (0..16) complete in strict FIFO order!
        releaseFirst.release();
        if (completionOrder.size() < 17) {
            QTimer::singleShot(10000, &fifoLoop, &QEventLoop::quit);
            fifoLoop.exec();
        }
        QCOMPARE(completionOrder.size(), 17);
        for (int i = 0; i < 17; ++i) {
            QCOMPARE(completionOrder.at(i), i);
        }
    }

    // ---- I7: Cross-domain derived aggregates publish atomically under own revision ----
    void derivedCrossDomainValuesCarryOwnRevision()
    {
        struct RatingListenAggregate {
            QString recordingId;
            int effectiveRating = 0;
            int listenCount = 0;
            quint64 coreSeq = 0;
            quint64 historySeq = 0;
        };

        DerivedCrossDomainPublisher<RatingListenAggregate> publisher;
        const auto rev1 = publisher.publish({1, 1}, {QStringLiteral("rec-1"), 60, 4, 1, 1});
        QCOMPARE(rev1, Async::Revision{1});
        const auto pinned1 = publisher.pin();

        // Publish updated cross-domain aggregate atomically (new rating + new listen count together).
        const auto rev2 = publisher.publish({2, 2}, {QStringLiteral("rec-1"), 100, 5, 2, 2});
        QCOMPARE(rev2, Async::Revision{2});
        const auto pinned2 = publisher.pin();

        // Earlier pinned reader never sees torn mix of rating=100 with listenCount=4.
        QCOMPARE(pinned1->revision, Async::Revision{1});
        QCOMPARE(pinned1->value.effectiveRating, 60);
        QCOMPARE(pinned1->value.listenCount, 4);

        QCOMPARE(pinned2->revision, Async::Revision{2});
        QCOMPARE(pinned2->value.effectiveRating, 100);
        QCOMPARE(pinned2->value.listenCount, 5);
        QCOMPARE(pinned2->inputTokens, (QVector<Async::Revision>{2, 2}));
    }

    // ---- I16 (non-pixel contract stub pending Umber P9): surface base invalidation rules ----
    void surfaceBaseInvalidatedOnBypassRecreateAndRebase()
    {
        static_assert(SurfaceRepairTracker::kNonPixelContractStubPendingUmberP9);
        SurfaceRepairTracker tracker;

        // Fresh surface has unknown base -> must require full repair.
        QVERIFY(tracker.requireFullRepair());
        QVERIFY(!tracker.submittedBaseEpoch().has_value());
        QVERIFY(tracker.planFrame(1, /*incrementalDamageProvided=*/true).fullRepairRequired);

        // Ordinary incremental commit retains submitted base epoch.
        tracker.commitSubmittedFrame(1);
        QVERIFY(!tracker.requireFullRepair());
        QCOMPARE(tracker.submittedBaseEpoch(), std::optional<quint64>{1});
        const auto incPlan = tracker.planFrame(2, /*incrementalDamageProvided=*/true);
        QVERIFY(!incPlan.fullRepairRequired);
        QCOMPARE(incPlan.submittedBaseEpoch, std::optional<quint64>{1});

        // Direct-path bypass invalidates base -> full repair required.
        tracker.noteDirectPathBypass();
        QVERIFY(tracker.requireFullRepair());
        QVERIFY(!tracker.submittedBaseEpoch().has_value());
        QVERIFY(tracker.planFrame(3, true).fullRepairRequired);

        // Resize/recreate invalidates base.
        tracker.commitSubmittedFrame(3);
        QVERIFY(!tracker.requireFullRepair());
        tracker.noteSurfaceResizeOrRecreate();
        QVERIFY(tracker.requireFullRepair());

        // Device loss invalidates base.
        tracker.commitSubmittedFrame(4);
        tracker.noteDeviceLoss();
        QVERIFY(tracker.requireFullRepair());

        // Skipped/unsubmitted frame invalidates base.
        tracker.commitSubmittedFrame(5);
        tracker.noteSkippedUnsubmittedFrame();
        QVERIFY(tracker.requireFullRepair());

        // Manifest rebase invalidates base.
        tracker.commitSubmittedFrame(6);
        tracker.noteManifestRebase(10);
        QVERIFY(tracker.requireFullRepair());
    }

    // ---- Harness smoke check: SqliteScaleProbe & ProcessResourceProbe ----
    void harnessSqliteScaleProbeAndProcessResourceProbeSanity()
    {
        {
            SqliteScaleProbe::Scope scope;
            sqlite3 *db = nullptr;
            QCOMPARE(sqlite3_open(":memory:", &db), SQLITE_OK);
            QVERIFY(db != nullptr);
            const auto closeDb = qScopeGuard([db] { sqlite3_close(db); });

            QCOMPARE(sqlite3_exec(db, "CREATE TABLE occurrence(id INTEGER PRIMARY KEY, val TEXT);", nullptr, nullptr, nullptr), SQLITE_OK);
            QCOMPARE(sqlite3_exec(db, "INSERT INTO occurrence VALUES (1, 'alpha'), (2, 'beta');", nullptr, nullptr, nullptr), SQLITE_OK);

            // Indexed lookup -> 0 fullscan steps, 1 row emitted, >0 decoded bytes.
            sqlite3_stmt *stmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(db, "SELECT val FROM occurrence WHERE id = 1;", -1, &stmt, nullptr), SQLITE_OK);
            QCOMPARE(sqlite3_step(stmt), SQLITE_ROW);
            sqlite3_finalize(stmt);

            const auto indexedSummary = SqliteScaleProbe::summary();
            QCOMPARE(indexedSummary.nonAllowlistedFullscanSteps, std::uint64_t{0});
            QVERIFY(indexedSummary.totalRowsEmitted >= 1);
            QVERIFY(indexedSummary.totalDecodedColumnBytes >= 5);

            // Deliberate full scan on forbidden table `occurrence` -> detected loudly!
            SqliteScaleProbe::reset();
            QCOMPARE(sqlite3_prepare_v2(db, "SELECT val FROM occurrence WHERE val = 'beta';", -1, &stmt, nullptr), SQLITE_OK);
            while (sqlite3_step(stmt) == SQLITE_ROW) {}
            sqlite3_finalize(stmt);
            const auto scanSummary = SqliteScaleProbe::summary();
            QVERIFY(scanSummary.nonAllowlistedFullscanSteps > 0);
        }

        // ProcessResourceProbe reports separate PSS & USS plus unlinked-inode bytes.
        const auto before = ProcessResourceProbe::sampleSelf();
        QVERIFY(before.openFdCount > 0);

        const QString unlinkedPath = m_tempDir->filePath(QStringLiteral("unlinked-probe.bin"));
        QFile f(unlinkedPath);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QByteArray payload(16384, 'Z');
        QCOMPARE(f.write(payload), payload.size());
        QVERIFY(f.flush());
        QVERIFY(QFile::remove(unlinkedPath)); // unlink while fd remains open!

        const auto held = ProcessResourceProbe::sampleSelf();
        QVERIFY(held.unlinkedInodeCount >= 1);
        QVERIFY(held.unlinkedInodeBytes >= 4096);

        f.close();
    }
};

QTEST_MAIN(P4ProjectionsAndCutsTest)
#include "test_p4_projections_and_cuts.moc"
