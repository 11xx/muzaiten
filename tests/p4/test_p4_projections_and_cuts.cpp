#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include "app/AppPaths.h"
#include "domain/CoreStore.h"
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

#include <sqlite3.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace muzaiten::projections;
using namespace muzaiten::p4;

namespace {

CatalogueBuildTrack makeBuildTrack(const std::string &path, const std::string &title, int rating,
                                   const std::string &recId)
{
    CatalogueBuildTrack t;
    auto &r = t.record;
    r.path = path;
    const auto slash = path.rfind('/');
    r.filename = slash == std::string::npos ? path : path.substr(slash + 1);
    r.title = title;
    r.artistName = "Artist";
    r.albumArtistName = "Artist";
    r.albumTitle = "Album";
    r.date = "2025";
    r.codec = "flac";
    r.rating0To100 = rating;
    r.durationMs = 180000;
    r.sampleRateHz = 44100;
    r.bitrateKbps = 900;
    r.channels = 2;
    r.bitDepth = 16;
    r.source = Search::TrackSource::Local;
    LocalFileIdentity lf;
    lf.id = "file_" + recId;
    lf.placementVersion = 1;
    r.localFile = lf;
    LocalCatalogueIdentity lc;
    lc.recording = recId;
    lc.canonicalRecording = recId;
    lc.observedRecording = recId;
    lc.artistKey = "artist/1";
    lc.albumKey = "album/1";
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

class P4ProjectionsAndCutsTest final {
public:
    NT_SUITE(P4ProjectionsAndCutsTest)
        NT_CASE(catalogueDeltaCowSnapshotsDoNotTear)
        NT_CASE(deltaEmitsEntityRangeAndMembershipKeys)
        NT_CASE(hashSlotCollisionUsesMonotonicDomainSeq)
        NT_CASE(chunkedQueueRechunkingPreservesSemantics)
        NT_CASE(framePinsManifestWithoutCrossDomainBarrier)
        NT_CASE(missingOrDelayedDomainRendersPendingNeverEmpty)
        NT_CASE(readPairPinsValidatedCutUnderConcurrentWrites)
        NT_CASE(readPairQueuesFifoAndReturnsBusyAtCap)
        NT_CASE(derivedCrossDomainValuesCarryOwnRevision)
        NT_CASE(surfaceBaseInvalidatedOnBypassRecreateAndRebase)
        NT_CASE(harnessSqliteScaleProbeAndProcessResourceProbeSanity)
    NT_END_SUITE()

    void initTestCase()
    {
        m_tempDir = std::make_unique<nt::TempDir>();
        NT_VERIFY(m_tempDir->isValid());
        m_stateRootEnv = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_tempDir->pathString());

        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), gen);
        NT_VERIFY2(pair.has_value(), pair ? "" : pair.error().detail);

        std::optional<CoreResult<void>> opened;
        m_coordinator = std::make_unique<DomainCoordinator>(
            *pair, DomainOpen::InitializePair,
            [&opened](CoreResult<void> res) {
                opened = std::move(res);
            });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 10000));
        NT_VERIFY2(opened->has_value(), *opened ? "" : opened->error().detail);
    }

    void cleanupTestCase()
    {
        closeCoordinator();
        m_stateRootEnv.reset();
        m_tempDir.reset();
    }

private:
    std::unique_ptr<nt::TempDir> m_tempDir;
    std::unique_ptr<nt::ScopedEnv> m_stateRootEnv;
    std::unique_ptr<DomainCoordinator> m_coordinator;

    void closeCoordinator()
    {
        if (!m_coordinator) return;
        bool closed = false;
        m_coordinator->close([&closed] { closed = true; });
        const bool ok = nt::waitFor([&closed] { return closed; }, 10000);
        m_coordinator.reset();
        NT_VERIFY(ok && closed);
    }

    // ---- I4: Copy-on-write CatalogueDelta snapshots never tear under concurrent edits ----
    void catalogueDeltaCowSnapshotsDoNotTear()
    {
        CatalogueBuildInput input;
        input.searchCacheFormatVersion = 1;
        input.foldVersion = 1;
        input.schemaVersion = 1;
        input.catalogueRevision = 1;
        input.tracks.push_back(makeBuildTrack("/lib/a.flac", "A", 40, "rec_a"));
        input.tracks.push_back(makeBuildTrack("/lib/b.flac", "B", 60, "rec_b"));

        const std::string idxPath = m_tempDir->filePathString("catalogue-cow.idx");
        std::string err;
        NT_VERIFY2(writeCatalogueProjection(idxPath, "stamp-1", input, {}, &err), err);
        const auto base = CatalogueSnapshot::open(idxPath, "stamp-1");
        NT_VERIFY(base != nullptr);

        CatalogueDelta delta;
        delta.setRatingByPath("/lib/a.flac", 80, true);
        delta.setFlagBySubject("rec_a", true, false, std::nullopt);
        const CatalogueDelta::Snapshot pinnedV1 = delta.snapshot();
        NT_COMPARE(pinnedV1.version(), std::uint64_t{2});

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
            NT_COMPARE(tA.effectiveRating0To100, 80);
            NT_VERIFY(tA.hasUserRating);
            bool neverRadio = false, noLearn = false, contentPin = false;
            base->resolveCanonicalRadioFlags(0, pinnedV1, neverRadio, noLearn, contentPin);
            NT_VERIFY(neverRadio);
            NT_VERIFY(!noLearn);
        }
        writer.join();

        NT_COMPARE(pinnedV1.version(), std::uint64_t{2});
        NT_COMPARE(delta.version(), std::uint64_t{302});
        // Latest snapshot reflects the final committed edits.
        const CatalogueDelta::Snapshot latest = delta.snapshot();
        NT_COMPARE(latest.version(), std::uint64_t{302});
        const Track latestA = base->materializeTrack(0, latest);
        NT_COMPARE(latestA.effectiveRating0To100, (99 % 5) * 20);
    }

    // ---- I4: Keyed deltas emit entity, range, membership, absence, alias & trust keys ----
    void deltaEmitsEntityRangeAndMembershipKeys()
    {
        LogicalCatalogueDeltaTracker tracker(/*topN=*/2);
        NT_VERIFY(tracker.queryByGenre("jazz").empty());

        // 1. Insert into an empty filter -> emits Entity + Membership + Absence keys.
        const KeyedDeltaRecord d1 = tracker.upsertItem({"rec-1", "jazz", 70, "local"});
        NT_VERIFY(containsKey(d1, DeltaKeyKind::Entity, "rec:rec-1"));
        NT_VERIFY(containsKey(d1, DeltaKeyKind::Membership, "genre:jazz"));
        NT_VERIFY(containsKey(d1, DeltaKeyKind::Absence, "genre:jazz"));
        NT_COMPARE(tracker.queryByGenre("jazz"), (std::vector<std::string>{"rec-1"}));

        // 2. Round-trip serialize/deserialize stays compact O(changed keys).
        const auto bytes = d1.serialize();
        NT_VERIFY(bytes.size() < 256);
        const auto decoded = KeyedDeltaRecord::deserialize(bytes);
        NT_VERIFY(decoded.has_value());
        NT_COMPARE(decoded->domainSeq, d1.domainSeq);
        NT_COMPARE(decoded->keys, d1.keys);

        // 3. Shifting top-N sorted order emits Range key alongside Entity key.
        (void)tracker.upsertItem({"rec-2", "rock", 80, "local"});
        const KeyedDeltaRecord d3 = tracker.upsertItem({"rec-3", "rock", 95, "local"});
        NT_VERIFY(containsKey(d3, DeltaKeyKind::Entity, "rec:rec-3"));
        NT_VERIFY(containsKey(d3, DeltaKeyKind::Range, "topN:rating_desc"));
        NT_COMPARE(tracker.queryTopRated(), (std::vector<std::string>{"rec-3", "rec-2"}));

        // 4. Changing genre alias without changing rec_id emits AliasContext + Membership + Absence.
        const KeyedDeltaRecord dAlias = tracker.updateGenreAlias("jazz", "improvised");
        NT_VERIFY(containsKey(dAlias, DeltaKeyKind::AliasContext, "alias:jazz"));
        NT_VERIFY(containsKey(dAlias, DeltaKeyKind::Membership, "genre:jazz"));
        NT_VERIFY(containsKey(dAlias, DeltaKeyKind::Membership, "genre:improvised"));
        NT_VERIFY(containsKey(dAlias, DeltaKeyKind::Absence, "genre:improvised"));
        NT_COMPARE(tracker.queryByGenre("improvised"), (std::vector<std::string>{"rec-1"}));

        // 5. Changing principal trust context without changing rec_id emits TrustContext + Range.
        const KeyedDeltaRecord dTrust = tracker.updatePrincipalTrust("local", false);
        NT_VERIFY(containsKey(dTrust, DeltaKeyKind::TrustContext, "principal:local"));
        NT_VERIFY(containsKey(dTrust, DeltaKeyKind::Range, "topN:rating_desc"));
        NT_VERIFY(tracker.queryTopRated().empty());
    }

    // ---- I4: Hash-slot collision stores monotonic domain seq and never under-invalidates ----
    void hashSlotCollisionUsesMonotonicDomainSeq()
    {
        // Force two completely distinct keys into the exact same slot (slot 3).
        HashSlotVersionTable table(16, [](const DeltaKey &) -> std::uint64_t { return 3; });
        const DeltaKey keyA{DeltaKeyKind::Entity, "catalogue", "rec:alpha"};
        const DeltaKey keyB{DeltaKeyKind::Entity, "catalogue", "rec:beta"};
        NT_COMPARE(table.slotOf(keyA), table.slotOf(keyB));

        table.recordChange(10, keyA);
        NT_COMPARE(table.slotVersion(3), std::uint64_t{10});
        NT_VERIFY(table.needsInvalidation(keyA, 9));
        NT_VERIFY(!table.needsInvalidation(keyA, 10));

        // Older sequence arriving out-of-order MUST NOT regress the monotonic slot seq.
        table.recordChange(7, keyB);
        NT_COMPARE(table.slotVersion(3), std::uint64_t{10});

        // Newer change on colliding keyB advances slot to max(10, 15) = 15:
        // conservative over-invalidation for keyA, NEVER under-invalidation for either key!
        table.recordChange(15, keyB);
        NT_COMPARE(table.slotVersion(3), std::uint64_t{15});
        NT_VERIFY(table.needsInvalidation(keyB, 14));
        NT_VERIFY(table.needsInvalidation(keyA, 10));
        NT_VERIFY(!table.needsInvalidation(keyB, 15));
    }

    // ---- I4: Chunked queue projection rechunking preserves logical order without drift ----
    void chunkedQueueRechunkingPreservesSemantics()
    {
        std::vector<Track> rows;
        rows.reserve(600);
        for (int i = 0; i < 600; ++i) {
            Track t;
            t.path = "/q/" + std::to_string(i) + ".flac";
            t.title = "Track " + std::to_string(i);
            t.queueOccurrenceId = "occ-" + std::to_string(i);
            rows.push_back(std::move(t));
        }

        const auto proj256 = ChunkedQueueProjection::fromTracks(rows, 256);
        NT_COMPARE(proj256.size(), std::size_t{600});
        NT_COMPARE(proj256.chunkCount(), std::size_t{3});

        const auto proj64 = proj256.rechunk(64);
        NT_COMPARE(proj64.size(), std::size_t{600});
        NT_COMPARE(proj64.chunkCount(), std::size_t{10});
        NT_COMPARE(proj64.occurrenceIds(), proj256.occurrenceIds());

        const auto sliceA = proj256.slice(240, 32);
        const auto sliceB = proj64.slice(240, 32);
        NT_COMPARE(sliceA.size(), std::size_t{32});
        NT_COMPARE(sliceB.size(), std::size_t{32});
        for (std::size_t i = 0; i < 32; ++i) {
            NT_COMPARE(sliceA.at(i).queueOccurrenceId, sliceB.at(i).queueOccurrenceId);
            NT_COMPARE(sliceA.at(i).path, sliceB.at(i).path);
        }
    }

    // ---- I5: Frame pins manifest without blocking on stalled domains ----
    void framePinsManifestWithoutCrossDomainBarrier()
    {
        FaultInjectingTransport transport("gen-1");
        transport.publishDomain("catalogue", 1, 10);
        transport.publishDomain("source_index", 1, 5);
        transport.publishDomain("transport", 1, 1);

        // Stall catalogue compaction and delay source_index: transport manifest MUST still advance!
        transport.setDomainStalled("catalogue", true);
        transport.publishDomain("transport", 1, 2);

        const auto pinned = transport.pinManifest();
        NT_VERIFY(pinned != nullptr);
        const auto pinnedTransport = pinned->domain("transport");
        const auto pinnedCatalogue = pinned->domain("catalogue");
        NT_VERIFY(pinnedTransport.has_value() && pinnedCatalogue.has_value());
        NT_COMPARE(pinnedTransport->sequence, std::uint64_t{2});
        NT_VERIFY(pinnedCatalogue->stalled);

        // Concurrent later publications + reversed domain acks do not mutate the pinned frame manifest.
        transport.enqueueDomainAck("transport", 1, 3);
        transport.enqueueDomainAck("transport", 1, 5);
        transport.flushDomainAcksReversed();

        const auto pinnedTransportAfter = pinned->domain("transport");
        NT_VERIFY(pinnedTransportAfter.has_value());
        NT_COMPARE(pinnedTransportAfter->sequence, std::uint64_t{2});
        const auto newer = transport.pinManifest();
        const auto newerTransport = newer->domain("transport");
        NT_VERIFY(newerTransport.has_value());
        NT_COMPARE(newerTransport->sequence, std::uint64_t{5});

        // Delta drop triggers explicit compaction rebase requirement.
        transport.setDropNextDeltas(1);
        NT_VERIFY(!transport.deliverDelta("catalogue", 11));
        NT_VERIFY(transport.needsRebase("catalogue"));
        transport.triggerCompactionRebase("catalogue", 2);
        transport.acknowledgeRebase("catalogue");
        NT_VERIFY(!transport.needsRebase("catalogue"));
        const auto rebasedManifest = transport.pinManifest();
        const auto rebasedCatalogue = rebasedManifest->domain("catalogue");
        NT_VERIFY(rebasedCatalogue.has_value());
        NT_COMPARE(rebasedCatalogue->baseGeneration, std::uint64_t{2});
    }

    // ---- I5: Delayed or unarrived remote/async domain rows render Pending, never Empty ----
    void missingOrDelayedDomainRendersPendingNeverEmpty()
    {
        FaultInjectingTransport transport("gen-1");
        Track t1;
        t1.path = "/music/r1.flac";
        t1.title = "Row 1";
        t1.queueOccurrenceId = "occ-1";

        Track t2;
        t2.path = "/music/r2.flac";
        t2.title = "Row 2";
        t2.queueOccurrenceId = "occ-2";

        transport.seedRow("occ-1", t1);
        transport.setRowPageLatencyEnabled(true);
        transport.seedRow("occ-2", t2);

        // Ready row returns exact Track; delayed row returns explicit RowState::Pending with ticket.
        const RowSlot slot1 = transport.fetchRow("occ-1");
        NT_COMPARE(slot1.state, RowState::Ready);
        NT_VERIFY(slot1.track.has_value());
        NT_COMPARE(slot1.track->queueOccurrenceId, std::string("occ-1"));

        const RowSlot slot2Pending = transport.fetchRow("occ-2");
        NT_COMPARE(slot2Pending.state, RowState::Pending);
        NT_VERIFY(slot2Pending.ticket > 0);
        NT_COMPARE(slot2Pending.occurrenceId, std::string("occ-2"));
        NT_VERIFY(!slot2Pending.track.has_value());

        // Unarrived remote row under latency also surfaces Pending (never misattributed to occ-1).
        const RowSlot slotRemote = transport.fetchRow("occ-remote");
        NT_COMPARE(slotRemote.state, RowState::Pending);
        NT_COMPARE(slotRemote.occurrenceId, std::string("occ-remote"));

        // Completing occ-2's ticket transitions Pending -> Ready with exact occurrence attribution.
        NT_VERIFY(transport.completeTicket(slot2Pending.ticket));
        const RowSlot slot2Ready = transport.fetchRow("occ-2");
        NT_COMPARE(slot2Ready.state, RowState::Ready);
        NT_VERIFY(slot2Ready.track.has_value());
        NT_COMPARE(slot2Ready.track->queueOccurrenceId, std::string("occ-2"));
        NT_COMPARE(slot2Ready.track->title, std::string("Row 2"));
    }

    // ---- I6: DomainCoordinator::readPair pins validated Core+History cut under concurrent writes ----
    void readPairPinsValidatedCutUnderConcurrentWrites()
    {
        // Seed one recording in Core and one listen in History.
        const std::string recId = TypeId::mint("recording").format();
        const std::string listenId = TypeId::mint("listen").format();
        const std::string cmdId = TypeId::mint("edit").format();

        std::optional<CoreResult<CoreCommandOutcome>> coreRes;
        const auto coreAdmit = m_coordinator->submit(
            m_coordinator->aliveToken(),
            muzaiten::domain::CoreCommand{cmdId, oneRecording(recId), {}},
            [&coreRes](CoreResult<CoreCommandOutcome> res) {
                coreRes = std::move(res);
            });
        NT_VERIFY(coreAdmit.has_value());
        NT_VERIFY(nt::waitFor([&] { return coreRes.has_value(); }, 5000));
        NT_VERIFY2(coreRes->has_value(), *coreRes ? "" : coreRes->error().detail);

        std::optional<CoreResult<NativeListenOutcome>> histRes;
        const auto histAdmit = m_coordinator->submit(
            m_coordinator->aliveToken(),
            makeListen(listenId, recId, 1700000001000ULL),
            [&histRes](CoreResult<NativeListenOutcome> res) {
                histRes = std::move(res);
            });
        NT_VERIFY(histAdmit.has_value());
        NT_VERIFY(nt::waitFor([&] { return histRes.has_value(); }, 5000));
        NT_VERIFY2(histRes->has_value(), *histRes ? "" : histRes->error().detail);

        // Pin a validated paired cut, hold the scan briefly while submitting concurrent Core+History writes,
        // and verify the pinned cut sees exact mutually consistent frontiers and pre-concurrent-write state!
        std::binary_semaphore scanEntered{0};
        std::binary_semaphore releaseScan{0};
        std::optional<PairedCut> observedInScan;
        std::optional<CoreResult<PairedCut>> readOutcome;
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
            });
        NT_VERIFY(readReq.has_value());

        // Wait until the paired read has pinned both snapshots and resumed writers.
        NT_VERIFY(scanEntered.try_acquire_for(std::chrono::seconds(5)));

        // Submit concurrent write while readPair scan is still active (must not deadlock writers!).
        std::optional<CoreResult<CoreCommandOutcome>> write2Res;
        const auto w2 = m_coordinator->submit(
            m_coordinator->aliveToken(),
            muzaiten::domain::CoreCommand{TypeId::mint("edit").format(), oneRecording(rec2Id), {}},
            [&write2Res](CoreResult<CoreCommandOutcome> res) {
                write2Res = std::move(res);
            });
        NT_VERIFY(w2.has_value());
        NT_VERIFY(nt::waitFor([&] { return write2Res.has_value(); }, 5000));
        NT_VERIFY2(write2Res->has_value(), *write2Res ? "" : write2Res->error().detail);

        releaseScan.release();
        NT_VERIFY(nt::waitFor([&] { return readOutcome.has_value(); }, 5000));
        NT_VERIFY(readOutcome->has_value());
        NT_VERIFY(observedInScan.has_value());
        NT_VERIFY(sawInitialRec);
        NT_VERIFY(!sawConcurrentRec); // Snapshot pinned BEFORE concurrent write committed!
        NT_VERIFY(observedInScan->applied <= observedInScan->coreFrontier);
        NT_VERIFY(m_coordinator->currentCut().has_value());
    }

    // ---- I6: readPair queues FIFO up to maxPending=16 and returns CoreErrorCode::Busy on 17th ----
    void readPairQueuesFifoAndReturnsBusyAtCap()
    {
        std::binary_semaphore firstEntered{0};
        std::binary_semaphore releaseFirst{0};
        std::vector<int> completionOrder;

        // 1 active read pinned on reader lane.
        const auto r0 = m_coordinator->readPair(
            m_coordinator->aliveToken(),
            [&](const PairedRead &, const std::function<bool()> &) -> CoreResult<void> {
                firstEntered.release();
                releaseFirst.acquire();
                return {};
            },
            [&completionOrder](CoreResult<PairedCut> cut) {
                if (cut) completionOrder.push_back(0);
            });
        NT_VERIFY(r0.has_value());
        NT_VERIFY(firstEntered.try_acquire_for(std::chrono::seconds(5)));

        // Enqueue 16 pending reads (exact maxPending capacity).
        for (int i = 1; i <= 16; ++i) {
            const auto req = m_coordinator->readPair(
                m_coordinator->aliveToken(),
                {},
                [i, &completionOrder](CoreResult<PairedCut> cut) {
                    if (cut) completionOrder.push_back(i);
                });
            NT_VERIFY2(req.has_value(), "Pending read " + std::to_string(i) + " refused early");
        }

        // 17th queued read MUST synchronously refuse with CoreErrorCode::Busy!
        const auto overflow = m_coordinator->readPair(m_coordinator->aliveToken(), {}, [](CoreResult<PairedCut>) {});
        NT_VERIFY(!overflow.has_value());
        NT_COMPARE(overflow.error().code, CoreErrorCode::Busy);

        // Release first read -> all 17 (0..16) complete in strict FIFO order!
        releaseFirst.release();
        NT_VERIFY(nt::waitFor([&] { return completionOrder.size() == 17; }, 10000));
        NT_COMPARE(completionOrder.size(), std::size_t{17});
        for (int i = 0; i < 17; ++i) {
            NT_COMPARE(completionOrder.at(static_cast<std::size_t>(i)), i);
        }
    }

    // ---- I7: Cross-domain derived aggregates publish atomically under own revision ----
    void derivedCrossDomainValuesCarryOwnRevision()
    {
        struct RatingListenAggregate {
            std::string recordingId;
            int effectiveRating = 0;
            int listenCount = 0;
            std::uint64_t coreSeq = 0;
            std::uint64_t historySeq = 0;
        };

        DerivedCrossDomainPublisher<RatingListenAggregate> publisher;
        const auto rev1 = publisher.publish({1, 1}, {"rec-1", 60, 4, 1, 1});
        NT_COMPARE(rev1, Async::Revision{1});
        const auto pinned1 = publisher.pin();

        // Publish updated cross-domain aggregate atomically (new rating + new listen count together).
        const auto rev2 = publisher.publish({2, 2}, {"rec-1", 100, 5, 2, 2});
        NT_COMPARE(rev2, Async::Revision{2});
        const auto pinned2 = publisher.pin();

        // Earlier pinned reader never sees torn mix of rating=100 with listenCount=4.
        NT_COMPARE(pinned1->revision, Async::Revision{1});
        NT_COMPARE(pinned1->value.effectiveRating, 60);
        NT_COMPARE(pinned1->value.listenCount, 4);

        NT_COMPARE(pinned2->revision, Async::Revision{2});
        NT_COMPARE(pinned2->value.effectiveRating, 100);
        NT_COMPARE(pinned2->value.listenCount, 5);
        NT_COMPARE(pinned2->inputTokens, (std::vector<Async::Revision>{2, 2}));
    }

    // ---- I16 (non-pixel contract stub pending Umber P9): surface base invalidation rules ----
    void surfaceBaseInvalidatedOnBypassRecreateAndRebase()
    {
        static_assert(SurfaceRepairTracker::kNonPixelContractStubPendingUmberP9);
        SurfaceRepairTracker tracker;

        // Fresh surface has unknown base -> must require full repair.
        NT_VERIFY(tracker.requireFullRepair());
        NT_VERIFY(!tracker.submittedBaseEpoch().has_value());
        NT_VERIFY(tracker.planFrame(1, /*incrementalDamageProvided=*/true).fullRepairRequired);

        // Ordinary incremental commit retains submitted base epoch.
        tracker.commitSubmittedFrame(1);
        NT_VERIFY(!tracker.requireFullRepair());
        NT_COMPARE(tracker.submittedBaseEpoch(), std::optional<std::uint64_t>{1});
        const auto incPlan = tracker.planFrame(2, /*incrementalDamageProvided=*/true);
        NT_VERIFY(!incPlan.fullRepairRequired);
        NT_COMPARE(incPlan.submittedBaseEpoch, std::optional<std::uint64_t>{1});

        // Direct-path bypass invalidates base -> full repair required.
        tracker.noteDirectPathBypass();
        NT_VERIFY(tracker.requireFullRepair());
        NT_VERIFY(!tracker.submittedBaseEpoch().has_value());
        NT_VERIFY(tracker.planFrame(3, true).fullRepairRequired);

        // Resize/recreate invalidates base.
        tracker.commitSubmittedFrame(3);
        NT_VERIFY(!tracker.requireFullRepair());
        tracker.noteSurfaceResizeOrRecreate();
        NT_VERIFY(tracker.requireFullRepair());

        // Device loss invalidates base.
        tracker.commitSubmittedFrame(4);
        tracker.noteDeviceLoss();
        NT_VERIFY(tracker.requireFullRepair());

        // Skipped/unsubmitted frame invalidates base.
        tracker.commitSubmittedFrame(5);
        tracker.noteSkippedUnsubmittedFrame();
        NT_VERIFY(tracker.requireFullRepair());

        // Manifest rebase invalidates base.
        tracker.commitSubmittedFrame(6);
        tracker.noteManifestRebase(10);
        NT_VERIFY(tracker.requireFullRepair());
    }

    // ---- Harness smoke check: SqliteScaleProbe & ProcessResourceProbe ----
    void harnessSqliteScaleProbeAndProcessResourceProbeSanity()
    {
        {
            SqliteScaleProbe::Scope scope;
            sqlite3 *db = nullptr;
            NT_COMPARE(sqlite3_open(":memory:", &db), SQLITE_OK);
            NT_VERIFY(db != nullptr);
            const auto closeDb = nt::makeScopeGuard([db] { sqlite3_close(db); });

            NT_COMPARE(sqlite3_exec(db, "CREATE TABLE occurrence(id INTEGER PRIMARY KEY, val TEXT);", nullptr, nullptr, nullptr), SQLITE_OK);
            NT_COMPARE(sqlite3_exec(db, "INSERT INTO occurrence VALUES (1, 'alpha'), (2, 'beta');", nullptr, nullptr, nullptr), SQLITE_OK);

            // Indexed lookup -> 0 fullscan steps, 1 row emitted, >0 decoded bytes.
            sqlite3_stmt *stmt = nullptr;
            NT_COMPARE(sqlite3_prepare_v2(db, "SELECT val FROM occurrence WHERE id = 1;", -1, &stmt, nullptr), SQLITE_OK);
            NT_COMPARE(sqlite3_step(stmt), SQLITE_ROW);
            sqlite3_finalize(stmt);

            const auto indexedSummary = SqliteScaleProbe::summary();
            NT_COMPARE(indexedSummary.nonAllowlistedFullscanSteps, std::uint64_t{0});
            NT_VERIFY(indexedSummary.totalRowsEmitted >= 1);
            NT_VERIFY(indexedSummary.totalDecodedColumnBytes >= 5);

            // Deliberate full scan on forbidden table `occurrence` -> detected loudly!
            SqliteScaleProbe::reset();
            NT_COMPARE(sqlite3_prepare_v2(db, "SELECT val FROM occurrence WHERE val = 'beta';", -1, &stmt, nullptr), SQLITE_OK);
            while (sqlite3_step(stmt) == SQLITE_ROW) {}
            sqlite3_finalize(stmt);
            const auto scanSummary = SqliteScaleProbe::summary();
            NT_VERIFY(scanSummary.nonAllowlistedFullscanSteps > 0);
        }

        // ProcessResourceProbe reports separate PSS & USS plus unlinked-inode bytes.
        const auto before = ProcessResourceProbe::sampleSelf();
        NT_VERIFY(before.openFdCount > 0);

        const std::filesystem::path unlinkedPath = m_tempDir->filePath("unlinked-probe.bin");
        const int fd = ::open(unlinkedPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        NT_VERIFY(fd >= 0);
        const auto closeFd = nt::makeScopeGuard([fd] { ::close(fd); });
        const std::string payload(16384, 'Z');
        NT_COMPARE(::write(fd, payload.data(), payload.size()), static_cast<ssize_t>(payload.size()));
        NT_COMPARE(::unlink(unlinkedPath.c_str()), 0); // unlink while fd remains open!

        const auto held = ProcessResourceProbe::sampleSelf();
        NT_VERIFY(held.unlinkedInodeCount >= 1);
        NT_VERIFY(held.unlinkedInodeBytes >= 4096);
    }
};

NT_MAIN(P4ProjectionsAndCutsTest)
