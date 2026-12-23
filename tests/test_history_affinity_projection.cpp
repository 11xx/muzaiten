#include "app/AppPaths.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "projections/CatalogueSnapshot.h"
#include "projections/HistoryAffinityProjection.h"
#include "reco/RadioMix.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

using namespace muzaiten::domain;
using namespace muzaiten::projections;
namespace md = muzaiten::musicdata;

namespace {

QString mintId(std::string_view prefix)
{
    return QString::fromStdString(md::TypeId::mint(prefix).format());
}

CatalogueItem makeItem(md::RecordKind kind, const QJsonObject &body)
{
    return CatalogueItem{kind, md::buildTwinRecord(
        (QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n').toStdString())};
}

int countOpenFdsMatching(const QString &canonicalPath)
{
    int count = 0;
    const QDir fdDir(QStringLiteral("/proc/self/fd"));
    const QStringList entries = fdDir.entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
    for (const QString &entry : entries) {
        if (QFile::symLinkTarget(fdDir.filePath(entry)) == canonicalPath) ++count;
    }
    return count;
}

} // namespace

class TestHistoryAffinityProjection final : public QObject {
    Q_OBJECT

private:
    bool submitCore(DomainCoordinator &coord, CoreCommand cmd)
    {
        bool done = false;
        bool ok = false;
        std::string err;
        auto sent = coord.submit(coord.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> res) {
            done = true;
            ok = res.has_value();
            if (!res) err = res.error().detail;
        });
        if (!sent) return false;
        if (!QTest::qWaitFor([&] { return done; }, 10000)) return false;
        if (!ok) qWarning() << "CoreCommand failed:" << QString::fromStdString(err);
        return ok;
    }

    bool submitRuntime(DomainCoordinator &coord, std::string kind, const QJsonObject &body)
    {
        HistoryRuntimeRecord rec{
            md::TypeId::mint("evt").format(),
            std::move(kind),
            QJsonDocument(body).toJson(QJsonDocument::Compact).toStdString(),
        };
        bool done = false;
        bool ok = false;
        std::string err;
        auto sent = coord.submit(coord.aliveToken(), std::move(rec), [&](CoreResult<void> res) {
            done = true;
            ok = res.has_value();
            if (!res) err = res.error().detail;
        });
        if (!sent) return false;
        if (!QTest::qWaitFor([&] { return done; }, 10000)) return false;
        if (!ok) qWarning() << "HistoryRuntime failed:" << QString::fromStdString(err);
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
            if (!res) err = res.error().detail;
        });
        if (!sent) return false;
        if (!QTest::qWaitFor([&] { return done; }, 10000)) return false;
        if (!ok) qWarning() << "HistoryObservations failed:" << QString::fromStdString(err);
        return ok;
    }

private slots:
    void compilesPlaysListensBaselinesForgetsAndSameAs()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QByteArray prevIdle = qgetenv("MZT_HISTORY_IDLE_CLOSE_MS");
        qputenv("MZT_HISTORY_IDLE_CLOSE_MS", "50");
        const auto restoreEnv = qScopeGuard([&] {
            if (prevIdle.isNull()) qunsetenv("MZT_HISTORY_IDLE_CLOSE_MS");
            else qputenv("MZT_HISTORY_IDLE_CLOSE_MS", prevIdle);
        });

        AppPaths::Profile profile;
        profile.root = temp.path().toStdString();
        profile.data = temp.filePath(QStringLiteral("data")).toStdString();
        profile.state = temp.filePath(QStringLiteral("state")).toStdString();
        profile.cache = temp.filePath(QStringLiteral("cache")).toStdString();
        profile.config = temp.filePath(QStringLiteral("config")).toStdString();
        QDir().mkpath(QString::fromStdString(profile.data));
        QDir().mkpath(QString::fromStdString(profile.state));
        QDir().mkpath(QString::fromStdString(profile.cache));
        QDir().mkpath(QString::fromStdString(profile.config));

        const auto generation = GenerationId::mint();
        const auto histPathRes = HistoryPath::checked(profile, generation);
        QVERIFY(histPathRes.has_value());
        const HistoryPath historyPath = *histPathRes;

        bool ready = false;
        bool ok = false;
        DomainCoordinator coord(historyPath, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        bool closed = false;
        const auto closeGuard = qScopeGuard([&] {
            if (!closed) {
                coord.close([&] { closed = true; });
                (void)QTest::qWaitFor([&] { return closed; }, 10000);
            }
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000));
        QVERIFY(ok);

        const auto coreInstall = [&] {
            auto c = CoreStore::open(historyPath.corePath());
            return c ? c->installation() : std::unexpected(c.error());
        }();
        QVERIFY(coreInstall.has_value());
        const auto histInstall = [&] {
            auto h = HistoryStore::open(historyPath);
            return h ? h->installation() : std::unexpected(h.error());
        }();
        QVERIFY(histInstall.has_value());

        const QString recCanon = mintId("recording");
        const QString recAlias = mintId("recording");
        const QString recImported = mintId("recording");
        const QString recForgotten = mintId("recording");
        const QString fileA = mintId("file");
        const QString fileNoLearn = mintId("file");

        // Admit recordings + SameAs alias (recAlias -> recCanon, canonical is lexicographically smaller).
        {
            AdmitCatalogue admit;
            admit.origin = coreInstall->writerOrigin;
            admit.records.push_back(makeItem(md::RecordKind::Recording, {{"id", recCanon}, {"title", "Song A"}}));
            admit.records.push_back(makeItem(md::RecordKind::Recording, {{"id", recAlias}, {"title", "Song A Alt"}}));
            admit.records.push_back(makeItem(md::RecordKind::Recording, {{"id", recImported}, {"title", "Old Classic"}}));
            admit.records.push_back(makeItem(md::RecordKind::Recording, {{"id", recForgotten}, {"title", "Forgot Me"}}));
            admit.records.push_back(makeItem(md::RecordKind::Link, {
                {"id", mintId("link")},
                {"from", std::min(recAlias, recCanon)},
                {"to", std::max(recAlias, recCanon)},
                {"relation", "same-as"},
                {"state", "accepted"},
                {"supersedes", QJsonArray{}},
                {"origin", QString::fromStdString(coreInstall->writerOrigin)},
                {"at", qint64(1700000000000)},
            }));
            QVERIFY(submitCore(coord, CoreCommand{mintId("cmd").toStdString(), std::move(admit), {}}));
        }
        const QString canonA = std::min(recCanon, recAlias);

        // 1. Play events on Song A: 1 finished (t=1700001000) + 1 early skip (t=1700002000)
        //    + 1 play on Song A before a path forget (t=1700000100) + 1 play on NoLearn copy.
        QVERIFY(submitRuntime(coord, "play-event/1", {
            {"track", QJsonObject{{"path", "/music/a.flac"}, {"file", fileA}, {"recording", recAlias}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", qint64(1700000100)},
            {"played_ms", qint64(200000)},
            {"duration_ms", qint64(200000)},
        }));
        QVERIFY(submitRuntime(coord, "play-event/1", {
            {"track", QJsonObject{{"path", "/music/a.flac"}, {"file", fileA}, {"recording", recAlias}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", qint64(1700001000)},
            {"played_ms", qint64(200000)},
            {"duration_ms", qint64(200000)},
        }));
        QVERIFY(submitRuntime(coord, "play-event/1", {
            {"track", QJsonObject{{"path", "/music/a.flac"}, {"file", fileA}, {"recording", recCanon}}},
            {"outcome", "skipped"},
            {"source", "radio"},
            {"started_at", qint64(1700002000)},
            {"played_ms", qint64(15000)},
            {"duration_ms", qint64(200000)},
        }));
        QVERIFY(submitRuntime(coord, "play-event/1", {
            {"track", QJsonObject{{"path", "/music/nolearn.flac"}, {"file", fileNoLearn}, {"recording", recCanon}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", qint64(1700003000)},
            {"played_ms", qint64(200000)},
            {"duration_ms", qint64(200000)},
        }));

        // Path-scoped forget at t=1700000500 (include_imported=false) drops the t=1700000100 play only.
        QVERIFY(submitRuntime(coord, "org.muzaiten.forget-behavior/1", {
            {"occurred_at", qint64(1700000500)},
            {"include_imported", false},
            {"paths", QJsonArray{QStringLiteral("/music/a.flac")}},
        }));

        // Plays & recording-scoped forget (include_imported=true) on recForgotten.
        QVERIFY(submitRuntime(coord, "play-event/1", {
            {"track", QJsonObject{{"path", "/music/forgot.flac"}, {"recording", recForgotten}}},
            {"outcome", "finished"},
            {"source", "queue"},
            {"started_at", qint64(1700000200)},
            {"played_ms", qint64(180000)},
            {"duration_ms", qint64(180000)},
        }));
        QVERIFY(submitRuntime(coord, "org.muzaiten.forget-behavior/1", {
            {"occurred_at", qint64(1700000900)},
            {"include_imported", true},
            {"recording", recForgotten},
        }));

        // 2. Imported listens + aggregate-count/1 baselines.
        const QString lineage = mintId("history");
        const qint64 oldImportedAt = 1600000000; // long ago -> Rediscovery eligible!
        QVERIFY(submitObservations(coord, {
            makeItem(md::RecordKind::History, {
                {"id", lineage}, {"kind", "imported"},
                {"listener", QString::fromStdString(histInstall->listener)},
            }),
            // Imported listen on recAlias (before path-only forget with include_imported=false -> MUST survive!).
            makeItem(md::RecordKind::Listen, {
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", QString::fromStdString(histInstall->writerOrigin)},
                {"witness", "provider-row"}, {"recording", recAlias},
                {"at", QJsonObject{{"utc", qint64(1700000200) * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Imported listen on recImported with NO play-event/1 -> MUST populate lastPlayedAtSecs for Rediscovery!
            makeItem(md::RecordKind::Listen, {
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", QString::fromStdString(histInstall->writerOrigin)},
                {"witness", "provider-row"}, {"recording", recImported},
                {"at", QJsonObject{{"utc", oldImportedAt * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Imported listen on recForgotten before include_imported=true cutoff -> MUST be dropped!
            makeItem(md::RecordKind::Listen, {
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", QString::fromStdString(histInstall->writerOrigin)},
                {"witness", "provider-row"}, {"recording", recForgotten},
                {"at", QJsonObject{{"utc", qint64(1700000300) * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Imported listen on recForgotten AFTER cutoff -> MUST survive!
            makeItem(md::RecordKind::Listen, {
                {"id", mintId("listen")}, {"history", lineage},
                {"origin", QString::fromStdString(histInstall->writerOrigin)},
                {"witness", "provider-row"}, {"recording", recForgotten},
                {"at", QJsonObject{{"utc", qint64(1700005000) * 1000}, {"precision", "second"}, {"anchor", "start"}}},
            }),
            // Two aggregate-count/1 baselines for Song A (6 and 11 -> max must be 11, not 17!).
            makeItem(md::RecordKind::Evidence, {
                {"id", mintId("evidence")}, {"subject", lineage}, {"kind", "aggregate-count/1"},
                {"class", "private"}, {"at", qint64(1700000000000)},
                {"method", "provider-backfill"}, {"attribution", QJsonObject{}},
                {"value", QJsonObject{{"source", "listenbrainz"}, {"artist", "Artist"}, {"title", "Song A"},
                    {"count", 6}, {"synced_at", qint64(1700000000000)}, {"recording", recAlias}}},
            }),
            makeItem(md::RecordKind::Evidence, {
                {"id", mintId("evidence")}, {"subject", lineage}, {"kind", "aggregate-count/1"},
                {"class", "private"}, {"at", qint64(1700000001000)},
                {"method", "provider-backfill"}, {"attribution", QJsonObject{}},
                {"value", QJsonObject{{"source", "lastfm"}, {"artist", "Artist"}, {"title", "Song A"},
                    {"count", 11}, {"synced_at", qint64(1700000001000)}, {"recording", recCanon}}},
            }),
        }));

        // Let the lazy History lane close history.sqlite after writes.
        const QString canonicalHistory = QFileInfo(QString::fromStdString(historyPath.filePath())).canonicalFilePath();
        QVERIFY(QTest::qWaitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        auto core = CoreStore::open(historyPath.corePath());
        QVERIFY(core.has_value());

        const std::unordered_map<std::string, std::string> pathToFile = {
            {"/music/a.flac", fileA.toStdString()},
            {"/music/nolearn.flac", fileNoLearn.toStdString()},
        };

        // Cold compile: builds history-affinity.idx and maps it.
        const auto compiled = openOrCompileHistoryAffinity(historyPath, *core, &pathToFile);
        QVERIFY2(compiled.ok && compiled.snapshot != nullptr, qPrintable(compiled.error));
        QCOMPARE(countOpenFdsMatching(canonicalHistory), 0);

        const std::vector<AffinityTrackTarget> library = {
            {QStringLiteral("/music/a.flac"), fileA, canonA, canonA, QStringLiteral("song-a")},
            {QStringLiteral("/music/nolearn.flac"), fileNoLearn, canonA, canonA, QStringLiteral("song-a")},
            {QStringLiteral("/music/imported.flac"), {}, recImported, recImported, QStringLiteral("song-imp")},
            {QStringLiteral("/music/forgot.flac"), {}, recForgotten, recForgotten, QStringLiteral("song-fgt")},
        };
        const QSet<QString> noLearn = {QStringLiteral("/music/nolearn.flac")};

        const auto aff = compiled.snapshot->resolveForLibrary(library, noLearn);
        QVERIFY(!aff.contains(QStringLiteral("/music/nolearn.flac")));

        // Song A: 2 post-cutoff plays (1 finished, 1 early skip), 1 imported listen via recAlias, max baseline 11.
        const auto aAff = aff.value(QStringLiteral("/music/a.flac"));
        QCOMPARE(aAff.playEvents, 2);
        QCOMPARE(aAff.finished, 1);
        QCOMPARE(aAff.skipped, 1);
        QCOMPARE(aAff.listenCount, 1);
        QCOMPARE(aAff.baselineMax, 11);
        QCOMPARE(aAff.lastPlayedAtSecs, qint64(1700002000));

        // Imported-only track: lastPlayedAtSecs MUST be populated from history_listen so Rediscovery works!
        const auto impAff = aff.value(QStringLiteral("/music/imported.flac"));
        QCOMPARE(impAff.playEvents, 0);
        QCOMPARE(impAff.listenCount, 1);
        QCOMPARE(impAff.lastPlayedAtSecs, oldImportedAt);
        TrackScorer::Candidate impCand;
        impCand.path = QStringLiteral("/music/imported.flac");
        impCand.effectiveRating0To100 = 80;
        impCand.hasUserRating = true;
        QVERIFY(RadioMix::isRediscoveryCandidate(impCand, impAff, oldImportedAt + 200 * 86400, 180));

        // Forgotten track: pre-cutoff play & pre-cutoff imported listen dropped; post-cutoff imported listen survives!
        const auto fgtAff = aff.value(QStringLiteral("/music/forgot.flac"));
        QCOMPARE(fgtAff.playEvents, 0);
        QCOMPARE(fgtAff.listenCount, 1);
        QCOMPARE(fgtAff.lastPlayedAtSecs, qint64(1700005000));

        // Warm open: hits cached/mapped history-affinity.idx with ZERO history.sqlite FDs opened!
        HistoryAffinityRegistry::invalidate(historyAffinityProjectionPath(historyPath));
        const auto warm = openOrCompileHistoryAffinity(historyPath, *core, &pathToFile);
        QVERIFY(warm.ok && warm.snapshot != nullptr);
        QCOMPARE(warm.stamp, compiled.stamp);
        QCOMPARE(countOpenFdsMatching(canonicalHistory), 0);

        // Live HistoryAffinityDelta overlay: records a live play + live forget.
        HistoryAffinityDelta delta;
        delta.recordPlay("/music/imported.flac", "", recImported.toStdString(), 1700009999, true, false);
        const auto withDelta = warm.snapshot->resolveForLibrary(library, noLearn, &delta);
        QCOMPARE(withDelta.value(QStringLiteral("/music/imported.flac")).playEvents, 1);
        QCOMPARE(withDelta.value(QStringLiteral("/music/imported.flac")).finished, 1);
        QCOMPARE(withDelta.value(QStringLiteral("/music/imported.flac")).lastPlayedAtSecs, qint64(1700009999));

        // Direct CatalogueSnapshot zero-materialization resolver parity (resolveForCatalogue).
        {
            CatalogueBuildInput catIn;
            catIn.catalogueRevision = 1;
            const auto addTrack = [&](const QString &path, const QString &fid, const QString &rec, const QString &canon) {
                CatalogueBuildTrack bt;
                bt.record.path = path;
                bt.record.filename = QFileInfo(path).fileName();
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
            addTrack(QStringLiteral("/music/a.flac"), fileA, canonA, canonA);
            addTrack(QStringLiteral("/music/nolearn.flac"), fileNoLearn, canonA, canonA);
            addTrack(QStringLiteral("/music/imported.flac"), mintId("file"), recImported, recImported);
            addTrack(QStringLiteral("/music/forgot.flac"), mintId("file"), recForgotten, recForgotten);
            const QString catPath = temp.filePath(QStringLiteral("test-cat.idx"));
            QVERIFY(writeCatalogueProjection(catPath, "cat-stamp-1", catIn));
            const auto catSnap = CatalogueSnapshot::open(catPath, "cat-stamp-1");
            QVERIFY(catSnap != nullptr);
            const QHash<QString, QString> songKeys{
                {QStringLiteral("/music/a.flac"), QStringLiteral("song-a")},
                {QStringLiteral("/music/nolearn.flac"), QStringLiteral("song-a")},
                {QStringLiteral("/music/imported.flac"), QStringLiteral("song-imp")},
                {QStringLiteral("/music/forgot.flac"), QStringLiteral("song-fgt")},
            };
            const auto aliases = core->allRecordingAliases();
            QVERIFY(aliases.has_value());
            const auto catAff = warm.snapshot->resolveForCatalogue(*catSnap, songKeys, noLearn, &*aliases, &delta);
            QVERIFY(!catAff.contains(QStringLiteral("/music/nolearn.flac")));
            QCOMPARE(catAff.value(QStringLiteral("/music/a.flac")).playEvents, aAff.playEvents);
            QCOMPARE(catAff.value(QStringLiteral("/music/a.flac")).listenCount, aAff.listenCount);
            QCOMPARE(catAff.value(QStringLiteral("/music/a.flac")).baselineMax, aAff.baselineMax);
            QCOMPARE(catAff.value(QStringLiteral("/music/a.flac")).lastPlayedAtSecs, aAff.lastPlayedAtSecs);
            QCOMPARE(catAff.value(QStringLiteral("/music/imported.flac")).playEvents, 1);
            QCOMPARE(catAff.value(QStringLiteral("/music/imported.flac")).listenCount, 1);
            QCOMPARE(catAff.value(QStringLiteral("/music/imported.flac")).lastPlayedAtSecs, qint64(1700009999));
            QCOMPARE(catAff.value(QStringLiteral("/music/forgot.flac")).listenCount, 1);

            // Live forget cutoff must scrub pre-existing snapshot rows in resolveForCatalogue
            // (matching resolveForLibrary) for both path-scoped and recording-scoped cutoffs.
            HistoryAffinityDelta pathForgetDelta;
            const std::vector<std::string> forgetPath{"/music/a.flac"};
            pathForgetDelta.recordForget(forgetPath, {}, aAff.lastPlayedAtSecs + 10, /*includeImported=*/true);
            const auto catPathForgot = warm.snapshot->resolveForCatalogue(
                *catSnap, songKeys, noLearn, &*aliases, &pathForgetDelta);
            const auto libPathForgot = warm.snapshot->resolveForLibrary(library, noLearn, &pathForgetDelta);
            QCOMPARE(catPathForgot.value(QStringLiteral("/music/a.flac")).playEvents, 0);
            QCOMPARE(catPathForgot.value(QStringLiteral("/music/a.flac")).finished, 0);
            QCOMPARE(catPathForgot.value(QStringLiteral("/music/a.flac")).skipped, 0);
            QCOMPARE(catPathForgot.value(QStringLiteral("/music/a.flac")).listenCount, 0);
            QCOMPARE(catPathForgot.value(QStringLiteral("/music/a.flac")).lastPlayedAtSecs, qint64(0));
            QCOMPARE(catPathForgot.value(QStringLiteral("/music/a.flac")).baselineMax,
                     libPathForgot.value(QStringLiteral("/music/a.flac")).baselineMax);

            HistoryAffinityDelta recForgetDelta;
            const std::vector<std::string> forgetRec{canonA.toStdString()};
            recForgetDelta.recordForget({}, forgetRec, aAff.lastPlayedAtSecs + 10, /*includeImported=*/true);
            const auto catRecForgot = warm.snapshot->resolveForCatalogue(
                *catSnap, songKeys, noLearn, &*aliases, &recForgetDelta);
            QCOMPARE(catRecForgot.value(QStringLiteral("/music/a.flac")).playEvents, 0);
            QCOMPARE(catRecForgot.value(QStringLiteral("/music/a.flac")).listenCount, 0);
            QCOMPARE(catRecForgot.value(QStringLiteral("/music/a.flac")).lastPlayedAtSecs, qint64(0));
        }

        // Fallback mode (mmap disabled): exact same resolved affinities.
        const auto fallbackCompiled = compileHistoryAffinityProjection(
            historyPath, *core, &pathToFile, {}, /*writeProjectionFile=*/false);
        QVERIFY(fallbackCompiled.ok && fallbackCompiled.fallback != nullptr);
        const auto fbAff = resolveHistoryAffinityFallback(*fallbackCompiled.fallback, library, noLearn);
        QCOMPARE(fbAff.value(QStringLiteral("/music/a.flac")).playEvents, aAff.playEvents);
        QCOMPARE(fbAff.value(QStringLiteral("/music/a.flac")).listenCount, aAff.listenCount);
        QCOMPARE(fbAff.value(QStringLiteral("/music/a.flac")).baselineMax, aAff.baselineMax);
        QCOMPARE(fbAff.value(QStringLiteral("/music/imported.flac")).lastPlayedAtSecs, oldImportedAt);
        QCOMPARE(fbAff.value(QStringLiteral("/music/forgot.flac")).listenCount, 1);

        // Adding a new SameAs alias in Core MUST invalidate the history-affinity stamp immediately.
        const QString recOther = mintId("recording");
        {
            AdmitCatalogue admit;
            admit.origin = coreInstall->writerOrigin;
            admit.records.push_back(makeItem(md::RecordKind::Recording, {{"id", recOther}, {"title", "Alias"}}));
            admit.records.push_back(makeItem(md::RecordKind::Link, {
                {"id", mintId("link")},
                {"from", std::min(recOther, recImported)},
                {"to", std::max(recOther, recImported)},
                {"relation", "same-as"},
                {"state", "accepted"},
                {"supersedes", QJsonArray{}},
                {"origin", QString::fromStdString(coreInstall->writerOrigin)},
                {"at", qint64(1700010000000)},
            }));
            QVERIFY(submitCore(coord, CoreCommand{mintId("cmd").toStdString(), std::move(admit), {}}));
        }
        auto coreAfter = CoreStore::open(historyPath.corePath());
        QVERIFY(coreAfter.has_value());
        const std::string newStamp = buildHistoryAffinityStamp(historyPath, *coreAfter);
        QVERIFY(!newStamp.empty() && newStamp != compiled.stamp);
    }
};

QTEST_GUILESS_MAIN(TestHistoryAffinityProjection)
#include "test_history_affinity_projection.moc"
