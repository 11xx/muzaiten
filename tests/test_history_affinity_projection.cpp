#include "app/AppPaths.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "projections/CatalogueSnapshot.h"
#include "projections/HistoryAffinityProjection.h"
#include "reco/RadioMix.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::projections;
namespace md = muzaiten::musicdata;
using muzaiten::native::Json;

namespace {

std::string mintId(std::string_view prefix)
{
    return md::TypeId::mint(prefix).format();
}

CatalogueItem makeItem(md::RecordKind kind, const Json &body)
{
    return CatalogueItem{kind, md::buildTwinRecord(body.dump() + '\n')};
}

std::string canonicalPathString(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    return ec ? std::string{} : canon.string();
}

int countOpenFdsMatching(std::string_view canonicalPath)
{
    int count = 0;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        std::error_code linkEc;
        const auto target = std::filesystem::read_symlink(entry.path(), linkEc);
        if (!linkEc && target.string() == canonicalPath) {
            ++count;
        }
    }
    return count;
}

} // namespace

class TestHistoryAffinityProjection final {
public:
    NT_SUITE(TestHistoryAffinityProjection)
        NT_CASE(compilesPlaysListensBaselinesForgetsAndSameAs)
    NT_END_SUITE()

private:
    bool submitCore(DomainCoordinator &coord, CoreCommand cmd)
    {
        bool done = false;
        bool ok = false;
        std::string err;
        auto sent = coord.submit(coord.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> res) {
            done = true;
            ok = res.has_value();
            if (!res) {
                err = res.error().detail;
            }
        });
        if (!sent) {
            return false;
        }
        if (!nt::waitFor([&] { return done; }, 10000)) {
            return false;
        }
        if (!ok) {
            std::fprintf(stderr, "CoreCommand failed: %s\n", err.c_str());
        }
        return ok;
    }

    bool submitRuntime(DomainCoordinator &coord, std::string kind, const Json &body)
    {
        HistoryRuntimeRecord rec{
            md::TypeId::mint("evt").format(),
            std::move(kind),
            body.dump(),
        };
        bool done = false;
        bool ok = false;
        std::string err;
        auto sent = coord.submit(coord.aliveToken(), std::move(rec), [&](CoreResult<void> res) {
            done = true;
            ok = res.has_value();
            if (!res) {
                err = res.error().detail;
            }
        });
        if (!sent) {
            return false;
        }
        if (!nt::waitFor([&] { return done; }, 10000)) {
            return false;
        }
        if (!ok) {
            std::fprintf(stderr, "HistoryRuntime failed: %s\n", err.c_str());
        }
        return ok;
    }

    bool submitObservations(DomainCoordinator &coord, std::vector<CatalogueItem> items)
    {
        bool done = false;
        bool ok = false;
        std::string err;
        auto sent = coord.appendHistoryObservations(coord.aliveToken(), std::move(items), [&](CoreResult<HistoryCommit> res) {
            done = true;
            ok = res.has_value();
            if (!res) {
                err = res.error().detail;
            }
        });
        if (!sent) {
            return false;
        }
        if (!nt::waitFor([&] { return done; }, 10000)) {
            return false;
        }
        if (!ok) {
            std::fprintf(stderr, "HistoryObservations failed: %s\n", err.c_str());
        }
        return ok;
    }

public:
    void compilesPlaysListensBaselinesForgetsAndSameAs()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        nt::ScopedEnv idleEnv("MZT_HISTORY_IDLE_CLOSE_MS", "50");

        AppPaths::Profile profile;
        profile.root = temp.pathString();
        profile.data = temp.filePathString("data");
        profile.state = temp.filePathString("state");
        profile.cache = temp.filePathString("cache");
        profile.config = temp.filePathString("config");
        NT_VERIFY(temp.mkpath("data"));
        NT_VERIFY(temp.mkpath("state"));
        NT_VERIFY(temp.mkpath("cache"));
        NT_VERIFY(temp.mkpath("config"));

        const auto generation = GenerationId::mint();
        const auto histPathRes = HistoryPath::checked(profile, generation);
        NT_VERIFY(histPathRes.has_value());
        const HistoryPath historyPath = *histPathRes;

        bool ready = false;
        bool ok = false;
        DomainCoordinator coord(historyPath, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        bool closed = false;
        const auto closeGuard = nt::makeScopeGuard([&] {
            if (!closed) {
                coord.close([&] { closed = true; });
                (void)nt::waitFor([&] { return closed; }, 10000);
            }
        });
        NT_VERIFY(nt::waitFor([&] { return ready; }, 10000));
        NT_VERIFY(ok);

        const auto coreInstall = [&] {
            auto c = CoreStore::open(historyPath.corePath());
            return c ? c->installation() : std::unexpected(c.error());
        }();
        NT_VERIFY(coreInstall.has_value());
        const auto histInstall = [&] {
            auto h = HistoryStore::open(historyPath);
            return h ? h->installation() : std::unexpected(h.error());
        }();
        NT_VERIFY(histInstall.has_value());

        const std::string recCanon = mintId("recording");
        const std::string recAlias = mintId("recording");
        const std::string recImported = mintId("recording");
        const std::string recForgotten = mintId("recording");
        const std::string fileA = mintId("file");
        const std::string fileNoLearn = mintId("file");

        // Admit recordings + SameAs alias (recAlias -> recCanon, canonical is lexicographically smaller).
        {
            AdmitCatalogue admit;
            admit.origin = coreInstall->writerOrigin;
            admit.records.push_back(makeItem(md::RecordKind::Recording, Json{{"id", recCanon}, {"title", "Song A"}}));
            admit.records.push_back(makeItem(md::RecordKind::Recording, Json{{"id", recAlias}, {"title", "Song A Alt"}}));
            admit.records.push_back(makeItem(md::RecordKind::Recording, Json{{"id", recImported}, {"title", "Old Classic"}}));
            admit.records.push_back(makeItem(md::RecordKind::Recording, Json{{"id", recForgotten}, {"title", "Forgot Me"}}));
            admit.records.push_back(makeItem(md::RecordKind::Link, Json{
                {"id", mintId("link")},
                {"from", std::min(recAlias, recCanon)},
                {"to", std::max(recAlias, recCanon)},
                {"relation", "same-as"},
                {"state", "accepted"},
                {"supersedes", Json::array()},
                {"origin", coreInstall->writerOrigin},
                {"at", std::int64_t{1700000000000}},
            }));
            NT_VERIFY(submitCore(coord, CoreCommand{mintId("cmd"), std::move(admit), {}}));
        }
        const std::string canonA = std::min(recCanon, recAlias);

        // 1. Play events on Song A: 1 finished (t=1700001000) + 1 early skip (t=1700002000)
        //    + 1 play on Song A before a path forget (t=1700000100) + 1 play on NoLearn copy.
        NT_VERIFY(submitRuntime(coord, "play-event/1", Json{
            {"track", Json{{"path", "/music/a.flac"}, {"file", fileA}, {"recording", recAlias}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", std::int64_t{1700000100}},
            {"played_ms", std::int64_t{200000}},
            {"duration_ms", std::int64_t{200000}},
        }));
        NT_VERIFY(submitRuntime(coord, "play-event/1", Json{
            {"track", Json{{"path", "/music/a.flac"}, {"file", fileA}, {"recording", recAlias}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", std::int64_t{1700001000}},
            {"played_ms", std::int64_t{200000}},
            {"duration_ms", std::int64_t{200000}},
        }));
        NT_VERIFY(submitRuntime(coord, "play-event/1", Json{
            {"track", Json{{"path", "/music/a.flac"}, {"file", fileA}, {"recording", recCanon}}},
            {"outcome", "skipped"},
            {"source", "radio"},
            {"started_at", std::int64_t{1700002000}},
            {"played_ms", std::int64_t{15000}},
            {"duration_ms", std::int64_t{200000}},
        }));
        NT_VERIFY(submitRuntime(coord, "play-event/1", Json{
            {"track", Json{{"path", "/music/nolearn.flac"}, {"file", fileNoLearn}, {"recording", recCanon}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", std::int64_t{1700003000}},
            {"played_ms", std::int64_t{200000}},
            {"duration_ms", std::int64_t{200000}},
        }));

        // Path-scoped forget at t=1700000500 (include_imported=false) drops the t=1700000100 play only.
        NT_VERIFY(submitRuntime(coord, "org.muzaiten.forget-behavior/1", Json{
            {"occurred_at", std::int64_t{1700000500}},
            {"include_imported", false},
            {"paths", Json::array({"/music/a.flac"})},
        }));

        // Plays & recording-scoped forget (include_imported=true) on recForgotten.
        NT_VERIFY(submitRuntime(coord, "play-event/1", Json{
            {"track", Json{{"path", "/music/forgot.flac"}, {"recording", recForgotten}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", std::int64_t{1700000200}},
            {"played_ms", std::int64_t{180000}},
            {"duration_ms", std::int64_t{180000}},
        }));
        NT_VERIFY(submitRuntime(coord, "org.muzaiten.forget-behavior/1", Json{
            {"occurred_at", std::int64_t{1700000900}},
            {"include_imported", true},
            {"recording", recForgotten},
        }));

        // 2. Imported listens + aggregate-count/1 baselines.
        const std::string lineage = mintId("history");
        const std::int64_t oldImportedAt = 1600000000; // long ago -> Rediscovery eligible!
        NT_VERIFY(submitObservations(coord, {
            makeItem(md::RecordKind::History, Json{
                {"id", lineage}, {"kind", "imported"},
                {"listener", histInstall->listener},
            }),
            // Imported listen on recAlias (before path-only forget with include_imported=false -> MUST survive!).
            makeItem(md::RecordKind::Listen, Json{
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", histInstall->writerOrigin},
                {"witness", "provider-row"}, {"recording", recAlias},
                {"at", Json{{"utc", std::int64_t{1700000200} * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Imported listen on recImported with NO play-event/1 -> MUST populate lastPlayedAtSecs for Rediscovery!
            makeItem(md::RecordKind::Listen, Json{
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", histInstall->writerOrigin},
                {"witness", "provider-row"}, {"recording", recImported},
                {"at", Json{{"utc", oldImportedAt * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Imported listen on recForgotten before include_imported=true cutoff -> MUST be dropped!
            makeItem(md::RecordKind::Listen, Json{
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", histInstall->writerOrigin},
                {"witness", "provider-row"}, {"recording", recForgotten},
                {"at", Json{{"utc", std::int64_t{1700000300} * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Imported listen on recForgotten AFTER cutoff -> MUST survive!
            makeItem(md::RecordKind::Listen, Json{
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", histInstall->writerOrigin},
                {"witness", "provider-row"}, {"recording", recForgotten},
                {"at", Json{{"utc", std::int64_t{1700005000} * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Two aggregate-count/1 baselines for Song A (6 and 11 -> max must be 11, not 17!).
            makeItem(md::RecordKind::Evidence, Json{
                {"id", mintId("evidence")}, {"subject", lineage}, {"kind", "aggregate-count/1"},
                {"class", "private"}, {"at", std::int64_t{1700000000000}},
                {"method", "provider-backfill"}, {"attribution", Json::object()},
                {"value", Json{{"source", "listenbrainz"}, {"artist", "Artist"}, {"title", "Song A"},
                    {"count", 6}, {"synced_at", std::int64_t{1700000000000}}, {"recording", recAlias}}},
            }),
            makeItem(md::RecordKind::Evidence, Json{
                {"id", mintId("evidence")}, {"subject", lineage}, {"kind", "aggregate-count/1"},
                {"class", "private"}, {"at", std::int64_t{1700000001000}},
                {"method", "provider-backfill"}, {"attribution", Json::object()},
                {"value", Json{{"source", "lastfm"}, {"artist", "Artist"}, {"title", "Song A"},
                    {"count", 11}, {"synced_at", std::int64_t{1700000001000}}, {"recording", recCanon}}},
            }),
        }));

        // Let the lazy History lane close history.sqlite after writes.
        // An open connection keeps the log open. The database file itself can stay
        // open for the freshness stamp.
        const std::string historyLog = canonicalPathString(historyPath.filePath()) + "-wal";
        NT_VERIFY(nt::waitFor([&] { return countOpenFdsMatching(historyLog) == 0; }, 5000));

        auto core = CoreStore::open(historyPath.corePath());
        NT_VERIFY(core.has_value());

        const std::unordered_map<std::string, std::string> pathToFile = {
            {"/music/a.flac", fileA},
            {"/music/nolearn.flac", fileNoLearn},
        };

        // Cold compile: builds history-affinity.idx and maps it.
        const auto compiled = openOrCompileHistoryAffinity(historyPath, *core, &pathToFile);
        NT_VERIFY2(compiled.ok && compiled.snapshot != nullptr, compiled.error);
        NT_COMPARE(countOpenFdsMatching(historyLog), 0);

        const std::vector<AffinityTrackTarget> library = {
            {"/music/a.flac", fileA, canonA, canonA, "song-a"},
            {"/music/nolearn.flac", fileNoLearn, canonA, canonA, "song-a"},
            {"/music/imported.flac", {}, recImported, recImported, "song-imp"},
            {"/music/forgot.flac", {}, recForgotten, recForgotten, "song-fgt"},
        };
        const std::unordered_set<std::string> noLearn = {"/music/nolearn.flac"};

        const auto affAt = [](const auto &m, const std::string &k) {
            const auto it = m.find(k);
            return it != m.end() ? it->second : TrackScorer::Affinity{};
        };

        const auto aff = compiled.snapshot->resolveForLibrary(library, noLearn);
        NT_VERIFY(!aff.contains("/music/nolearn.flac"));

        // Song A: 2 post-cutoff plays (1 finished, 1 early skip), 1 imported listen via recAlias, max baseline 11.
        const auto aAff = affAt(aff, "/music/a.flac");
        NT_COMPARE(aAff.playEvents, 2);
        NT_COMPARE(aAff.finished, 1);
        NT_COMPARE(aAff.skipped, 1);
        NT_COMPARE(aAff.listenCount, 1);
        NT_COMPARE(aAff.baselineMax, 11);
        NT_COMPARE(aAff.lastPlayedAtSecs, std::int64_t{1700002000});

        // Imported-only track: lastPlayedAtSecs MUST be populated from history_listen so Rediscovery works!
        const auto impAff = affAt(aff, "/music/imported.flac");
        NT_COMPARE(impAff.playEvents, 0);
        NT_COMPARE(impAff.listenCount, 1);
        NT_COMPARE(impAff.lastPlayedAtSecs, oldImportedAt);
        TrackScorer::Candidate impCand;
        impCand.path = "/music/imported.flac";
        impCand.effectiveRating0To100 = 80;
        impCand.hasUserRating = true;
        NT_VERIFY(RadioMix::isRediscoveryCandidate(impCand, impAff, oldImportedAt + 200 * 86400, 180));

        // Forgotten track: pre-cutoff play & pre-cutoff imported listen dropped; post-cutoff imported listen survives!
        const auto fgtAff = affAt(aff, "/music/forgot.flac");
        NT_COMPARE(fgtAff.playEvents, 0);
        NT_COMPARE(fgtAff.listenCount, 1);
        NT_COMPARE(fgtAff.lastPlayedAtSecs, std::int64_t{1700005000});

        // Warm open: hits cached/mapped history-affinity.idx with ZERO history.sqlite FDs opened!
        HistoryAffinityRegistry::invalidate(historyAffinityProjectionPath(historyPath));
        const auto warm = openOrCompileHistoryAffinity(historyPath, *core, &pathToFile);
        NT_VERIFY(warm.ok && warm.snapshot != nullptr);
        NT_COMPARE(warm.stamp, compiled.stamp);
        NT_COMPARE(countOpenFdsMatching(historyLog), 0);

        // Live HistoryAffinityDelta overlay: records a live play + live forget.
        HistoryAffinityDelta delta;
        delta.recordPlay("/music/imported.flac", "", recImported, 1700009999, true, false);
        const auto withDelta = warm.snapshot->resolveForLibrary(library, noLearn, &delta);
        NT_COMPARE(affAt(withDelta, "/music/imported.flac").playEvents, 1);
        NT_COMPARE(affAt(withDelta, "/music/imported.flac").finished, 1);
        NT_COMPARE(affAt(withDelta, "/music/imported.flac").lastPlayedAtSecs, std::int64_t{1700009999});

        // Direct CatalogueSnapshot zero-materialization resolver parity (resolveForCatalogue).
        {
            CatalogueBuildInput catIn;
            catIn.catalogueRevision = 1;
            const auto addTrack = [&](const std::string &path, const std::string &fid, const std::string &rec, const std::string &canon) {
                CatalogueBuildTrack bt;
                bt.record.path = path;
                bt.record.filename = std::filesystem::path(path).filename().string();
                bt.record.localFile = LocalFileIdentity{fid, 1, {}, false};
                LocalCatalogueIdentity lc;
                lc.observedRecording = rec;
                lc.recording = rec;
                lc.canonicalRecording = canon;
                bt.record.localCatalogue = std::move(lc);
                bt.supportedAudio = true;
                bt.hasRadioSummary = true;
                catIn.tracks.push_back(std::move(bt));
            };
            addTrack("/music/a.flac", fileA, canonA, canonA);
            addTrack("/music/nolearn.flac", fileNoLearn, canonA, canonA);
            addTrack("/music/imported.flac", mintId("file"), recImported, recImported);
            addTrack("/music/forgot.flac", mintId("file"), recForgotten, recForgotten);
            const std::string catPath = temp.filePathString("test-cat.idx");
            NT_VERIFY(writeCatalogueProjection(catPath, "cat-stamp-1", catIn));
            const auto catSnap = CatalogueSnapshot::open(catPath, "cat-stamp-1");
            NT_VERIFY(catSnap != nullptr);
            const std::unordered_map<std::string, std::string> songKeys{
                {"/music/a.flac", "song-a"},
                {"/music/nolearn.flac", "song-a"},
                {"/music/imported.flac", "song-imp"},
                {"/music/forgot.flac", "song-fgt"},
            };
            const auto aliases = core->allRecordingAliases();
            NT_VERIFY(aliases.has_value());
            const auto catAff = warm.snapshot->resolveForCatalogue(*catSnap, songKeys, noLearn, &*aliases, &delta);
            NT_VERIFY(!catAff.contains("/music/nolearn.flac"));
            NT_COMPARE(affAt(catAff, "/music/a.flac").playEvents, aAff.playEvents);
            NT_COMPARE(affAt(catAff, "/music/a.flac").listenCount, aAff.listenCount);
            NT_COMPARE(affAt(catAff, "/music/a.flac").baselineMax, aAff.baselineMax);
            NT_COMPARE(affAt(catAff, "/music/a.flac").lastPlayedAtSecs, aAff.lastPlayedAtSecs);
            NT_COMPARE(affAt(catAff, "/music/imported.flac").playEvents, 1);
            NT_COMPARE(affAt(catAff, "/music/imported.flac").listenCount, 1);
            NT_COMPARE(affAt(catAff, "/music/imported.flac").lastPlayedAtSecs, std::int64_t{1700009999});
            NT_COMPARE(affAt(catAff, "/music/forgot.flac").listenCount, 1);

            // Live forget cutoff must scrub pre-existing snapshot rows in resolveForCatalogue
            // (matching resolveForLibrary) for both path-scoped and recording-scoped cutoffs.
            HistoryAffinityDelta pathForgetDelta;
            const std::vector<std::string> forgetPath{"/music/a.flac"};
            pathForgetDelta.recordForget(forgetPath, {}, aAff.lastPlayedAtSecs + 10, /*includeImported=*/true);
            const auto catPathForgot = warm.snapshot->resolveForCatalogue(
                *catSnap, songKeys, noLearn, &*aliases, &pathForgetDelta);
            const auto libPathForgot = warm.snapshot->resolveForLibrary(library, noLearn, &pathForgetDelta);
            NT_COMPARE(affAt(catPathForgot, "/music/a.flac").playEvents, 0);
            NT_COMPARE(affAt(catPathForgot, "/music/a.flac").finished, 0);
            NT_COMPARE(affAt(catPathForgot, "/music/a.flac").skipped, 0);
            NT_COMPARE(affAt(catPathForgot, "/music/a.flac").listenCount, 0);
            NT_COMPARE(affAt(catPathForgot, "/music/a.flac").lastPlayedAtSecs, std::int64_t{0});
            NT_COMPARE(affAt(catPathForgot, "/music/a.flac").baselineMax,
                       affAt(libPathForgot, "/music/a.flac").baselineMax);

            HistoryAffinityDelta recForgetDelta;
            const std::vector<std::string> forgetRec{canonA};
            recForgetDelta.recordForget({}, forgetRec, aAff.lastPlayedAtSecs + 10, /*includeImported=*/true);
            const auto catRecForgot = warm.snapshot->resolveForCatalogue(
                *catSnap, songKeys, noLearn, &*aliases, &recForgetDelta);
            NT_COMPARE(affAt(catRecForgot, "/music/a.flac").playEvents, 0);
            NT_COMPARE(affAt(catRecForgot, "/music/a.flac").listenCount, 0);
            NT_COMPARE(affAt(catRecForgot, "/music/a.flac").lastPlayedAtSecs, std::int64_t{0});
        }

        // Fallback mode (mmap disabled): exact same resolved affinities.
        const auto fallbackCompiled = compileHistoryAffinityProjection(
            historyPath, *core, &pathToFile, {}, /*writeProjectionFile=*/false);
        NT_VERIFY(fallbackCompiled.ok && fallbackCompiled.fallback != nullptr);
        const auto fbAff = resolveHistoryAffinityFallback(*fallbackCompiled.fallback, library, noLearn);
        NT_COMPARE(affAt(fbAff, "/music/a.flac").playEvents, aAff.playEvents);
        NT_COMPARE(affAt(fbAff, "/music/a.flac").listenCount, aAff.listenCount);
        NT_COMPARE(affAt(fbAff, "/music/a.flac").baselineMax, aAff.baselineMax);
        NT_COMPARE(affAt(fbAff, "/music/imported.flac").lastPlayedAtSecs, oldImportedAt);
        NT_COMPARE(affAt(fbAff, "/music/forgot.flac").listenCount, 1);

        // A replaced file has a new file ID, and a renamed one a new path. Both
        // modes must keep counting the old plays through the recording.
        NT_VERIFY(submitRuntime(coord, "play-event/1", Json{
            {"track", Json{{"path", "/music/imported-old-name.flac"}, {"recording", recImported}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", std::int64_t{1700006000}},
            {"played_ms", std::int64_t{180000}},
            {"duration_ms", std::int64_t{180000}},
        }));
        const std::vector<AffinityTrackTarget> replaced = {
            {"/music/a-new.flac", mintId("file"), canonA, canonA, "song-a"},
            {"/music/imported.flac", {}, recImported, recImported, "song-imp"},
        };
        const auto replacedMapped = openOrCompileHistoryAffinity(historyPath, *core, &pathToFile);
        NT_VERIFY(replacedMapped.ok && replacedMapped.snapshot != nullptr);
        const auto replacedFallback = compileHistoryAffinityProjection(
            historyPath, *core, &pathToFile, {}, /*writeProjectionFile=*/false);
        NT_VERIFY(replacedFallback.ok && replacedFallback.fallback != nullptr);
        const auto mappedAff = replacedMapped.snapshot->resolveForLibrary(replaced, {});
        const auto unmappedAff = resolveHistoryAffinityFallback(*replacedFallback.fallback, replaced, {});
        NT_COMPARE(affAt(mappedAff, "/music/a-new.flac").playEvents, 3);
        NT_COMPARE(affAt(unmappedAff, "/music/a-new.flac").playEvents, 3);
        NT_COMPARE(affAt(unmappedAff, "/music/a-new.flac").skipped, affAt(mappedAff, "/music/a-new.flac").skipped);
        NT_COMPARE(affAt(mappedAff, "/music/imported.flac").playEvents, 1);
        NT_COMPARE(affAt(unmappedAff, "/music/imported.flac").playEvents, 1);
        NT_COMPARE(affAt(unmappedAff, "/music/imported.flac").lastPlayedAtSecs, std::int64_t{1700006000});

        // Adding a new SameAs alias in Core MUST invalidate the history-affinity stamp immediately.
        const std::string recOther = mintId("recording");
        {
            AdmitCatalogue admit;
            admit.origin = coreInstall->writerOrigin;
            admit.records.push_back(makeItem(md::RecordKind::Recording, Json{{"id", recOther}, {"title", "Alias"}}));
            admit.records.push_back(makeItem(md::RecordKind::Link, Json{
                {"id", mintId("link")},
                {"from", std::min(recOther, recImported)},
                {"to", std::max(recOther, recImported)},
                {"relation", "same-as"},
                {"state", "accepted"},
                {"supersedes", Json::array()},
                {"origin", coreInstall->writerOrigin},
                {"at", std::int64_t{1700010000000}},
            }));
            NT_VERIFY(submitCore(coord, CoreCommand{mintId("cmd"), std::move(admit), {}}));
        }
        auto coreAfter = CoreStore::open(historyPath.corePath());
        NT_VERIFY(coreAfter.has_value());
        const std::string newStamp = buildHistoryAffinityStamp(historyPath, *coreAfter);
        NT_VERIFY(!newStamp.empty() && newStamp != replacedMapped.stamp);
    }
};

NT_MAIN(TestHistoryAffinityProjection)
