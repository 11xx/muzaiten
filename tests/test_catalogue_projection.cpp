#include "app/AppPaths.h"
#include "db/Database.h"
#include "projections/CatalogueCompiler.h"
#include "projections/CatalogueSnapshot.h"
#include "search/Exclusion.h"
#include "search/NarrowingCache.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <thread>
#include <vector>

using namespace muzaiten::projections;
using namespace Search;

namespace {

CatalogueBuildTrack makeTrack(const QString &path,
                              const QString &title,
                              const QString &artist,
                              const QString &albumArtist,
                              const QString &album,
                              const QString &date,
                              const QString &codec,
                              int rating,
                              qint64 durationMs,
                              int sampleRate,
                              int bitrate,
                              int channels,
                              const QString &titleSort = {},
                              const QString &artistSort = {},
                              const QString &recId = {},
                              const QString &canonRecId = {},
                              const QString &obsRecId = {},
                              TrackSource source = TrackSource::Local)
{
    CatalogueBuildTrack t;
    auto &r = t.record;
    r.path = path;
    const qsizetype slash = path.lastIndexOf(u'/');
    r.filename = slash >= 0 ? path.mid(slash + 1) : path;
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
        lf.id = QStringLiteral("file_") + QString::number(xxh64(path.toStdString()));
        lf.placementVersion = 3;
        lf.observed = {{r.fileSize, r.fileMtime, 42000}, 99, 8888, 1700000001, 555};
        r.localFile = lf;

        LocalCatalogueIdentity lc;
        lc.artistKey = QStringLiteral("core-artist/a1");
        lc.albumKey = QStringLiteral("core-obs-album/alb1");
        lc.albumArtists = {QStringLiteral("artist_01"), QStringLiteral("artist_02")};
        lc.release = QStringLiteral("release_01");
        lc.slot = QStringLiteral("track_01");
        lc.recording = recId;
        lc.canonicalRecording = canonRecId.isEmpty() ? recId : canonRecId;
        lc.observedRecording = obsRecId.isEmpty() ? recId : obsRecId;
        lc.sourceLinks = {QStringLiteral("link_s1")};
        lc.playLinks = {QStringLiteral("link_p1")};
        r.localCatalogue = lc;
    }
    foldRecordFields(r);
    t.originalDate = date;
    t.fileRating = rating;
    t.hasUserRating = rating >= 0;
    t.hasRadioSummary = true;
    t.foldedGenres = {QStringLiteral("jazz"), QStringLiteral("modal jazz")};
    t.mediaTags = {QStringLiteral("CD")};
    t.mbRecordingId = QStringLiteral("mb-rec-1");
    t.mbReleaseGroupId = QStringLiteral("mb-rg-1");
    t.supportedAudio = true;
    return t;
}

} // namespace

class TestCatalogueProjection : public QObject {
    Q_OBJECT

private slots:
    void searchIndexMappedBitForBitParity()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString idxPath = dir.filePath(QStringLiteral("catalogue.idx"));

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
            QStringLiteral("/music/Jazz/Miles Davis/Kind of Blue/01 So What.flac"),
            QStringLiteral("So What"), QStringLiteral("Miles Davis"), QStringLiteral("Miles Davis"),
            QStringLiteral("Kind of Blue"), QStringLiteral("1959"), QStringLiteral("flac"),
            100, 562000, 96000, 2800, 2, {}, {},
            QStringLiteral("recording_miles_1"), QStringLiteral("recording_miles_canon"), QStringLiteral("recording_miles_obs")));
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/Japanese/宇多田ヒカル/First Love/02 自動ドア.oga"),
            QStringLiteral("東京の夜の音楽"), QStringLiteral("宇多田ヒカル"), QStringLiteral("宇多田ヒカル"),
            QStringLiteral("First Love"), QStringLiteral("1999-03-10"), QStringLiteral("vorbis"),
            80, 257000, 44100, 320, 2, QStringLiteral("tokyo no yoru"), QStringLiteral("utada hikaru"),
            QStringLiteral("recording_jp_1")));
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/Korean/악단광칠/01 영정거리.mp3"),
            QStringLiteral("악단광칠 노래"), QStringLiteral("악단광칠"), QStringLiteral("악단광칠"),
            QStringLiteral("인생꽃같네"), QStringLiteral("2020"), QStringLiteral("mp3"),
            60, 210000, 44100, 320, 2, {}, {}, QStringLiteral("recording_kr_1")));
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/German/Straße Café/03 Über Alles.flac"),
            QStringLiteral("Straße & Café"), QStringLiteral("Sigur Rós"), QStringLiteral("Sigur Rós"),
            QStringLiteral("Ágætis byrjun"), QStringLiteral("1999"), QStringLiteral("flac"),
            -1, 400000, 48000, 950, 2, {}, {}, QStringLiteral("recording_de_1")));
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/Chinese/长发重来还乐/01 track.m4a"),
            QStringLiteral("长发重来还乐"), QStringLiteral("Various Artists"), QStringLiteral("Various Artists"),
            QStringLiteral("Compilation"), QStringLiteral("2015"), QStringLiteral("alac"),
            40, 180000, 44100, 850, 2, {}, {}, {}, {}, {}, TrackSource::Mpd));

        // Add Browse section entries for Artists / Albums round-trip verification.
        CatalogueBuildBrowseAlbum alb;
        alb.key = QStringLiteral("core-obs-album/alb1");
        alb.display.browseId = alb.key;
        alb.display.title = QStringLiteral("Kind of Blue");
        alb.display.albumArtistName = QStringLiteral("Miles Davis");
        alb.display.date = QStringLiteral("1959");
        alb.display.trackCount = 1;
        alb.artistKey = QStringLiteral("core-artist/a1");
        alb.commonAlbumArtists = {QStringLiteral("artist_01")};
        alb.sources.push_back({QStringLiteral("/music/Jazz/Miles Davis/Kind of Blue/01 So What.flac"),
                               "file_1", "slot_1", QStringLiteral("So What"), "raw-ev", 3, 1, 1});
        input.browseAlbums.push_back(std::move(alb));

        CatalogueBuildBrowseArtist art;
        art.key = QStringLiteral("core-artist/a1");
        art.display.browseId = art.key;
        art.display.name = QStringLiteral("Miles Davis");
        art.display.albumCount = 1;
        art.albumKeys = {QStringLiteral("core-obs-album/alb1")};
        input.browseArtists.push_back(std::move(art));

        QVector<SearchRecord> heapRecords;
        heapRecords.reserve(static_cast<qsizetype>(input.tracks.size()));
        for (const auto &t : input.tracks) heapRecords.push_back(t.record);

        QString err;
        QVERIFY2(writeCatalogueProjection(idxPath, "stamp-v1", input, {}, &err), qPrintable(err));

        auto snap = CatalogueSnapshot::open(idxPath, "stamp-v1");
        QVERIFY(snap != nullptr);
        QCOMPARE(snap->trackCount(), input.tracks.size());
        QVERIFY(snap->hasBrowseSection());
        QCOMPARE(snap->browseArtists().size(), std::size_t(1));
        QCOMPARE(snap->browseAlbums().size(), std::size_t(1));
        const auto foundArt = snap->findBrowseArtist("core-artist/a1");
        QVERIFY(foundArt.has_value());
        QCOMPARE(snap->materializeBrowseArtist(*foundArt).name, QStringLiteral("Miles Davis"));
        const auto foundAlb = snap->findBrowseAlbum("core-obs-album/alb1");
        QVERIFY(foundAlb.has_value());
        QCOMPARE(snap->materializeBrowseAlbum(*foundAlb).title, QStringLiteral("Kind of Blue"));

        // Verify lossless SearchRecord materialization including witness & LocalCatalogueIdentity.
        for (std::size_t i = 0; i < input.tracks.size(); ++i) {
            const SearchRecord mat = snap->materializeSearchRecord(static_cast<std::uint32_t>(i));
            const SearchRecord &exp = heapRecords[static_cast<qsizetype>(i)];
            QCOMPARE(mat.path, exp.path);
            QCOMPARE(mat.title, exp.title);
            QCOMPARE(mat.artistName, exp.artistName);
            QCOMPARE(mat.albumArtistName, exp.albumArtistName);
            QCOMPARE(mat.albumTitle, exp.albumTitle);
            QCOMPARE(mat.normTitle, exp.normTitle);
            QCOMPARE(mat.normPath, exp.normPath);
            QCOMPARE(mat.codec, exp.codec);
            QCOMPARE(mat.rating0To100, exp.rating0To100);
            QCOMPARE(mat.source, exp.source);
            QCOMPARE(mat.localFile, exp.localFile);
            QCOMPARE(mat.localCatalogue, exp.localCatalogue);
            if (exp.localCatalogue && !exp.localCatalogue->slot.isEmpty()) {
                const Track playing = snap->materializeRadioTrack(static_cast<std::uint32_t>(i));
                QVERIFY(playing.localCatalogue);
                QCOMPARE(playing.localCatalogue->albumKey, exp.localCatalogue->albumKey);
                QCOMPARE(playing.localCatalogue->release, exp.localCatalogue->release);
                QCOMPARE(playing.localCatalogue->slot, exp.localCatalogue->slot);
            }
        }

        SearchIndex heapIndex;
        heapIndex.build(heapRecords);
        SearchIndex mappedIndex;
        mappedIndex.attachMapped(snap);
        QVERIFY(mappedIndex.isMapped());
        QCOMPARE(mappedIndex.size(), heapIndex.size());

        const QStringList queries = {
            QStringLiteral("miles"),
            QStringLiteral("so what"),
            QStringLiteral("utada"),
            QStringLiteral("tokyo"),
            QStringLiteral("akdangwangchil"),
            QStringLiteral("strasse cafe"),
            QStringLiteral("sigur ros"),
            QStringLiteral("ext:oga"),
            QStringLiteral("codec:vorbis"),
            QStringLiteral("codec:alac"),
            QStringLiteral("year:=1999"),
            QStringLiteral("year:>=2015"),
            QStringLiteral("rating:>=80"),
            QStringLiteral("duration:>300s"),
            QStringLiteral("sr:>=96000"),
            QStringLiteral("br:>900"),
            QStringLiteral("ch:=2"),
            QStringLiteral("path:jazz"),
            QStringLiteral("file:so"),
            QStringLiteral("^so what$"),
            QStringLiteral("'what'"),
            QStringLiteral("miles | utada"),
            QStringLiteral("flac !miles"),
            QStringLiteral("a"),
        };

        const ExclusionSet noExcludes;
        const ExclusionSet pathExcludes = compileExcludes({{QStringLiteral("*japanese*"), ExcludeScope::Path}});
        const ExclusionSet anyExcludes = compileExcludes({{QStringLiteral("*miles*"), ExcludeScope::AnyField}});

        for (const QString &qStr : queries) {
            const SearchQuery q = SearchQuery::parse(qStr);
            for (const bool fuzzy : {false, true}) {
                for (const ExclusionSet *ex : {&noExcludes, &pathExcludes, &anyExcludes}) {
                    int heapTotal = 0, heapHidden = 0;
                    QVector<int> heapIdx;
                    const auto heapRes = heapIndex.match(q, fuzzy, *ex, &heapTotal, &heapIdx, nullptr, {}, &heapHidden);

                    int mapTotal = 0, mapHidden = 0;
                    QVector<int> mapIdx;
                    const auto mapRes = mappedIndex.match(q, fuzzy, *ex, &mapTotal, &mapIdx, nullptr, {}, &mapHidden);

                    QCOMPARE(mapTotal, heapTotal);
                    QCOMPARE(mapHidden, heapHidden);
                    QCOMPARE(mapIdx, heapIdx);
                    QCOMPARE(mapRes.size(), heapRes.size());
                    for (qsizetype k = 0; k < heapRes.size(); ++k) {
                        QCOMPARE(mapRes[k].index, heapRes[k].index);
                        QCOMPARE(mapRes[k].score, heapRes[k].score);
                        QCOMPARE(mapRes[k].rec.path, heapRes[k].rec.path);
                    }
                }
            }
        }

        // Verify NarrowingCache works seamlessly over mapped SearchIndex.
        NarrowingCache heapNarrow, mapNarrow;
        int ht = 0, mt = 0;
        const auto hr1 = heapNarrow.run(heapIndex, SearchQuery::parse(QStringLiteral("mi")), true, noExcludes, 1, &ht);
        const auto mr1 = mapNarrow.run(mappedIndex, SearchQuery::parse(QStringLiteral("mi")), true, noExcludes, 1, &mt);
        QCOMPARE(mt, ht);
        QCOMPARE(mr1.size(), hr1.size());
        const auto hr2 = heapNarrow.run(heapIndex, SearchQuery::parse(QStringLiteral("miles")), true, noExcludes, 1, &ht);
        const auto mr2 = mapNarrow.run(mappedIndex, SearchQuery::parse(QStringLiteral("miles")), true, noExcludes, 1, &mt);
        QCOMPARE(mt, ht);
        QCOMPARE(mr2.size(), hr2.size());
        QCOMPARE(mr2.first().rec.path, hr2.first().rec.path);
    }

    void ratingOverridesAtomicRewriteAndDelta()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString idxPath = dir.filePath(QStringLiteral("catalogue.idx"));

        CatalogueBuildInput input;
        input.catalogueRevision = 7;
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/a.flac"), QStringLiteral("Alpha"), QStringLiteral("Art"),
            QStringLiteral("Art"), QStringLiteral("Alb"), QStringLiteral("2020"), QStringLiteral("flac"),
            40, 120000, 44100, 900, 2, {}, {},
            QStringLiteral("recording_a"), QStringLiteral("recording_canon_a"), QStringLiteral("recording_obs_a")));

        QVERIFY(writeCatalogueProjection(idxPath, "stamp-r1", input));
        auto snap = CatalogueSnapshot::open(idxPath, "stamp-r1");
        QVERIFY(snap != nullptr);

        SearchIndex idx;
        idx.attachMapped(snap);
        // Update by canonical recording alias (not path!).
        QVERIFY(idx.updateTrackRating({}, 80, QStringLiteral("recording_canon_a")));
        QVERIFY(!idx.updateTrackRating({}, 80, QStringLiteral("recording_canon_a"))); // no-op second time

        int total = 0;
        const auto res = idx.match(SearchQuery::parse(QStringLiteral("rating:=80")), false, {}, &total);
        QCOMPARE(total, 1);
        QCOMPARE(res.first().rec.rating0To100, 80);

        // Atomic rewrite preserves stamp & updates rating on disk without re-folding.
        QVERIFY(snap->writeUpdatedRatings(idxPath, idx.mappedRatingOverrides()));
        auto reopened = CatalogueSnapshot::open(idxPath, "stamp-r1");
        QVERIFY(reopened != nullptr);
        QCOMPARE(reopened->tracks()[0].effectiveRating, 80);
        QVERIFY((reopened->tracks()[0].flags & TrackFlagHasUserRating) != 0);

        // Verify CatalogueDelta live overlay on materializeTrack + flags.
        CatalogueDelta delta;
        QVERIFY(delta.isEmpty());
        delta.setRatingByRecording("recording_canon_a", 100, true);
        delta.setFlagBySubject("recording_obs_a", true, std::nullopt, std::nullopt);
        QVERIFY(!delta.isEmpty());
        const Track tr = reopened->materializeTrack(0, &delta);
        QCOMPARE(tr.effectiveRating0To100, 100);
        QVERIFY(tr.hasUserRating);
        const auto fl = delta.flagsFor("", "recording_a", "recording_canon_a", "recording_obs_a");
        QCOMPARE(fl.neverRadio, std::optional<bool>(true));
        QCOMPARE(fl.noLearn, std::optional<bool>(std::nullopt));
    }

    void staleStampFallbackAndConcurrentSwap()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString idxPath = dir.filePath(QStringLiteral("catalogue.idx"));

        CatalogueBuildInput input;
        input.catalogueRevision = 1;
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/one.flac"), QStringLiteral("One"), QStringLiteral("A"),
            QStringLiteral("A"), QStringLiteral("Alb"), QStringLiteral("2021"), QStringLiteral("flac"),
            60, 100000, 44100, 900, 2));
        QVERIFY(writeCatalogueProjection(idxPath, "stamp-1", input));

        OpenFailure failure = OpenFailure::None;
        QVERIFY(!CatalogueSnapshot::open(idxPath, "stamp-2", {}, &failure));
        QCOMPARE(failure, OpenFailure::StampMismatch);

        OpenOptions rejectFs;
        rejectFs.forceRejectFilesystem = true;
        QVERIFY(!CatalogueSnapshot::open(idxPath, "stamp-1", rejectFs, &failure));
        QCOMPARE(failure, OpenFailure::NonLocalFilesystem);

        // Concurrent atomic swap while reader continuously reads old snapshot (zero SIGBUS).
        auto held = CatalogueSnapshot::open(idxPath, "stamp-1");
        QVERIFY(held != nullptr);
        std::atomic<bool> stop{false};
        std::thread reader([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                QCOMPARE(held->tracks()[0].effectiveRating, 60);
                QCOMPARE(held->string(held->tracks()[0].title), std::string_view("One"));
            }
        });
        for (int iter = 2; iter <= 12; ++iter) {
            input.tracks[0].record.rating0To100 = iter * 5;
            QVERIFY(writeCatalogueProjection(idxPath, "stamp-" + std::to_string(iter), input));
        }
        stop.store(true, std::memory_order_relaxed);
        reader.join();

        auto latest = CatalogueSnapshot::open(idxPath, "stamp-12");
        QVERIFY(latest != nullptr);
        QCOMPARE(latest->tracks()[0].effectiveRating, 60);
    }

    void syntheticScale50kBenchmark()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString idxPath = dir.filePath(QStringLiteral("catalogue-50k.idx"));

        constexpr int kCount = 50000;
        CatalogueBuildInput input;
        input.catalogueRevision = 100;
        input.tracks.reserve(kCount);
        for (int i = 0; i < kCount; ++i) {
            const QString artist = QStringLiteral("Artist %1").arg(i / 50);
            const QString album = QStringLiteral("Album %1").arg(i / 12);
            const QString title = (i == 37123)
                ? QStringLiteral("Quantum Midnight Resonance")
                : QStringLiteral("Track Number %1").arg(i);
            const QString path = QStringLiteral("/library/%1/%2/%3.flac").arg(artist, album).arg(i);
            CatalogueBuildTrack t;
            t.record.path = path;
            t.record.filename = QStringLiteral("%1.flac").arg(i);
            t.record.title = title;
            t.record.artistName = artist;
            t.record.albumArtistName = artist;
            t.record.albumTitle = album;
            t.record.date = QStringLiteral("2020");
            t.record.codec = QStringLiteral("flac");
            t.record.rating0To100 = (i % 5) * 20;
            t.record.durationMs = 200000;
            // Fast pre-folded ASCII norms for synthetic scale benchmark.
            t.record.normTitle = title.toLower();
            t.record.normArtist = artist.toLower();
            t.record.normAlbumArtist = t.record.normArtist;
            t.record.normAlbum = album.toLower();
            t.record.normFilename = t.record.filename;
            t.record.normPath = path.toLower();
            t.fileRating = t.record.rating0To100;
            t.supportedAudio = true;
            input.tracks.push_back(std::move(t));
        }

        QElapsedTimer timer;
        timer.start();
        QString err;
        QVERIFY2(writeCatalogueProjection(idxPath, "bench-50k", input, {}, &err), qPrintable(err));
        const qint64 writeMs = timer.elapsed();

        timer.restart();
        auto snap = CatalogueSnapshot::open(idxPath, "bench-50k");
        const qint64 openUs = timer.nsecsElapsed() / 1000;
        QVERIFY(snap != nullptr);
        QCOMPARE(snap->trackCount(), std::size_t(kCount));

        SearchIndex idx;
        idx.attachMapped(snap);

        timer.restart();
        int totalExact = 0;
        const auto resExact = idx.match(SearchQuery::parse(QStringLiteral("quantum midnight")), false, {}, &totalExact);
        const qint64 exactMs = timer.elapsed();
        QCOMPARE(totalExact, 1);
        QCOMPARE(resExact.first().index, 37123);

        timer.restart();
        int totalFuzzy = 0;
        const auto resFuzzy = idx.match(SearchQuery::parse(QStringLiteral("qntmmdnght")), true, {}, &totalFuzzy);
        const qint64 fuzzyMs = timer.elapsed();
        QCOMPARE(totalFuzzy, 1);
        QCOMPARE(resFuzzy.first().index, 37123);

        qInfo() << "50K catalogue.idx:" << (snap->totalBytes() / (1024 * 1024)) << "MiB,"
                << "write=" << writeMs << "ms,"
                << "open=" << openUs << "us,"
                << "exact=" << exactMs << "ms,"
                << "fuzzy=" << fuzzyMs << "ms";
        QVERIFY2(openUs < 50000, "Warm mmap open should be well under 50 ms");
    }

    void canonicalRadioFlagsPropagateWhileObservedStaysPerFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString idxPath = dir.filePath(QStringLiteral("canon-flags.idx"));

        CatalogueBuildInput input;
        input.catalogueRevision = 7;

        CatalogueBuildTrack t1 = makeTrack(
            QStringLiteral("/music/a.flac"), QStringLiteral("Song A"), QStringLiteral("Artist"),
            QStringLiteral("Artist"), QStringLiteral("Album"), QStringLiteral("2020"),
            QStringLiteral("flac"), 80, 200000, 44100, 900, 2, {}, {},
            QStringLiteral("recording_a"), QStringLiteral("recording_canon"), QStringLiteral("recording_a"));
        t1.neverRadio = true;
        t1.observedNeverRadio = true;

        // SameAs peer: canonical flag is true, observed flag stays false.
        CatalogueBuildTrack t2 = makeTrack(
            QStringLiteral("/music/b.flac"), QStringLiteral("Song A (Remaster)"), QStringLiteral("Artist"),
            QStringLiteral("Artist"), QStringLiteral("Album Deluxe"), QStringLiteral("2024"),
            QStringLiteral("flac"), 80, 200000, 44100, 900, 2, {}, {},
            QStringLiteral("recording_b"), QStringLiteral("recording_canon"), QStringLiteral("recording_b"));
        t2.neverRadio = true;
        t2.observedNeverRadio = false;
        t2.noLearn = true;
        t2.observedNoLearn = true;

        input.tracks.push_back(std::move(t1));
        input.tracks.push_back(std::move(t2));

        QString err;
        QVERIFY2(writeCatalogueProjection(idxPath, "canon-flags-1", input, {}, &err), qPrintable(err));
        auto snap = CatalogueSnapshot::open(idxPath, "canon-flags-1");
        QVERIFY(snap != nullptr);

        const auto idxA = snap->findFirstTrackByPath("/music/a.flac");
        const auto idxB = snap->findFirstTrackByPath("/music/b.flac");
        QVERIFY(idxA.has_value() && idxB.has_value());

        bool obsNever = false, obsNoLearn = false, pin = false;
        bool canonNever = false, canonNoLearn = false;
        snap->resolveRadioFlags(*idxB, nullptr, obsNever, obsNoLearn, pin);
        snap->resolveCanonicalRadioFlags(*idxB, nullptr, canonNever, canonNoLearn, pin);
        QVERIFY(!obsNever);
        QVERIFY(obsNoLearn);
        QVERIFY(canonNever);
        QVERIFY(canonNoLearn);

        snap->resolveRadioFlags(*idxA, nullptr, obsNever, obsNoLearn, pin);
        snap->resolveCanonicalRadioFlags(*idxA, nullptr, canonNever, canonNoLearn, pin);
        QVERIFY(obsNever);
        QVERIFY(!obsNoLearn);
        QVERIFY(canonNever);
        QVERIFY(!canonNoLearn);

        // Canonical OR union semantics in CatalogueDelta::Snapshot::flagsFor:
        // clearing observed neverRadio must not mask canonical neverRadio = true.
        CatalogueDelta delta;
        delta.setFlagBySubject("recording_b", false, std::nullopt, std::nullopt);
        delta.setFlagBySubject("recording_canon", true, std::nullopt, std::nullopt);
        const auto merged = delta.flagsFor("", "recording_b", "recording_canon", "recording_b");
        QCOMPARE(merged.neverRadio, std::optional<bool>(true));
    }

    void rejectsCorruptFolderAndOffsetSections()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString idxPath = dir.filePath(QStringLiteral("corrupt-cat.idx"));

        CatalogueBuildInput input;
        input.catalogueRevision = 1;
        input.tracks.push_back(makeTrack(
            QStringLiteral("/music/sub/one.flac"), QStringLiteral("One"), QStringLiteral("A"),
            QStringLiteral("A"), QStringLiteral("Alb"), QStringLiteral("2021"), QStringLiteral("flac"),
            60, 100000, 44100, 900, 2));
        QVERIFY(writeCatalogueProjection(idxPath, "corrupt-stamp", input));
        auto baseline = CatalogueSnapshot::open(idxPath, "corrupt-stamp");
        QVERIFY(baseline != nullptr);
        QVERIFY(baseline->folderNodes().size() >= 2);

        // Corrupt folder[0].parent to create a self-cycle (parent == 0) in CatSecFolderNodes.
        QFile file(idxPath);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QByteArray bytes = file.readAll();
        const auto *origFolders = baseline->folderNodes().data();
        const std::size_t folderBytesLen = baseline->folderNodes().size_bytes();
        const QByteArray folderNeedle(reinterpret_cast<const char *>(origFolders),
                                      static_cast<qsizetype>(folderBytesLen));
        const qsizetype offset = bytes.indexOf(folderNeedle);
        QVERIFY(offset > 0);
        std::vector<PackedFolderNode> badFolders(baseline->folderNodes().begin(), baseline->folderNodes().end());
        badFolders[0].parent = 0; // invalid self-cycle
        std::memcpy(bytes.data() + offset, badFolders.data(), folderBytesLen);
        baseline.reset();
        QVERIFY(file.seek(0));
        QCOMPARE(file.write(bytes), bytes.size());
        file.close();

        OpenFailure failure = OpenFailure::None;
        QVERIFY(CatalogueSnapshot::open(idxPath, "corrupt-stamp", {}, &failure) == nullptr);
        QCOMPARE(failure, OpenFailure::CorruptSectionTable);
    }
};

QTEST_GUILESS_MAIN(TestCatalogueProjection)
#include "test_catalogue_projection.moc"
