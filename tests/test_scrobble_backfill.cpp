#include "RuntimeFixture.h"
#include "StoreFixtureFile.h"
#include "runtime/AnalysisService.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/ReaderRules.h"
#include "scrobble/BackfillParse.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleBackfill.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrlQuery>

#include <algorithm>
#include <QtTest>

using ImportedListen = ListenHistoryStore::ImportedListen;
using PlaycountBaseline = ListenHistoryStore::PlaycountBaseline;
using LibraryIndex = ScrobbleBackfill::LibraryIndex;
using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace musicdata = muzaiten::musicdata;

class TestScrobbleBackfill final : public QObject {
    Q_OBJECT

private slots:
    // BackfillParse
    void lbPageWithMbidMapping();
    void lbPageMbidAbsentOrNull();
    void lbPageEmpty();
    void lbPageMalformed();
    void lbPageDropsIncompleteRows();
    void tokenValidationBothShapes();
    void listenCountValid();
    void listenCountMissingPayload();
    void listenCountMalformed();
    void lastFmTrackArray();
    void lastFmSingleObjectTrack();
    void lastFmStringNumbers();
    void lastFmErrorShape();

    // Store
    void importedRoundTripAndDedupe();
    void localTupleDoesNotEraseAnImport();
    void importedCoordinatesAreScopedAndAtomic();
    void nativeBackfill_data();
    void nativeBackfill();
    void failedDisconnectResumesInterruptedListenBrainzBackfill();
    void lastFmCancelDoesNotPoisonListenBrainzAndResetClearsAllMarkers();
    void analysisServiceWaitingAndModelCancel();
    void lastFmErrorRedactsApiKeyAndParses4xxJson();
    void playcountBaselineUpsert();
    void metaCursorRoundTrip();
    void metaCanceledFlagRoundTrip();
    void clearCompletedMarkerListenBrainz();
    void clearCompletedMarkerLastFm();
    void clearCompletedMarkerUnknownServiceNoop();

    // Matching
    void matchMbidBeatsArtistTitle();
    void matchFoldedIsCaseAndWhitespaceInsensitive();
    void matchUnmatchedStaysEmpty();
};

// --- BackfillParse: ListenBrainz ----------------------------------------

void TestScrobbleBackfill::lbPageWithMbidMapping()
{
    const QByteArray json = R"({"payload":{"count":2,"listens":[
        {"listened_at":2000,"track_metadata":{"artist_name":"A","track_name":"T1",
            "release_name":"Rel","mbid_mapping":{"recording_mbid":"mbid-1"}}},
        {"listened_at":1000,"track_metadata":{"artist_name":"B","track_name":"T2",
            "release_name":"Rel2","mbid_mapping":{"recording_mbid":"mbid-2"}}}
    ]}})";
    const BackfillParse::ListenBrainzPage page = BackfillParse::parseListenBrainzPage(json);
    QVERIFY(page.ok);
    QCOMPARE(page.listens.size(), 2);
    QCOMPARE(page.listens.at(0).artist, QStringLiteral("A"));
    QCOMPARE(page.listens.at(0).title, QStringLiteral("T1"));
    QCOMPARE(page.listens.at(0).album, QStringLiteral("Rel"));
    QCOMPARE(page.listens.at(0).mbRecordingId, QStringLiteral("mbid-1"));
    // Oldest listened_at across the page is the next max_ts cursor.
    QCOMPARE(page.oldestListenedAt, static_cast<qint64>(1000));
}

void TestScrobbleBackfill::lbPageMbidAbsentOrNull()
{
    const QByteArray json = R"({"payload":{"listens":[
        {"listened_at":500,"track_metadata":{"artist_name":"A","track_name":"T"}},
        {"listened_at":400,"track_metadata":{"artist_name":"B","track_name":"U",
            "release_name":null,"mbid_mapping":null}}
    ]}})";
    const BackfillParse::ListenBrainzPage page = BackfillParse::parseListenBrainzPage(json);
    QVERIFY(page.ok);
    QCOMPARE(page.listens.size(), 2);
    QVERIFY(page.listens.at(0).mbRecordingId.isEmpty());
    QVERIFY(page.listens.at(0).album.isEmpty());
    QVERIFY(page.listens.at(1).mbRecordingId.isEmpty());
    QVERIFY(page.listens.at(1).album.isEmpty());
}

void TestScrobbleBackfill::lbPageEmpty()
{
    const BackfillParse::ListenBrainzPage page =
        BackfillParse::parseListenBrainzPage(R"({"payload":{"count":0,"listens":[]}})");
    QVERIFY(page.ok);   // well-formed empty page: end-of-history signal
    QVERIFY(page.listens.isEmpty());
    QCOMPARE(page.oldestListenedAt, static_cast<qint64>(0));
}

void TestScrobbleBackfill::lbPageMalformed()
{
    QVERIFY(!BackfillParse::parseListenBrainzPage("not json").ok);
    QVERIFY(!BackfillParse::parseListenBrainzPage("{}").ok);
    QVERIFY(!BackfillParse::parseListenBrainzPage("[]").ok);
    QVERIFY(!BackfillParse::parseListenBrainzPage(R"({"payload":{}})").ok);
}

void TestScrobbleBackfill::lbPageDropsIncompleteRows()
{
    const QByteArray json = R"({"payload":{"listens":[
        {"listened_at":900,"track_metadata":{"artist_name":"","track_name":"T"}},
        {"listened_at":800,"track_metadata":{"artist_name":"A","track_name":""}},
        {"listened_at":0,"track_metadata":{"artist_name":"A","track_name":"T"}},
        {"listened_at":700,"track_metadata":{"artist_name":"Good","track_name":"Row"}}
    ]}})";
    const BackfillParse::ListenBrainzPage page = BackfillParse::parseListenBrainzPage(json);
    QVERIFY(page.ok);
    QCOMPARE(page.listens.size(), 1);
    QCOMPARE(page.listens.at(0).artist, QStringLiteral("Good"));
    QCOMPARE(page.oldestListenedAt, static_cast<qint64>(700));
}

void TestScrobbleBackfill::tokenValidationBothShapes()
{
    const BackfillParse::TokenValidation valid =
        BackfillParse::parseTokenValidation(R"({"valid":true,"user_name":"alice"})");
    QVERIFY(valid.valid);
    QCOMPARE(valid.username, QStringLiteral("alice"));

    const BackfillParse::TokenValidation invalid =
        BackfillParse::parseTokenValidation(R"({"valid":false,"message":"Token invalid."})");
    QVERIFY(!invalid.valid);
    QVERIFY(invalid.username.isEmpty());
}

void TestScrobbleBackfill::listenCountValid()
{
    const BackfillParse::ListenCount count =
        BackfillParse::parseListenCount(R"({"payload":{"count":120345,"user_id":"alice"}})");
    QVERIFY(count.ok);
    QCOMPARE(count.count, static_cast<qint64>(120345));
}

void TestScrobbleBackfill::listenCountMissingPayload()
{
    QVERIFY(!BackfillParse::parseListenCount(R"({"user_id":"alice"})").ok);
    QVERIFY(!BackfillParse::parseListenCount(R"({"payload":{"user_id":"alice"}})").ok);
}

void TestScrobbleBackfill::listenCountMalformed()
{
    QVERIFY(!BackfillParse::parseListenCount("not json").ok);
    QVERIFY(!BackfillParse::parseListenCount("[]").ok);
    QVERIFY(!BackfillParse::parseListenCount("{}").ok);
    QCOMPARE(BackfillParse::parseListenCount(QByteArray()).count, static_cast<qint64>(0));
}

// --- BackfillParse: Last.fm ---------------------------------------------

void TestScrobbleBackfill::lastFmTrackArray()
{
    const QByteArray json = R"({"toptracks":{"track":[
        {"name":"T1","playcount":"10","mbid":"m1","artist":{"name":"A"}},
        {"name":"T2","playcount":"5","mbid":"","artist":{"name":"B"}}
    ],"@attr":{"page":"1","totalPages":"3"}}})";
    const BackfillParse::LastFmTopTracksPage page = BackfillParse::parseLastFmTopTracks(json);
    QVERIFY(page.ok);
    QCOMPARE(page.errorCode, 0);
    QCOMPARE(page.page, 1);
    QCOMPARE(page.totalPages, 3);
    QCOMPARE(page.tracks.size(), 2);
    QCOMPARE(page.tracks.at(0).title, QStringLiteral("T1"));
    QCOMPARE(page.tracks.at(0).count, static_cast<qint64>(10));
    QCOMPARE(page.tracks.at(0).artist, QStringLiteral("A"));
    QCOMPARE(page.tracks.at(0).mbRecordingId, QStringLiteral("m1"));
}

void TestScrobbleBackfill::lastFmSingleObjectTrack()
{
    const QByteArray json = R"({"toptracks":{"track":
        {"name":"Solo","playcount":"42","mbid":"m","artist":{"name":"X"}},
        "@attr":{"page":"1","totalPages":"1"}}})";
    const BackfillParse::LastFmTopTracksPage page = BackfillParse::parseLastFmTopTracks(json);
    QVERIFY(page.ok);
    QCOMPARE(page.tracks.size(), 1);
    QCOMPARE(page.tracks.at(0).title, QStringLiteral("Solo"));
    QCOMPARE(page.tracks.at(0).count, static_cast<qint64>(42));
}

void TestScrobbleBackfill::lastFmStringNumbers()
{
    // Numbers arrive as JSON strings; page/totalPages/playcount must parse.
    const QByteArray json = R"({"toptracks":{"track":[
        {"name":"T","playcount":"999","artist":{"name":"A"}}
    ],"@attr":{"page":"2","totalPages":"7"}}})";
    const BackfillParse::LastFmTopTracksPage page = BackfillParse::parseLastFmTopTracks(json);
    QVERIFY(page.ok);
    QCOMPARE(page.page, 2);
    QCOMPARE(page.totalPages, 7);
    QCOMPARE(page.tracks.at(0).count, static_cast<qint64>(999));
}

void TestScrobbleBackfill::lastFmErrorShape()
{
    const BackfillParse::LastFmTopTracksPage page =
        BackfillParse::parseLastFmTopTracks(R"({"error":6,"message":"User not found"})");
    QVERIFY(!page.ok);
    QCOMPARE(page.errorCode, 6);
    QCOMPARE(page.errorMessage, QStringLiteral("User not found"));
}

// --- Store --------------------------------------------------------------

namespace {
ImportedListen makeImported(qint64 ts, const QString &artist, const QString &title)
{
    ImportedListen row;
    row.source = ListenHistoryStore::ListenBrainz;
    row.listenedAtSecs = ts;
    row.artist = artist;
    row.title = title;
    return row;
}
} // namespace

void TestScrobbleBackfill::importedRoundTripAndDedupe()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    QList<ImportedListen> rows{
        makeImported(1000, QStringLiteral("A"), QStringLiteral("T1")),
        makeImported(2000, QStringLiteral("B"), QStringLiteral("T2")),
    };
    QCOMPARE(store.recordImportedListens(rows), 2);
    QCOMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 2);

    // Re-inserting the same rows plus a new one: UNIQUE ignores duplicates.
    rows.push_back(makeImported(3000, QStringLiteral("C"), QStringLiteral("T3")));
    QCOMPARE(store.recordImportedListens(rows), 1);
    QCOMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 3);
}

void TestScrobbleBackfill::localTupleDoesNotEraseAnImport()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    // A local listen and a service observation can share a tuple.
    Track track;
    track.path = QStringLiteral("/music/mine.flac");
    track.title = QStringLiteral("Mine");
    track.artistName = QStringLiteral("Me");
    QVERIFY(store.recordListen(track, 5000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);

    QList<ImportedListen> rows{
        makeImported(5000, QStringLiteral("Me"), QStringLiteral("Mine")),
        makeImported(6000, QStringLiteral("Other"), QStringLiteral("Song")), // genuinely new
    };
    QCOMPARE(store.recordImportedListens(rows), 2);
    QCOMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 2);
    QCOMPARE(store.playcountBaselines(ListenHistoryStore::ListenBrainz).size(), 0);
}

void TestScrobbleBackfill::importedCoordinatesAreScopedAndAtomic()
{
    QTemporaryDir dir;
    const auto file = dir.filePath(u"history.sqlite"_s);
    auto old = makeImported(1000, u"Artist"_s, u"Title"_s);
    auto first = old;
    first.providerAccount = u"first"_s;
    first.providerRow = u"id:event"_s;
    auto neighbor = first;
    neighbor.providerAccount = u"neighbor"_s;
    auto otherProvider = first;
    otherProvider.source = u"other-source"_s;
    const QList rows{old, first, neighbor, otherProvider};
    {
        ListenHistoryStore store(file);
        QCOMPARE(store.recordImportedListens(rows), 4);
        QCOMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 3);

        auto valid = first;
        valid.providerRow = u"id:next"_s;
        auto invalid = first;
        invalid.providerRow.clear();
        QCOMPARE(store.recordImportedListens({valid, invalid}), -1);
        QCOMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 3);
    }
    ListenHistoryStore reopened(file);
    QCOMPARE(reopened.recordImportedListens(rows), 0);
    QCOMPARE(reopened.importedListenCount(u"other-source"_s), 1);
}

void TestScrobbleBackfill::playcountBaselineUpsert()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    PlaycountBaseline row;
    row.source = ListenHistoryStore::LastFm;
    row.artist = QStringLiteral("A");
    row.title = QStringLiteral("T");
    row.count = 10;
    row.syncedAtSecs = 100;
    QVERIFY(store.upsertPlaycountBaseline(row));

    QList<PlaycountBaseline> first = store.playcountBaselines(ListenHistoryStore::LastFm);
    QCOMPARE(first.size(), 1);
    QCOMPARE(first.at(0).count, static_cast<qint64>(10));

    // Same (source, artist, title): count and synced_at are overwritten.
    row.count = 25;
    row.syncedAtSecs = 200;
    row.matchedTrackPath = QStringLiteral("/music/a.flac");
    QVERIFY(store.upsertPlaycountBaseline(row));

    QList<PlaycountBaseline> second = store.playcountBaselines(ListenHistoryStore::LastFm);
    QCOMPARE(second.size(), 1);
    QCOMPARE(second.at(0).count, static_cast<qint64>(25));
    QCOMPARE(second.at(0).syncedAtSecs, static_cast<qint64>(200));
    QCOMPARE(second.at(0).matchedTrackPath, QStringLiteral("/music/a.flac"));
}

void TestScrobbleBackfill::metaCursorRoundTrip()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    QVERIFY(store.metaValue(QStringLiteral("backfill.listenbrainz.oldest_ts")).isEmpty());
    store.setMetaValue(QStringLiteral("backfill.listenbrainz.oldest_ts"), QStringLiteral("12345"));
    QCOMPARE(store.metaValue(QStringLiteral("backfill.listenbrainz.oldest_ts")), QStringLiteral("12345"));
    store.setMetaValue(QStringLiteral("backfill.listenbrainz.oldest_ts"), QStringLiteral("999"));
    QCOMPARE(store.metaValue(QStringLiteral("backfill.listenbrainz.oldest_ts")), QStringLiteral("999"));
}

void TestScrobbleBackfill::metaCanceledFlagRoundTrip()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    // AppCore reads/writes this exact key (ScrobbleBackfill::CanceledMetaKey)
    // to implement cancel-vs-interrupt: empty means "eligible for auto-resume".
    QCOMPARE(ScrobbleBackfill::CanceledMetaKey, QStringLiteral("backfill.listenbrainz.canceled"));
    QVERIFY(store.metaValue(ScrobbleBackfill::CanceledMetaKey).isEmpty());

    store.setMetaValue(ScrobbleBackfill::CanceledMetaKey, QStringLiteral("1"));
    QCOMPARE(store.metaValue(ScrobbleBackfill::CanceledMetaKey), QStringLiteral("1"));

    // A fresh manual start clears the flag (AppCore::startBackfill's job) —
    // verify the store round-trips back to empty too.
    store.setMetaValue(ScrobbleBackfill::CanceledMetaKey, QString());
    QVERIFY(store.metaValue(ScrobbleBackfill::CanceledMetaKey).isEmpty());
}

void TestScrobbleBackfill::clearCompletedMarkerListenBrainz()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    // The completed marker is what gates the early-stop optimization on re-run;
    // `reset listenbrainz` clears it so the next import re-walks full history.
    QCOMPARE(ScrobbleBackfill::CompletedMetaKey, QStringLiteral("backfill.listenbrainz.completed_at"));
    store.setMetaValue(ScrobbleBackfill::CompletedMetaKey, QStringLiteral("1700000000"));
    // A stray cursor from an unrelated interrupted run must survive the reset —
    // reset only clears the completed marker, never the resume cursor.
    store.setMetaValue(ScrobbleBackfill::OldestTsMetaKey, QStringLiteral("42"));

    QVERIFY(ScrobbleBackfill::clearCompletedMarker(store, QStringLiteral("listenbrainz")));
    QVERIFY(store.metaValue(ScrobbleBackfill::CompletedMetaKey).isEmpty());
    QCOMPARE(store.metaValue(ScrobbleBackfill::OldestTsMetaKey), QStringLiteral("42"));

    // Case-insensitive and idempotent.
    QVERIFY(ScrobbleBackfill::clearCompletedMarker(store, QStringLiteral("ListenBrainz")));
    QVERIFY(store.metaValue(ScrobbleBackfill::CompletedMetaKey).isEmpty());
}

void TestScrobbleBackfill::clearCompletedMarkerLastFm()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    QCOMPARE(ScrobbleBackfill::LastFmSyncedMetaKey, QStringLiteral("backfill.lastfm.synced_at"));
    store.setMetaValue(ScrobbleBackfill::LastFmSyncedMetaKey, QStringLiteral("1700000000"));

    QVERIFY(ScrobbleBackfill::clearCompletedMarker(store, QStringLiteral("lastfm")));
    QVERIFY(store.metaValue(ScrobbleBackfill::LastFmSyncedMetaKey).isEmpty());
}

void TestScrobbleBackfill::clearCompletedMarkerUnknownServiceNoop()
{
    QTemporaryDir dir;
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")));
    QVERIFY(store.isOpen());

    store.setMetaValue(ScrobbleBackfill::CompletedMetaKey, QStringLiteral("keep-me"));
    store.setMetaValue(ScrobbleBackfill::LastFmSyncedMetaKey, QStringLiteral("keep-me-too"));

    // Unknown service touches nothing and reports the miss.
    QVERIFY(!ScrobbleBackfill::clearCompletedMarker(store, QStringLiteral("spotify")));
    QCOMPARE(store.metaValue(ScrobbleBackfill::CompletedMetaKey), QStringLiteral("keep-me"));
    QCOMPARE(store.metaValue(ScrobbleBackfill::LastFmSyncedMetaKey), QStringLiteral("keep-me-too"));
}

// --- Matching -----------------------------------------------------------

void TestScrobbleBackfill::matchMbidBeatsArtistTitle()
{
    LibraryIndex index;
    index.byRecordingMbid.insert(QStringLiteral("rec-1"), QStringLiteral("/by/mbid.flac"));
    index.byArtistTitle.insert(ScrobbleBackfill::foldedArtistTitleKey(QStringLiteral("A"), QStringLiteral("T")),
                               QStringLiteral("/by/name.flac"));
    // MBID hit wins even though the artist+title would also match a different row.
    QCOMPARE(ScrobbleBackfill::matchTrackPath(index, QStringLiteral("rec-1"), QStringLiteral("A"), QStringLiteral("T")),
             QStringLiteral("/by/mbid.flac"));
    // No MBID hit falls back to artist+title.
    QCOMPARE(ScrobbleBackfill::matchTrackPath(index, QStringLiteral("nope"), QStringLiteral("A"), QStringLiteral("T")),
             QStringLiteral("/by/name.flac"));
}

void TestScrobbleBackfill::matchFoldedIsCaseAndWhitespaceInsensitive()
{
    LibraryIndex index;
    index.byArtistTitle.insert(ScrobbleBackfill::foldedArtistTitleKey(QStringLiteral("The Beatles"), QStringLiteral("Let It Be")),
                               QStringLiteral("/beatles.flac"));
    QCOMPARE(ScrobbleBackfill::matchTrackPath(index, QString(),
                                              QStringLiteral("  the   BEATLES "), QStringLiteral("let it be")),
             QStringLiteral("/beatles.flac"));
}

void TestScrobbleBackfill::matchUnmatchedStaysEmpty()
{
    LibraryIndex index;
    index.byArtistTitle.insert(ScrobbleBackfill::foldedArtistTitleKey(QStringLiteral("A"), QStringLiteral("T")),
                               QStringLiteral("/a.flac"));
    QVERIFY(ScrobbleBackfill::matchTrackPath(index, QStringLiteral("x"),
                                             QStringLiteral("Unknown"), QStringLiteral("Nope")).isEmpty());
}

namespace {

constexpr qint64 collisionTime = 1700000000;

QJsonObject providerRow(const QString &id, qint64 time, QString msid = u"same-recording"_s,
                       int inserted = 1)
{
    QJsonObject row{{"listened_at", time}, {"recording_msid", msid}, {"inserted_at", inserted},
        {"track_metadata", QJsonObject{{"artist_name", "Fixture artist"}, {"track_name", "Fixture track"},
            {"release_name", "Fixture release"}, {"additional_info", QJsonObject{{"token", "discard-this"}}}}}};
    if (!id.isEmpty()) row["listen_id"] = id;
    return row;
}

struct ListenPages {
    QString account = u"first-account"_s;
    bool reverse = false;
    QList<qint64> cursors;
    int outbound = 0;

    QByteArray answer(QByteArray request)
    {
        if (request.startsWith("POST ")) {
            ++outbound;
            return "{}";
        }
        if (request.contains("/validate-token"))
            return QJsonDocument(QJsonObject{{"valid", true}, {"user_name", account}}).toJson();
        if (request.contains("/listen-count")) return R"({"payload":{"count":102}})";
        if (request.contains("/lastfm"))
            return R"({"toptracks":{"@attr":{"page":"1","totalPages":"1"},"track":[
                {"name":"Fixture track","artist":{"name":"Fixture artist"},"playcount":"7"}]}})";
        const QUrl url = QUrl::fromEncoded(request.split(' ').value(1));
        const auto cursor = QUrlQuery(url).queryItemValue(u"max_ts"_s).toLongLong();
        cursors.append(cursor);

        const auto alpha = providerRow(u"alpha"_s, collisionTime);
        auto beta = providerRow(u"beta"_s, collisionTime);
        auto betaMetadata = beta["track_metadata"].toObject();
        betaMetadata["mbid_mapping"] = QJsonObject{{"recording_mbid", QJsonValue::Null}};
        beta["track_metadata"] = betaMetadata;
        const auto anonymous = providerRow({}, collisionTime);
        const auto otherRecording = providerRow({}, collisionTime, u"other-recording"_s);
        auto ambiguous = providerRow({}, collisionTime);
        ambiguous.remove("recording_msid");
        ambiguous.remove("inserted_at");
        QList<QJsonObject> rows;
        if (cursor == 0 && account == u"first-account"_s) {
            for (int n = 0; n < 94; ++n)
                rows.append(providerRow(u"f%1"_s.arg(n), collisionTime + 10));
            rows.append({alpha, beta, anonymous, anonymous, otherRecording, ambiguous});
            if (reverse) std::ranges::reverse(rows);
        } else if (cursor == collisionTime + 1) {
            // The provider may repeat an explicit ID with changed metadata.
            auto changedBeta = beta;
            changedBeta["track_metadata"] = QJsonObject{{"artist_name", "Fixture artist"},
                {"track_name", "Updated title"}};
            auto otherInsertion = anonymous;
            otherInsertion["inserted_at"] = 2.5;
            rows = {otherRecording, beta, anonymous, changedBeta, alpha, ambiguous,
                otherInsertion, providerRow(u"older"_s, collisionTime - 1)};
        } else if (cursor == 0) {
            rows = {alpha};
        }
        QJsonArray array;
        for (const auto &row : rows) array.append(row);
        return QJsonDocument(QJsonObject{{"payload", QJsonObject{{"listens", array}}}}).toJson();
    }
};

bool seedHistoricalImport(const QString &file)
{
    const auto contract = qEnvironmentVariable("MUZAITEN_BACKFILL_CONTRACT");
    QProcess tar;
    tar.start(u"tar"_s, {u"-xOf"_s, contract, u"profiles/org.muzaiten/muzaiten-schema8.sql"_s});
    if (!tar.waitForFinished(5000) || tar.exitStatus() != QProcess::NormalExit || tar.exitCode() != 0) {
        qWarning().noquote() << "Cannot read pinned History 8 fixture" << tar.readAllStandardError();
        return false;
    }
    const auto schema = QString::fromUtf8(tar.readAllStandardOutput()).split(u';');
    if (!QDir().mkpath(QFileInfo(file).absolutePath())) return false;
    const QString connection = u"history-v8-fixture"_s;
    const auto remove = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    auto db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connection);
    db.setDatabaseName(file);
    if (!db.open()) return false;
    QSqlQuery query(db);
    for (const auto &statement : schema) {
        if (!statement.trimmed().isEmpty() && !query.exec(statement)) return false;
    }
    return query.exec(u"INSERT INTO meta VALUES ('schemaVersion','8')"_s)
        && query.exec(u"INSERT INTO imported_listens VALUES (41,'listenbrainz',1700000000,'Fixture track',"
            "'Fixture artist','Old release',NULL,'/synthetic-media/01.flac')"_s);
}

}

void TestScrobbleBackfill::nativeBackfill_data()
{
    QTest::addColumn<bool>("selected");
    QTest::newRow("legacy") << false;
    QTest::newRow("selected") << true;
}

void TestScrobbleBackfill::nativeBackfill()
{
    QFETCH(bool, selected);
    const auto evidence = qEnvironmentVariable("MUZAITEN_BACKFILL_EVIDENCE");
    QTemporaryDir profile(evidence.isEmpty() ? QDir::temp().filePath(u"muzaiten-backfill-XXXXXX"_s)
                                             : QDir(evidence).filePath(u"backfill-XXXXXX"_s));
    QVERIFY(profile.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(profile.path()));
    const auto stores = StoreGeneration::select();
    const auto legacy = stores.history(false).path();
    const auto generation = domain::GenerationId::mint();
    std::optional<domain::HistoryPath> historyPath;
    if (selected) {
        const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
        QVERIFY(pair);
        historyPath = *pair;
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready && *ready);
        bool closed = false;
        owner.close([&] { closed = true; });
        QTRY_VERIFY(closed);
    } else {
        QVERIFY(seedHistoricalImport(legacy));
        if (!evidence.isEmpty()) QVERIFY(QFile::copy(legacy, profile.filePath(u"prior-history8.sqlite"_s)));
        ListenHistoryStore before(legacy, ListenHistoryStore::Access::ReadOnly);
        QVERIFY(before.isOpen());
        QCOMPARE(before.importedListenCount(ListenHistoryStore::ListenBrainz), 1);
    }

    ListenPages pages;
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto *socket = server.nextPendingConnection();
        auto input = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, socket, [&, socket, input] {
            input->append(socket->readAll());
            if (!input->contains("\r\n\r\n")) return;
            const auto body = pages.answer(input->left(input->indexOf("\r\n")));
            socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
    });
    const auto endpoint = u"http://127.0.0.1:%1"_s.arg(server.serverPort());
    const auto setup = [&](AppCore &core) {
        auto *worker = core.m_scrobbleBackfill;
        QMetaObject::invokeMethod(worker, [worker, endpoint] { worker->setEndpoints(endpoint, endpoint + u"/lastfm"_s); });
        core.database()->setSetting(ScrobbleSessions::legacyKey(ScrobbleDestinationConfig::listenBrainzId()),
            u"fixture-backfill-token"_s);
        core.database()->setSetting(u"lastfm.apiKey"_s, u"fixture-key"_s);
        ScrobbleDestinationSet disabled = ScrobbleDestinationConfig::defaults();
        for (auto &destination : disabled.items) destination.enabled = false;
        core.setScrobbleDestinations(disabled);
    };
    const auto start = [&](RuntimeFixture &runtime) {
        if (!runtime.start({}, 10000, selected ? &generation : nullptr)) return false;
        setup(runtime.core());
        return runtime.drain();
    };
    const auto status = [](RuntimeFixture &runtime) { return runtime.core().backfillStatus(); };
    const auto carrierCount = [&] {
        if (!selected) {
            ListenHistoryStore history(legacy, ListenHistoryStore::Access::ReadOnly);
            return history.importedListenCount(ListenHistoryStore::ListenBrainz);
        }
        const auto history = domain::HistoryStore::open(*historyPath);
        return history ? static_cast<int>(history->importedListenCount().value_or(0)) : 0;
    };
    const auto oldRows = selected ? 0 : 1;
    {
        RuntimeFixture runtime;
        QVERIFY2(start(runtime), qPrintable(runtime.startupError()));
        Track track;
        track.path = u"/synthetic-media/01.flac"_s;
        track.parentDir = u"/synthetic-media"_s;
        track.filename = u"01.flac"_s;
        track.albumTitle = u"Fixture release"_s;
        track.title = u"Fixture track"_s;
        track.artistName = u"Fixture artist"_s;
        track.durationMs = 120000;
        if (!selected) {
            auto *library = runtime.core().database();
            QVERIFY2(library->upsertTrack(track), qPrintable(library->lastError()));
        }
        runtime.core().listenTracker()->listenReached(track, collisionTime);
        if (!selected) QVERIFY(runtime.flushHistory());
        QCOMPARE(runtime.core().startBackfill(u"listenbrainz"_s), u"started"_s);
        QTRY_COMPARE(status(runtime).reachedTs, collisionTime + 1);
        QCOMPARE(carrierCount(), 100 + oldRows);
        QVERIFY(runtime.shutdown());
    }
    QCOMPARE(pages.cursors, QList<qint64>{0});

    {
        RuntimeFixture runtime;
        QVERIFY2(start(runtime), qPrintable(runtime.startupError()));
        QCOMPARE(runtime.core().startBackfill(u"listenbrainz"_s), u"started"_s);
        QTRY_VERIFY(!status(runtime).running);
        QCOMPARE(pages.cursors, (QList<qint64>{0, collisionTime + 1, collisionTime - 1}));
        QCOMPARE(status(runtime).inserted, 2);
        QCOMPARE(carrierCount(), 102 + oldRows);

        pages.cursors.clear();
        pages.reverse = true;
        QCOMPARE(runtime.core().resetBackfill(u"listenbrainz"_s), u"reset"_s);
        QCOMPARE(runtime.core().startBackfill(u"listenbrainz"_s), u"started"_s);
        QTRY_VERIFY(!status(runtime).running);
        QCOMPARE(status(runtime).inserted, 0);
        QCOMPARE(pages.cursors, (QList<qint64>{0, collisionTime + 1, collisionTime - 1}));

        pages.cursors.clear();
        pages.account = u"neighbor-account"_s;
        QCOMPARE(runtime.core().startBackfill(u"listenbrainz"_s), u"started"_s);
        QTRY_VERIFY(!status(runtime).running);
        QCOMPARE(pages.cursors, (QList<qint64>{0, collisionTime}));
        QCOMPARE(status(runtime).inserted, 1);
        QCOMPARE(carrierCount(), 103 + oldRows);

        bool ready = false;
        runtime.core().m_scrobbleSessions->store(ScrobbleDestinationConfig::lastFmId(),
            ExtensionSecretBackend::SessionMemory, ScrobbleSessions::secret(u"fixture-session"_s),
            [&](auto result) { ready = result == ScrobbleSessions::Result::Ok; }, {}, u"lastfm-account"_s);
        QTRY_VERIFY(ready);
        QCOMPARE(runtime.core().startBackfill(u"lastfm"_s), u"started"_s);
        QTRY_VERIFY(!status(runtime).running);
        QCOMPARE(carrierCount(), 103 + oldRows);
        QVERIFY(runtime.shutdown());
    }

    QCOMPARE(pages.outbound, 0);
    if (selected) {
        const auto history = domain::HistoryStore::open(*historyPath);
        QVERIFY(history);
        QCOMPARE(history->nativeListenCount().value(), 1u);
        QCOMPARE(history->importedListenCount().value(), 103u);
        QCOMPARE(history->lineages("imported", 10).value().size(), 3u);
        const auto deliveryPath = ScrobbleDeliveryPath{stores.scrobbleDelivery(), QString::fromStdString(generation.text())};
        ScrobbleDeliveryStore delivery(deliveryPath);
        QVERIFY(delivery.isOpen());
        std::size_t rowsAtCollision = 0, aggregates = 0, ambiguousRows = 0, decimalRows = 0, nullRows = 0;
        for (const auto &lineage : history->lineages("imported", 10).value()) {
            aggregates += history->evidenceFor(*lineage.id, "aggregate-count/1", 10).value().size();
            for (const auto &record : history->listens(*lineage.id, 128).value().records) {
                const auto evidenceRows = history->evidenceFor(*record.id, "provider-row/1", 10).value();
                QCOMPARE(evidenceRows.size(), 1u);
                QVERIFY(delivery.deliveries(QString::fromStdString(*record.id)).isEmpty());
                const auto decoded = musicdata::decodeRecord(evidenceRows.front().body);
                const auto *bytes = musicdata::get<musicdata::Bytes>(musicdata::member(decoded, "value"));
                QVERIFY(bytes);
                const auto facts = QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char *>(bytes->data()), bytes->size())).object();
                const auto source = facts["source_row"].toObject();
                QVERIFY(!source.isEmpty());
                QVERIFY(!source.contains("additional_info"));
                if (source["inserted_at"].toDouble() == 2.5) ++decimalRows;
                if (source["recording_mbid"].isNull()) ++nullRows;
                if (!source.contains("recording_msid")) {
                    ++ambiguousRows;
                    QVERIFY(!source.contains("listen_id") && !source.contains("inserted_at"));
                }
                if (source["listened_at"].toInteger() == collisionTime) {
                    ++rowsAtCollision;
                    QCOMPARE(source["track_name"].toString(), u"Fixture track"_s);
                }
            }
        }
        QCOMPARE(rowsAtCollision, 8u);
        QCOMPARE(ambiguousRows, 1u);
        QCOMPARE(decimalRows, 1u);
        QCOMPARE(nullRows, 1u);
        QCOMPARE(aggregates, 1u);
    } else {
        ListenHistoryStore history(legacy, ListenHistoryStore::Access::ReadOnly);
        QVERIFY(history.isOpen());
        QCOMPARE(history.metaValue(u"schemaVersion"_s), u"9"_s);
        QCOMPARE(history.historyRows(10).size(), 1);
        QVERIFY(history.historyRows(10).front().deliveries.isEmpty());
        const auto baseline = history.playcountBaselines(ListenHistoryStore::LastFm);
        QCOMPARE(baseline.size(), 1);
        QCOMPARE(baseline.front().count, 7);
    }
    if (!evidence.isEmpty()) {
        profile.setAutoRemove(false);
        qInfo().noquote() << profile.path();
    }
}

void TestScrobbleBackfill::failedDisconnectResumesInterruptedListenBrainzBackfill()
{
    QTemporaryDir profile;
    QVERIFY(profile.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(profile.path()));

    ListenPages pages;
    bool holdSecondPage = false;
    QList<QPointer<QTcpSocket>> held;
    QList<QByteArray> heldBodies;
    auto releaseHeld = [&] {
        holdSecondPage = false;
        const auto sockets = std::exchange(held, {});
        const auto bodies = std::exchange(heldBodies, {});
        for (qsizetype i = 0; i < sockets.size(); ++i) {
            if (!sockets[i]) continue;
            sockets[i]->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(bodies[i].size()) + "\r\n\r\n" + bodies[i]);
            sockets[i]->flush();
            sockets[i]->disconnectFromHost();
        }
    };

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto *socket = server.nextPendingConnection();
        auto input = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, socket, [&, socket, input] {
            input->append(socket->readAll());
            if (!input->contains("\r\n\r\n")) return;
            const QByteArray firstLine = input->left(input->indexOf("\r\n"));
            const QByteArray body = pages.answer(firstLine);
            if (holdSecondPage && firstLine.contains("max_ts=")) {
                held.append(socket);
                heldBodies.append(body);
                return;
            }
            socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
    });

    const auto endpoint = u"http://127.0.0.1:%1"_s.arg(server.serverPort());
    RuntimeFixture runtime;
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    auto &core = runtime.core();
    auto *worker = core.m_scrobbleBackfill;
    QMetaObject::invokeMethod(worker, [worker, endpoint] {
        worker->setEndpoints(endpoint, endpoint + u"/lastfm"_s);
    }, Qt::BlockingQueuedConnection);
    const auto lbId = ScrobbleDestinationConfig::listenBrainzId();
    core.database()->setSetting(ScrobbleSessions::legacyKey(lbId), u"fixture-backfill-token"_s);
    ScrobbleDestinationSet disabled = ScrobbleDestinationConfig::defaults();
    for (auto &destination : disabled.items) destination.enabled = false;
    core.setScrobbleDestinations(disabled);
    QVERIFY(runtime.drain());

    const QString dbPath = core.databasePath();
    auto execTriggerSql = [&](const QString &sql) {
        const QString conn = u"backfill-route-trigger-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
            db.setDatabaseName(dbPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    // 1. Start multi-page import, hold page 2 so the worker is actively running
    // when a failed disconnect aborts it, and verify automatic recovery completes
    // the remaining pages without any manual resume.
    holdSecondPage = true;
    QCOMPARE(core.startBackfill(u"listenbrainz"_s), u"started"_s);
    QTRY_VERIFY_WITH_TIMEOUT(core.backfillStatus().reachedTs == collisionTime + 1 && !held.isEmpty(), 10000);
    QVERIFY(core.backfillStatus().running);
    QVERIFY(core.canResumeListenBrainzBackfill());
    QCOMPARE(core.listenHistory()->importedListenCount(ListenHistoryStore::ListenBrainz), 100);

    QVERIFY(execTriggerSql(u"CREATE TRIGGER reject_lb_route_insert BEFORE INSERT ON scrobbler_session_routes "
                           "BEGIN SELECT RAISE(ABORT, 'route rejected'); END"_s));
    const auto disconnectResult = std::make_shared<std::optional<ScrobbleSessions::Result>>();
    core.disconnectScrobbleCredential(lbId, [disconnectResult](ScrobbleSessions::Result r) { *disconnectResult = r; });
    QTRY_VERIFY(disconnectResult->has_value());
    QCOMPARE(**disconnectResult, ScrobbleSessions::Result::Unavailable);
    QVERIFY(execTriggerSql(u"DROP TRIGGER reject_lb_route_insert"_s));

    releaseHeld();
    QTRY_VERIFY_WITH_TIMEOUT(!core.backfillStatus().running
                             && core.listenHistory()->importedListenCount(ListenHistoryStore::ListenBrainz) == 102,
                             15000);
    QVERIFY(!core.canResumeListenBrainzBackfill());

    // 2. Explicit user cancellation during failed-disconnect recovery must NOT
    // auto-resume the import.
    pages.cursors.clear();
    QCOMPARE(core.resetBackfill(u"listenbrainz"_s), u"reset"_s);
    core.listenHistory()->setMetaValue(ScrobbleBackfill::OldestTsMetaKey, {});
    holdSecondPage = true;
    QCOMPARE(core.startBackfill(u"listenbrainz"_s), u"started"_s);
    QTRY_VERIFY_WITH_TIMEOUT(core.backfillStatus().reachedTs == collisionTime + 1 && !held.isEmpty(), 10000);

    QVERIFY(execTriggerSql(u"CREATE TRIGGER reject_lb_route_insert BEFORE INSERT ON scrobbler_session_routes "
                           "BEGIN SELECT RAISE(ABORT, 'route rejected'); END"_s));
    const auto secondDisconnect = std::make_shared<std::optional<ScrobbleSessions::Result>>();
    core.disconnectScrobbleCredential(lbId, [secondDisconnect](ScrobbleSessions::Result r) { *secondDisconnect = r; });
    core.cancelBackfill();
    QTRY_VERIFY(secondDisconnect->has_value());
    QCOMPARE(**secondDisconnect, ScrobbleSessions::Result::Unavailable);
    QVERIFY(execTriggerSql(u"DROP TRIGGER reject_lb_route_insert"_s));

    const int cursorsAtCancel = pages.cursors.size();
    releaseHeld();
    QTRY_VERIFY_WITH_TIMEOUT(!core.backfillStatus().running, 10000);
    QVERIFY(!core.canResumeListenBrainzBackfill());
    QTest::qWait(1500);
    QCOMPARE(pages.cursors.size(), cursorsAtCancel);
    QVERIFY(!core.backfillStatus().running);

    QVERIFY(runtime.shutdown());
}

void TestScrobbleBackfill::lastFmCancelDoesNotPoisonListenBrainzAndResetClearsAllMarkers()
{
    QTemporaryDir stateRoot;
    QVERIFY(stateRoot.isValid());
    const QByteArray prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (prevRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", prevRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());

    RuntimeFixture runtime;
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    AppCore &core = runtime.core();
    QVERIFY(core.listenHistory() != nullptr);

    // Seed an interrupted ListenBrainz cursor and ensure CanceledMetaKey is empty.
    QVERIFY(core.listenHistory()->setMetaValue(ScrobbleBackfill::OldestTsMetaKey, QStringLiteral("1700001234")));
    QVERIFY(core.listenHistory()->setMetaValue(ScrobbleBackfill::CanceledMetaKey, {}));

    // Canceling an active Last.fm backfill must NOT write ListenBrainz's CanceledMetaKey.
    core.m_backfillRunning = true;
    core.m_backfillStatus = AppCore::BackfillStatus{};
    core.m_backfillStatus.running = true;
    core.m_backfillStatus.service = ListenHistoryStore::LastFm;
    core.cancelBackfill();
    QCOMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CanceledMetaKey), QString{});

    // Clear simulated running state and test credential-pending visibility & reset guard.
    core.m_backfillRunning = false;
    core.m_backfillStatus.running = false;
    core.m_backfillCredentialPending = true;
    const QJsonObject pendingJobs = core.ipcActiveJobsJson();
    QCOMPARE(pendingJobs.value(QStringLiteral("backfill_running")).toBool(), true);
    QCOMPARE(pendingJobs.value(QStringLiteral("backfill_text")).toString(),
             QStringLiteral("Loading scrobble credentials..."));
    QCOMPARE(core.resetBackfill(QStringLiteral("listenbrainz")), QStringLiteral("already-running"));

    // Canceling while ListenBrainz credential lookup is pending clears pending and marks canceled.
    core.cancelBackfill();
    QVERIFY(!core.m_backfillCredentialPending);
    QCOMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CanceledMetaKey), QStringLiteral("1"));

    // resetBackfill("listenbrainz") must clear CompletedMetaKey, CanceledMetaKey, AND OldestTsMetaKey.
    QVERIFY(core.listenHistory()->setMetaValue(ScrobbleBackfill::CompletedMetaKey, QStringLiteral("1")));
    QCOMPARE(core.resetBackfill(QStringLiteral("listenbrainz")), QStringLiteral("reset"));
    QCOMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CompletedMetaKey), QString{});
    QCOMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CanceledMetaKey), QString{});
    QCOMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::OldestTsMetaKey), QString{});

    QVERIFY(runtime.shutdown());
}

void TestScrobbleBackfill::analysisServiceWaitingAndModelCancel()
{
    QTemporaryDir stateRoot;
    QVERIFY(stateRoot.isValid());
    const QByteArray prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (prevRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", prevRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());

    const QString helperPath = stateRoot.filePath(QStringLiteral("fake-model.sh"));
    {
        QFile f(helperPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("#!/bin/sh\necho '{\"phase\":\"model-download\",\"completed\":50,\"total\":100}'\nsleep 30\n");
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }

    RuntimeFixture runtime;
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    AppCore &core = runtime.core();
    AnalysisService *service = core.analysisService();
    QVERIFY(service != nullptr);
    QSignalSpy statusSpy(service, &AnalysisService::statusChanged);
    QSignalSpy modelFinishedSpy(service, &AnalysisService::semanticModelFinished);

    // 1. Waiting behind index maintenance emits statusChanged on start() and cancel().
    service->setIndexMaintenanceRunning(true);
    service->start(helperPath, 1);
    QVERIFY(service->running());
    QCOMPARE(statusSpy.size(), 1);
    QVERIFY(statusSpy.last().first().value<AnalysisStatus>().running);
    service->cancel();
    QVERIFY(!service->running());
    QCOMPARE(statusSpy.size(), 2);
    QVERIFY(!statusSpy.last().first().value<AnalysisStatus>().running);
    service->setIndexMaintenanceRunning(false);

    // 2. Semantic model download is reflected in running(), status(), and ipcActiveJobsJson(),
    //    and cancel() terminates it cleanly with "Canceling analysis..." feedback.
    statusSpy.clear();
    service->downloadSemanticModel(helperPath, QStringLiteral("audio"));
    QVERIFY(service->running());
    QVERIFY(service->modelRunning());
    QCOMPARE(service->status().phase, QStringLiteral("model-download"));
    QTRY_VERIFY_WITH_TIMEOUT(service->status().progress.value(QStringLiteral("completed")).toInt() == 50, 5000);
    const QJsonObject jobsDuringDownload = core.ipcActiveJobsJson();
    QCOMPARE(jobsDuringDownload.value(QStringLiteral("analysis_running")).toBool(), true);
    QVERIFY(jobsDuringDownload.value(QStringLiteral("analysis_text")).toString().contains(QStringLiteral("Downloading semantic model")));

    service->cancel();
    QVERIFY(service->status().cancelRequested);
    QCOMPARE(core.ipcActiveJobsJson().value(QStringLiteral("analysis_text")).toString(),
             QStringLiteral("Canceling analysis..."));
    QTRY_VERIFY_WITH_TIMEOUT(!service->running() && !service->modelRunning() && modelFinishedSpy.size() == 1, 5000);
    QCOMPARE(modelFinishedSpy.first().first().toString(), QStringLiteral("Semantic model download canceled"));
    QTRY_VERIFY_WITH_TIMEOUT(service->idle(), 5000);
    QVERIFY(runtime.shutdown());
}

void TestScrobbleBackfill::lastFmErrorRedactsApiKeyAndParses4xxJson()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString historyPath = temp.filePath(QStringLiteral("history.sqlite"));
    {
        ListenHistoryStore init(historyPath);
        QVERIFY(init.isOpen());
    }

    const QString secretApiKey = QStringLiteral("SUPER_SECRET_LASTFM_KEY_98765");
    static QStringList capturedLogs;
    capturedLogs.clear();
    const QtMessageHandler previousHandler = qInstallMessageHandler(
        [](QtMsgType, const QMessageLogContext &, const QString &msg) {
            capturedLogs.push_back(msg);
        });
    const auto restoreLogs = qScopeGuard([&] { qInstallMessageHandler(previousHandler); });

    // 1. HTTP 403 with Last.fm JSON error envelope must fail terminally on the
    //    first request with parsed error code/message and never leak api_key.
    {
        int requestCount = 0;
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            auto input = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket, input] {
                input->append(socket->readAll());
                if (!input->contains("\r\n\r\n")) return;
                ++requestCount;
                const QByteArray body = R"({"error":10,"message":"Invalid API key"})";
                socket->write("HTTP/1.1 403 Forbidden\r\nContent-Type: application/json\r\nConnection: close\r\n"
                              "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        ScrobbleBackfill backfill;
        const QString endpoint = QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort());
        backfill.setEndpoints(endpoint, endpoint);
        QSignalSpy failedSpy(&backfill, &ScrobbleBackfill::failed);
        backfill.startLastFmCountSync(secretApiKey, QStringLiteral("testuser"),
                                      StoreFixtureFile::at(historyPath), LibraryIndex{});
        QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);
        QCOMPARE(requestCount, 1);
        const QString errMsg = failedSpy.first().at(1).toString();
        QVERIFY2(errMsg.contains(QStringLiteral("Last.fm error 10")), qPrintable(errMsg));
        QVERIFY2(!errMsg.contains(secretApiKey), qPrintable(errMsg));
        for (const QString &line : capturedLogs) {
            QVERIFY2(!line.contains(secretApiKey), qPrintable(line));
        }
    }

    // 2. HTTP 500 without JSON envelope triggers retry logging that must never
    //    leak api_key into Qt warning logs or UI errors.
    {
        capturedLogs.clear();
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            auto input = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [socket, input] {
                input->append(socket->readAll());
                if (!input->contains("\r\n\r\n")) return;
                socket->write("HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                socket->disconnectFromHost();
            });
        });

        ScrobbleBackfill backfill;
        const QString endpoint = QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort());
        backfill.setEndpoints(endpoint, endpoint);
        QSignalSpy failedSpy(&backfill, &ScrobbleBackfill::failed);
        backfill.startLastFmCountSync(secretApiKey, QStringLiteral("testuser"),
                                      StoreFixtureFile::at(historyPath), LibraryIndex{});
        QTRY_VERIFY_WITH_TIMEOUT(!capturedLogs.isEmpty(), 5000);
        backfill.abort();
        QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);
        for (const QString &line : capturedLogs) {
            QVERIFY2(!line.contains(secretApiKey), qPrintable(line));
            QVERIFY2(!line.contains(QStringLiteral("api_key=")), qPrintable(line));
        }
    }

    // 3. Healthy Last.fm page persists baselines in legacy mode inside one batch.
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            auto input = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [socket, input] {
                input->append(socket->readAll());
                if (!input->contains("\r\n\r\n")) return;
                const QByteArray body = R"({
                    "toptracks": {
                        "@attr": {"page": "1", "totalPages": "1"},
                        "track": [
                            {"name": "Track A", "playcount": "12", "artist": {"name": "Artist A"}},
                            {"name": "Track B", "playcount": "5", "artist": {"name": "Artist B"}}
                        ]
                    }
                })";
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                              "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        ScrobbleBackfill backfill;
        const QString endpoint = QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort());
        backfill.setEndpoints(endpoint, endpoint);
        QSignalSpy finishedSpy(&backfill, &ScrobbleBackfill::finished);
        backfill.startLastFmCountSync(secretApiKey, QStringLiteral("testuser"),
                                      StoreFixtureFile::at(historyPath), LibraryIndex{});
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
        ListenHistoryStore verify(historyPath, ListenHistoryStore::Access::ReadOnly);
        QVERIFY(verify.isOpen());
        QCOMPARE(verify.playcountBaselines(ListenHistoryStore::LastFm).size(), 2);
    }
}

QTEST_GUILESS_MAIN(TestScrobbleBackfill)
#include "test_scrobble_backfill.moc"
