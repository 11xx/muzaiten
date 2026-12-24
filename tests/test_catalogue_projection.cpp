#include "app/AppPaths.h"
#include "db/Database.h"
#include "native/Utf8.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "projections/CatalogueCompiler.h"
#include "projections/CatalogueSnapshot.h"
#include "search/Exclusion.h"
#include "search/NarrowingCache.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace muzaiten::projections;
using namespace Search;

namespace {

CatalogueBuildTrack makeTrack(const std::string &path,
                              const std::string &title,
                              const std::string &artist,
                              const std::string &albumArtist,
                              const std::string &album,
                              const std::string &date,
                              const std::string &codec,
                              int rating,
                              std::int64_t durationMs,
                              int sampleRate,
                              int bitrate,
                              int channels,
                              const std::string &titleSort = {},
                              const std::string &artistSort = {},
                              const std::string &recId = {},
                              const std::string &canonRecId = {},
                              const std::string &obsRecId = {},
                              TrackSource source = TrackSource::Local)
{
    CatalogueBuildTrack t;
    auto &r = t.record;
    r.path = path;
    const auto slash = path.rfind('/');
    r.filename = slash != std::string::npos ? path.substr(slash + 1) : path;
    r.title = title;
    r.artistName = artist;
    r.albumArtistName = albumArtist;
    r.albumTitle = album;
    r.date = date;
    r.codec = codec;
    r.rating0To100 = rating;
    r.durationMs = durationMs;
    r.sampleRateHz = sampleRate;
    r.bitrateKbps = bitrate;
    r.channels = channels;
    r.bitDepth = 16;
    r.trackNumber = 1;
    r.discNumber = 1;
    r.fileMtime = 1700000000;
    r.fileSize = 12345678;
    r.titleSort = titleSort;
    r.artistSort = artistSort;
    r.source = source;
    if (source == TrackSource::Local) {
        LocalFileIdentity lf;
        lf.id = "file_" + std::to_string(xxh64(path));
        lf.placementVersion = 3;
        lf.observed = {{r.fileSize, r.fileMtime, 42000}, 99, 8888, 1700000001, 555};
        r.localFile = lf;

        LocalCatalogueIdentity lc;
        lc.artistKey = "core-artist/a1";
        lc.albumKey = "core-obs-album/alb1";
        lc.albumArtists = {"artist_01", "artist_02"};
        lc.release = "release_01";
        lc.slot = "track_01";
        lc.recording = recId;
        lc.canonicalRecording = canonRecId.empty() ? recId : canonRecId;
        lc.observedRecording = obsRecId.empty() ? recId : obsRecId;
        lc.sourceLinks = {"link_s1"};
        lc.playLinks = {"link_p1"};
        r.localCatalogue = lc;
    }
    foldRecordFields(r);
    t.originalDate = date;
    t.fileRating = rating;
    t.hasUserRating = rating >= 0;
    t.hasRadioSummary = true;
    t.foldedGenres = {"jazz", "modal jazz"};
    t.mediaTags = {"CD"};
    t.mbRecordingId = "mb-rec-1";
    t.mbReleaseGroupId = "mb-rg-1";
    t.supportedAudio = true;
    return t;
}

} // namespace

class TestCatalogueProjection final {
public:
    NT_SUITE(TestCatalogueProjection)
        NT_CASE(searchIndexMappedBitForBitParity)
        NT_CASE(ratingOverridesAtomicRewriteAndDelta)
        NT_CASE(staleStampFallbackAndConcurrentSwap)
        NT_CASE(syntheticScale50kBenchmark)
        NT_CASE(canonicalRadioFlagsPropagateWhileObservedStaysPerFile)
        NT_CASE(rejectsCorruptFolderAndOffsetSections)
    NT_END_SUITE()

    void searchIndexMappedBitForBitParity()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string idxPath = dir.filePathString("catalogue.idx");

        CatalogueBuildInput input;
        input.searchCacheFormatVersion = IndexCache::kFormatVersion;
        input.foldVersion = Fold::cacheSignature();
        input.schemaVersion = 1;
        input.catalogueRevision = 42;
        input.coreGeneration = "gen_test";
        input.coreWriterOrigin = "origin_test";
        input.coreScopeDigest = std::string(64, 'a');
        input.mpdRevision = "mpd1";
        input.hasBrowseSection = true;

        input.tracks.push_back(makeTrack(
            "/music/Jazz/Miles Davis/Kind of Blue/01 So What.flac",
            "So What", "Miles Davis", "Miles Davis",
            "Kind of Blue", "1959", "flac",
            100, 562000, 96000, 2800, 2, {}, {},
            "recording_miles_1", "recording_miles_canon", "recording_miles_obs"));
        input.tracks.push_back(makeTrack(
            "/music/Japanese/宇多田ヒカル/First Love/02 自動ドア.oga",
            "東京の夜の音楽", "宇多田ヒカル", "宇多田ヒカル",
            "First Love", "1999-03-10", "vorbis",
            80, 257000, 44100, 320, 2, "tokyo no yoru", "utada hikaru",
            "recording_jp_1"));
        input.tracks.push_back(makeTrack(
            "/music/Korean/악단광칠/01 영정거리.mp3",
            "악단광칠 노래", "악단광칠", "악단광칠",
            "인생꽃같네", "2020", "mp3",
            60, 210000, 44100, 320, 2, {}, {}, "recording_kr_1"));
        input.tracks.push_back(makeTrack(
            "/music/German/Straße Café/03 Über Alles.flac",
            "Straße & Café", "Sigur Rós", "Sigur Rós",
            "Ágætis byrjun", "1999", "flac",
            -1, 400000, 48000, 950, 2, {}, {}, "recording_de_1"));
        input.tracks.push_back(makeTrack(
            "/music/Chinese/长发重来还乐/01 track.m4a",
            "长发重来还乐", "Various Artists", "Various Artists",
            "Compilation", "2015", "alac",
            40, 180000, 44100, 850, 2, {}, {}, {}, {}, {}, TrackSource::Mpd));

        // Add Browse section entries for Artists / Albums round-trip verification.
        CatalogueBuildBrowseAlbum alb;
        alb.key = "core-obs-album/alb1";
        alb.display.browseId = alb.key;
        alb.display.title = "Kind of Blue";
        alb.display.albumArtistName = "Miles Davis";
        alb.display.date = "1959";
        alb.display.trackCount = 1;
        alb.artistKey = "core-artist/a1";
        alb.commonAlbumArtists = {"artist_01"};
        alb.sources.push_back({"/music/Jazz/Miles Davis/Kind of Blue/01 So What.flac",
                               "file_1", "slot_1", "So What",
                               std::vector<std::uint8_t>{'r', 'a', 'w', '-', 'e', 'v'}, 3, 1, 1});
        input.browseAlbums.push_back(std::move(alb));

        CatalogueBuildBrowseArtist art;
        art.key = "core-artist/a1";
        art.display.browseId = art.key;
        art.display.name = "Miles Davis";
        art.display.albumCount = 1;
        art.albumKeys = {"core-obs-album/alb1"};
        input.browseArtists.push_back(std::move(art));

        std::vector<SearchRecord> heapRecords;
        heapRecords.reserve(input.tracks.size());
        for (const auto &t : input.tracks) {
            heapRecords.push_back(t.record);
        }

        std::string err;
        NT_VERIFY2(writeCatalogueProjection(idxPath, "stamp-v1", input, {}, &err), err);

        auto snap = CatalogueSnapshot::open(idxPath, "stamp-v1");
        NT_VERIFY(snap != nullptr);
        NT_COMPARE(snap->trackCount(), input.tracks.size());
        NT_VERIFY(snap->hasBrowseSection());
        NT_COMPARE(snap->browseArtists().size(), std::size_t{1});
        NT_COMPARE(snap->browseAlbums().size(), std::size_t{1});
        const auto foundArt = snap->findBrowseArtist("core-artist/a1");
        NT_VERIFY(foundArt.has_value());
        NT_COMPARE(snap->materializeBrowseArtist(*foundArt).name, std::string("Miles Davis"));
        const auto foundAlb = snap->findBrowseAlbum("core-obs-album/alb1");
        NT_VERIFY(foundAlb.has_value());
        NT_COMPARE(snap->materializeBrowseAlbum(*foundAlb).title, std::string("Kind of Blue"));

        // Verify lossless SearchRecord materialization including witness & LocalCatalogueIdentity.
        for (std::size_t i = 0; i < input.tracks.size(); ++i) {
            const SearchRecord mat = snap->materializeSearchRecord(static_cast<std::uint32_t>(i));
            const SearchRecord &exp = heapRecords[i];
            NT_COMPARE(mat.path, exp.path);
            NT_COMPARE(mat.title, exp.title);
            NT_COMPARE(mat.artistName, exp.artistName);
            NT_COMPARE(mat.albumArtistName, exp.albumArtistName);
            NT_COMPARE(mat.albumTitle, exp.albumTitle);
            NT_COMPARE(mat.normTitle, exp.normTitle);
            NT_COMPARE(mat.normPath, exp.normPath);
            NT_COMPARE(mat.codec, exp.codec);
            NT_COMPARE(mat.rating0To100, exp.rating0To100);
            NT_COMPARE(mat.source, exp.source);
            NT_VERIFY(mat.localFile == exp.localFile);
            NT_VERIFY(mat.localCatalogue == exp.localCatalogue);
            if (exp.localCatalogue && !exp.localCatalogue->slot.empty()) {
                const Track playing = snap->materializeRadioTrack(static_cast<std::uint32_t>(i));
                NT_VERIFY(playing.localCatalogue.has_value());
                NT_COMPARE(playing.localCatalogue->albumKey, exp.localCatalogue->albumKey);
                NT_COMPARE(playing.localCatalogue->release, exp.localCatalogue->release);
                NT_COMPARE(playing.localCatalogue->slot, exp.localCatalogue->slot);
            }
        }

        SearchIndex heapIndex;
        heapIndex.build(heapRecords);
        SearchIndex mappedIndex;
        mappedIndex.attachMapped(snap);
        NT_VERIFY(mappedIndex.isMapped());
        NT_COMPARE(mappedIndex.size(), heapIndex.size());

        const std::vector<std::string> queries = {
            "miles",
            "so what",
            "utada",
            "tokyo",
            "akdangwangchil",
            "strasse cafe",
            "sigur ros",
            "ext:oga",
            "codec:vorbis",
            "codec:alac",
            "year:=1999",
            "year:>=2015",
            "rating:>=80",
            "duration:>300s",
            "sr:>=96000",
            "br:>900",
            "ch:=2",
            "path:jazz",
            "file:so",
            "^so what$",
            "'what'",
            "miles | utada",
            "flac !miles",
            "a",
        };

        const ExclusionSet noExcludes;
        const ExclusionSet pathExcludes = compileExcludes({{"*japanese*", ExcludeScope::Path}});
        const ExclusionSet anyExcludes = compileExcludes({{"*miles*", ExcludeScope::AnyField}});

        for (const std::string &qStr : queries) {
            const SearchQuery q = SearchQuery::parse(qStr);
            for (const bool fuzzy : {false, true}) {
                for (const ExclusionSet *ex : {&noExcludes, &pathExcludes, &anyExcludes}) {
                    int heapTotal = 0;
                    int heapHidden = 0;
                    std::vector<int> heapIdx;
                    const auto heapRes = heapIndex.match(q, fuzzy, *ex, &heapTotal, &heapIdx, nullptr, {}, &heapHidden);

                    int mapTotal = 0;
                    int mapHidden = 0;
                    std::vector<int> mapIdx;
                    const auto mapRes = mappedIndex.match(q, fuzzy, *ex, &mapTotal, &mapIdx, nullptr, {}, &mapHidden);

                    NT_COMPARE(mapTotal, heapTotal);
                    NT_COMPARE(mapHidden, heapHidden);
                    NT_COMPARE(mapIdx, heapIdx);
                    NT_COMPARE(mapRes.size(), heapRes.size());
                    for (std::size_t k = 0; k < heapRes.size(); ++k) {
                        NT_COMPARE(mapRes[k].index, heapRes[k].index);
                        NT_COMPARE(mapRes[k].score, heapRes[k].score);
                        NT_COMPARE(mapRes[k].rec.path, heapRes[k].rec.path);
                    }
                }
            }
        }

        // Verify NarrowingCache works seamlessly over mapped SearchIndex.
        NarrowingCache heapNarrow;
        NarrowingCache mapNarrow;
        int ht = 0;
        int mt = 0;
        const auto hr1 = heapNarrow.run(heapIndex, SearchQuery::parse("mi"), true, noExcludes, 1, &ht);
        const auto mr1 = mapNarrow.run(mappedIndex, SearchQuery::parse("mi"), true, noExcludes, 1, &mt);
        NT_COMPARE(mt, ht);
        NT_COMPARE(mr1.size(), hr1.size());
        const auto hr2 = heapNarrow.run(heapIndex, SearchQuery::parse("miles"), true, noExcludes, 1, &ht);
        const auto mr2 = mapNarrow.run(mappedIndex, SearchQuery::parse("miles"), true, noExcludes, 1, &mt);
        NT_COMPARE(mt, ht);
        NT_COMPARE(mr2.size(), hr2.size());
        NT_COMPARE(mr2.front().rec.path, hr2.front().rec.path);
    }

    void ratingOverridesAtomicRewriteAndDelta()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string idxPath = dir.filePathString("catalogue.idx");

        CatalogueBuildInput input;
        input.catalogueRevision = 7;
        input.tracks.push_back(makeTrack(
            "/music/a.flac", "Alpha", "Art",
            "Art", "Alb", "2020", "flac",
            40, 120000, 44100, 900, 2, {}, {},
            "recording_a", "recording_canon_a", "recording_obs_a"));

        NT_VERIFY(writeCatalogueProjection(idxPath, "stamp-r1", input));
        auto snap = CatalogueSnapshot::open(idxPath, "stamp-r1");
        NT_VERIFY(snap != nullptr);

        SearchIndex idx;
        idx.attachMapped(snap);
        // Update by canonical recording alias (not path!).
        NT_VERIFY(idx.updateTrackRating({}, 80, "recording_canon_a"));
        NT_VERIFY(!idx.updateTrackRating({}, 80, "recording_canon_a")); // no-op second time

        int total = 0;
        const auto res = idx.match(SearchQuery::parse("rating:=80"), false, {}, &total);
        NT_COMPARE(total, 1);
        NT_COMPARE(res.front().rec.rating0To100, 80);

        // Atomic rewrite preserves stamp & updates rating on disk without re-folding.
        NT_VERIFY(snap->writeUpdatedRatings(idxPath, idx.mappedRatingOverrides()));
        auto reopened = CatalogueSnapshot::open(idxPath, "stamp-r1");
        NT_VERIFY(reopened != nullptr);
        NT_COMPARE(reopened->tracks()[0].effectiveRating, 80);
        NT_VERIFY((reopened->tracks()[0].flags & TrackFlagHasUserRating) != 0);

        // Verify CatalogueDelta live overlay on materializeTrack + flags.
        CatalogueDelta delta;
        NT_VERIFY(delta.isEmpty());
        delta.setRatingByRecording("recording_canon_a", 100, true);
        delta.setFlagBySubject("recording_obs_a", true, std::nullopt, std::nullopt);
        NT_VERIFY(!delta.isEmpty());
        const Track tr = reopened->materializeTrack(0, &delta);
        NT_COMPARE(tr.effectiveRating0To100, 100);
        NT_VERIFY(tr.hasUserRating);
        const auto fl = delta.flagsFor("", "recording_a", "recording_canon_a", "recording_obs_a");
        NT_COMPARE(fl.neverRadio, std::optional<bool>(true));
        NT_COMPARE(fl.noLearn, std::optional<bool>(std::nullopt));
    }

    void staleStampFallbackAndConcurrentSwap()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string idxPath = dir.filePathString("catalogue.idx");

        CatalogueBuildInput input;
        input.catalogueRevision = 1;
        input.tracks.push_back(makeTrack(
            "/music/one.flac", "One", "A",
            "A", "Alb", "2021", "flac",
            60, 100000, 44100, 900, 2));
        NT_VERIFY(writeCatalogueProjection(idxPath, "stamp-1", input));

        OpenFailure failure = OpenFailure::None;
        NT_VERIFY(!CatalogueSnapshot::open(idxPath, "stamp-2", {}, &failure));
        NT_COMPARE(failure, OpenFailure::StampMismatch);

        OpenOptions rejectFs;
        rejectFs.forceRejectFilesystem = true;
        NT_VERIFY(!CatalogueSnapshot::open(idxPath, "stamp-1", rejectFs, &failure));
        NT_COMPARE(failure, OpenFailure::NonLocalFilesystem);

        // Concurrent atomic swap while reader continuously reads old snapshot (zero SIGBUS).
        auto held = CatalogueSnapshot::open(idxPath, "stamp-1");
        NT_VERIFY(held != nullptr);
        std::atomic<bool> stop{false};
        std::atomic<bool> readerMismatch{false};
        std::thread reader([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (held->tracks()[0].effectiveRating != 60
                    || held->string(held->tracks()[0].title) != std::string_view("One")) {
                    readerMismatch.store(true, std::memory_order_relaxed);
                    break;
                }
            }
        });
        for (int iter = 2; iter <= 12; ++iter) {
            input.tracks[0].record.rating0To100 = iter * 5;
            NT_VERIFY(writeCatalogueProjection(idxPath, "stamp-" + std::to_string(iter), input));
        }
        stop.store(true, std::memory_order_relaxed);
        reader.join();
        NT_VERIFY(!readerMismatch.load());

        auto latest = CatalogueSnapshot::open(idxPath, "stamp-12");
        NT_VERIFY(latest != nullptr);
        NT_COMPARE(latest->tracks()[0].effectiveRating, 60);
    }

    void syntheticScale50kBenchmark()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string idxPath = dir.filePathString("catalogue-50k.idx");

        constexpr int kCount = 50000;
        CatalogueBuildInput input;
        input.catalogueRevision = 100;
        input.tracks.reserve(kCount);
        for (int i = 0; i < kCount; ++i) {
            const std::string artist = "Artist " + std::to_string(i / 50);
            const std::string album = "Album " + std::to_string(i / 12);
            const std::string title = (i == 37123)
                ? std::string("Quantum Midnight Resonance")
                : ("Track Number " + std::to_string(i));
            const std::string path = "/library/" + artist + "/" + album + "/" + std::to_string(i) + ".flac";
            CatalogueBuildTrack t;
            t.record.path = path;
            t.record.filename = std::to_string(i) + ".flac";
            t.record.title = title;
            t.record.artistName = artist;
            t.record.albumArtistName = artist;
            t.record.albumTitle = album;
            t.record.date = "2020";
            t.record.codec = "flac";
            t.record.rating0To100 = (i % 5) * 20;
            t.record.durationMs = 200000;
            // Fast pre-folded ASCII norms for synthetic scale benchmark.
            t.record.normTitle = muzaiten::native::toLowerAscii(title);
            t.record.normArtist = muzaiten::native::toLowerAscii(artist);
            t.record.normAlbumArtist = t.record.normArtist;
            t.record.normAlbum = muzaiten::native::toLowerAscii(album);
            t.record.normFilename = t.record.filename;
            t.record.normPath = muzaiten::native::toLowerAscii(path);
            t.fileRating = t.record.rating0To100;
            t.supportedAudio = true;
            input.tracks.push_back(std::move(t));
        }

        auto t0 = std::chrono::steady_clock::now();
        std::string err;
        NT_VERIFY2(writeCatalogueProjection(idxPath, "bench-50k", input, {}, &err), err);
        const auto writeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();

        t0 = std::chrono::steady_clock::now();
        auto snap = CatalogueSnapshot::open(idxPath, "bench-50k");
        const auto openUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count();
        NT_VERIFY(snap != nullptr);
        NT_COMPARE(snap->trackCount(), static_cast<std::size_t>(kCount));

        SearchIndex idx;
        idx.attachMapped(snap);

        t0 = std::chrono::steady_clock::now();
        int totalExact = 0;
        const auto resExact = idx.match(SearchQuery::parse("quantum midnight"), false, {}, &totalExact);
        const auto exactMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        NT_COMPARE(totalExact, 1);
        NT_COMPARE(resExact.front().index, 37123);

        t0 = std::chrono::steady_clock::now();
        int totalFuzzy = 0;
        const auto resFuzzy = idx.match(SearchQuery::parse("qntmmdnght"), true, {}, &totalFuzzy);
        const auto fuzzyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        NT_COMPARE(totalFuzzy, 1);
        NT_COMPARE(resFuzzy.front().index, 37123);

        std::fprintf(stderr,
            "50K catalogue.idx: %zu MiB, write=%lld ms, open=%lld us, exact=%lld ms, fuzzy=%lld ms\n",
            snap->totalBytes() / (1024 * 1024),
            static_cast<long long>(writeMs),
            static_cast<long long>(openUs),
            static_cast<long long>(exactMs),
            static_cast<long long>(fuzzyMs));
        NT_VERIFY2(openUs < 50000, "Warm mmap open should be well under 50 ms");
    }

    void canonicalRadioFlagsPropagateWhileObservedStaysPerFile()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string idxPath = dir.filePathString("canon-flags.idx");

        CatalogueBuildInput input;
        input.catalogueRevision = 7;

        CatalogueBuildTrack t1 = makeTrack(
            "/music/a.flac", "Song A", "Artist",
            "Artist", "Album", "2020",
            "flac", 80, 200000, 44100, 900, 2, {}, {},
            "recording_a", "recording_canon", "recording_a");
        t1.neverRadio = true;
        t1.observedNeverRadio = true;

        // SameAs peer: canonical flag is true, observed flag stays false.
        CatalogueBuildTrack t2 = makeTrack(
            "/music/b.flac", "Song A (Remaster)", "Artist",
            "Artist", "Album Deluxe", "2024",
            "flac", 80, 200000, 44100, 900, 2, {}, {},
            "recording_b", "recording_canon", "recording_b");
        t2.neverRadio = true;
        t2.observedNeverRadio = false;
        t2.noLearn = true;
        t2.observedNoLearn = true;

        input.tracks.push_back(std::move(t1));
        input.tracks.push_back(std::move(t2));

        std::string err;
        NT_VERIFY2(writeCatalogueProjection(idxPath, "canon-flags-1", input, {}, &err), err);
        auto snap = CatalogueSnapshot::open(idxPath, "canon-flags-1");
        NT_VERIFY(snap != nullptr);

        const auto idxA = snap->findFirstTrackByPath("/music/a.flac");
        const auto idxB = snap->findFirstTrackByPath("/music/b.flac");
        NT_VERIFY(idxA.has_value() && idxB.has_value());

        bool obsNever = false;
        bool obsNoLearn = false;
        bool pin = false;
        bool canonNever = false;
        bool canonNoLearn = false;
        snap->resolveRadioFlags(*idxB, nullptr, obsNever, obsNoLearn, pin);
        snap->resolveCanonicalRadioFlags(*idxB, nullptr, canonNever, canonNoLearn, pin);
        NT_VERIFY(!obsNever);
        NT_VERIFY(obsNoLearn);
        NT_VERIFY(canonNever);
        NT_VERIFY(canonNoLearn);

        snap->resolveRadioFlags(*idxA, nullptr, obsNever, obsNoLearn, pin);
        snap->resolveCanonicalRadioFlags(*idxA, nullptr, canonNever, canonNoLearn, pin);
        NT_VERIFY(obsNever);
        NT_VERIFY(!obsNoLearn);
        NT_VERIFY(canonNever);
        NT_VERIFY(!canonNoLearn);

        // Canonical OR union semantics in CatalogueDelta::Snapshot::flagsFor:
        // clearing observed neverRadio must not mask canonical neverRadio = true.
        CatalogueDelta delta;
        delta.setFlagBySubject("recording_b", false, std::nullopt, std::nullopt);
        delta.setFlagBySubject("recording_canon", true, std::nullopt, std::nullopt);
        const auto merged = delta.flagsFor("", "recording_b", "recording_canon", "recording_b");
        NT_COMPARE(merged.neverRadio, std::optional<bool>(true));
    }

    void rejectsCorruptFolderAndOffsetSections()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const auto idxFilePath = dir.filePath("corrupt-cat.idx");
        const std::string idxPath = idxFilePath.string();

        CatalogueBuildInput input;
        input.catalogueRevision = 1;
        input.tracks.push_back(makeTrack(
            "/music/sub/one.flac", "One", "A",
            "A", "Alb", "2021", "flac",
            60, 100000, 44100, 900, 2));
        NT_VERIFY(writeCatalogueProjection(idxPath, "corrupt-stamp", input));
        auto baseline = CatalogueSnapshot::open(idxPath, "corrupt-stamp");
        NT_VERIFY(baseline != nullptr);
        NT_VERIFY(baseline->folderNodes().size() >= 2);

        // Corrupt folder[0].parent to create a self-cycle (parent == 0) in CatSecFolderNodes.
        auto bytesOpt = nt::readFileBytes(idxFilePath);
        NT_VERIFY(bytesOpt.has_value());
        auto bytes = std::move(*bytesOpt);
        const auto *origFolders = reinterpret_cast<const std::uint8_t *>(baseline->folderNodes().data());
        const std::size_t folderBytesLen = baseline->folderNodes().size_bytes();
        const auto pos = std::search(bytes.begin(), bytes.end(), origFolders, origFolders + folderBytesLen);
        NT_VERIFY(pos != bytes.end() && pos > bytes.begin());
        const auto offset = static_cast<std::size_t>(pos - bytes.begin());
        std::vector<PackedFolderNode> badFolders(baseline->folderNodes().begin(), baseline->folderNodes().end());
        badFolders[0].parent = 0; // invalid self-cycle
        std::memcpy(bytes.data() + offset, badFolders.data(), folderBytesLen);
        baseline.reset();
        NT_VERIFY(nt::writeFile(idxFilePath, std::span<const std::uint8_t>(bytes)));

        OpenFailure failure = OpenFailure::None;
        NT_VERIFY(CatalogueSnapshot::open(idxPath, "corrupt-stamp", {}, &failure) == nullptr);
        NT_COMPARE(failure, OpenFailure::CorruptSectionTable);
    }
};

NT_MAIN(TestCatalogueProjection)
