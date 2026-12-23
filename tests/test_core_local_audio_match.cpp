#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include "RuntimeFixture.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <sqlite3.h>
#include <sys/stat.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;

namespace {

// Multi-chord progression over 12s so Chromaprint chroma frames vary strongly over time.
QString melodyExprA()
{
    return u"aevalsrc='0.3*(between(t,0,3)*sin(2*PI*261.63*t)+between(t,3,6)*sin(2*PI*293.66*t)+between(t,6,9)*sin(2*PI*220.00*t)+between(t,9,12)*sin(2*PI*196.00*t))"
           "+0.25*(between(t,0,3)*sin(2*PI*329.63*t)+between(t,3,6)*sin(2*PI*369.99*t)+between(t,6,9)*sin(2*PI*261.63*t)+between(t,9,12)*sin(2*PI*246.94*t))"
           "+0.2*(between(t,0,3)*sin(2*PI*392.00*t)+between(t,3,6)*sin(2*PI*440.00*t)+between(t,6,9)*sin(2*PI*329.63*t)+between(t,9,12)*sin(2*PI*293.66*t))"
           "+0.12*sin(2*PI*523.25*t+2.0*sin(2*PI*1.5*t))':s=48000:d=12"_s;
}

QString melodyExprB()
{
    return u"aevalsrc='0.3*(between(t,0,3)*sin(2*PI*311.13*t)+between(t,3,6)*sin(2*PI*233.08*t)+between(t,6,9)*sin(2*PI*349.23*t)+between(t,9,12)*sin(2*PI*277.18*t))"
           "+0.25*(between(t,0,3)*sin(2*PI*392.00*t)+between(t,3,6)*sin(2*PI*293.66*t)+between(t,6,9)*sin(2*PI*440.00*t)+between(t,9,12)*sin(2*PI*349.23*t))"
           "+0.2*(between(t,0,3)*sin(2*PI*466.16*t)+between(t,3,6)*sin(2*PI*349.23*t)+between(t,6,9)*sin(2*PI*523.25*t)+between(t,9,12)*sin(2*PI*415.30*t))"
           "+0.14*sin(2*PI*622.25*t+1.5*sin(2*PI*3.0*t))':s=48000:d=12"_s;
}

bool renderAudio(const QString &expr, const QString &path, const QStringList &codecArgs,
    const QString &title, const QString &artist, const QString &album,
    const QString &mbid = {}, const QString &trimSeconds = {})
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QStringList args{u"-y"_s, u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s, expr};
    if (!trimSeconds.isEmpty()) {
        args << u"-t"_s << trimSeconds;
    }
    args << u"-ac"_s << u"2"_s << u"-threads"_s << u"1"_s << codecArgs << path;
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, args);
    if (!ffmpeg.waitForFinished(30000) || ffmpeg.exitCode() != 0) {
        qWarning() << "ffmpeg failed:" << ffmpeg.readAllStandardError();
        return false;
    }

    const auto native = QFile::encodeName(path);
    TagLib::FileRef ref(native.constData(), false);
    if (ref.isNull() || !ref.file()) return false;
    TagLib::PropertyMap props;
    if (!title.isEmpty()) props.insert("TITLE", TagLib::String(title.toUtf8().constData(), TagLib::String::UTF8));
    if (!artist.isEmpty()) {
        props.insert("ARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
        props.insert("ALBUMARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    }
    if (!album.isEmpty()) props.insert("ALBUM", TagLib::String(album.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String("1"));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!mbid.isEmpty()) {
        props.insert("MUSICBRAINZ_TRACKID", TagLib::String(mbid.toUtf8().constData(), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    QDir().mkpath(QString::fromStdString(profile.data));
    QDir().mkpath(QString::fromStdString(profile.state));
    QDir().mkpath(QString::fromStdString(profile.cache));
    QDir().mkpath(QString::fromStdString(profile.config));
    ::chmod(profile.data.c_str(), 0700);
    ::chmod(profile.state.c_str(), 0700);
    ::chmod(profile.cache.c_str(), 0700);
    ::chmod(profile.config.c_str(), 0700);
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) return false;
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return QTest::qWaitFor([&] { return stopped; }, 10000);
}

QString coreDbFile(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    return QString::fromStdString(profile.data) + u"/generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s;
}

ScanRoot makeScanRoot(const QString &path)
{
    ScanRoot root;
    root.path = path.toStdString();
    root.name = QFileInfo(path).fileName().toStdString();
    root.scanEnabled = true;
    root.libraryEnabled = true;
    return root;
}

bool awaitScan(RuntimeFixture &fixture, const QString &root)
{
    bool finished = false;
    bool succeeded = false;
    auto conn = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.background) return;
        finished = true;
        succeeded = outcome.error.empty() && !outcome.canceled;
    });
    fixture.core().scanService()->startScan(root.toStdString());
    if (!QTest::qWaitFor([&] { return finished; }, 20000) || !succeeded) return false;
    return QTest::qWaitFor([&] { return fixture.core().scanService()->idle(); }, 20000);
}

domain::CoreResult<domain::CoreCommandOutcome> submitCoreCommand(RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) return std::unexpected(req.error());
    if (!QTest::qWaitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Timed out"});
    }
    return std::move(*out);
}

QString sqlText(const QString &dbPath, const char *sql, const QString &arg = {})
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return {};
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
    const QByteArray utf8 = arg.toUtf8();
    if (!arg.isEmpty()) sqlite3_bind_text(stmt, 1, utf8.constData(), utf8.size(), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) == SQLITE_NULL) return {};
    return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)), sqlite3_column_bytes(stmt, 0));
}

int sqlInt(const QString &dbPath, const char *sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return -1;
    return sqlite3_column_int(stmt, 0);
}

int runTool(const QString &program, const QStringList &args, QByteArray &out, QByteArray &err)
{
    QProcess proc;
    proc.start(program, args);
    if (!proc.waitForFinished(30000)) return -1;
    out = proc.readAllStandardOutput();
    err = proc.readAllStandardError();
    return proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
}

} // namespace

class CoreLocalAudioMatchTest final : public QObject {
    Q_OBJECT

private slots:
    void crossCodecFlacMp3OpusAutoUnifiesAndPropagatesRatings();
    void conflictingMbidAndTrimmedAreCandidateOnlyAndRetractStaysSplit();
    void indexedChromaprintFilterUsesPrimaryKeyLookup();
};

void CoreLocalAudioMatchTest::crossCodecFlacMp3OpusAutoUnifiesAndPropagatesRatings()
{
    const QString ctlBin = QString::fromLocal8Bit(qgetenv("MUZAITEN_BINARY"));
    const QString conformBin = QString::fromLocal8Bit(qgetenv("MDM_CONFORM_BINARY"));
    QVERIFY2(!ctlBin.isEmpty() && QFileInfo::exists(ctlBin), "MUZAITEN_BINARY required");
    QVERIFY2(!conformBin.isEmpty() && QFileInfo::exists(conformBin), "MDM_CONFORM_BINARY required");

    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto prevGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([prevRoot, prevGen] {
        qputenv("MUZAITEN_STATE_ROOT", prevRoot);
        if (prevGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", prevGen);
    });

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString flacPath = root + u"/Album/journey.flac"_s;
    const QString mp3Path = root + u"/Portable/journey.mp3"_s;
    const QString opusPath = root + u"/Mobile/journey.opus"_s;
    const QString distinctPath = root + u"/Other/different.flac"_s;

    QVERIFY(renderAudio(melodyExprA(), flacPath, {u"-c:a"_s, u"flac"_s},
        u"Harmonic Journey"_s, u"Wave Lab"_s, u"Studio LP"_s));
    QVERIFY(renderAudio(melodyExprA(), mp3Path, {u"-c:a"_s, u"libmp3lame"_s, u"-b:a"_s, u"192k"_s},
        u"Harmonic Journey"_s, u"Wave Lab"_s, u"Portable Mix"_s));
    QVERIFY(renderAudio(melodyExprA(), opusPath, {u"-c:a"_s, u"libopus"_s, u"-b:a"_s, u"128k"_s},
        u"Harmonic Journey"_s, QString(), QString()));
    QVERIFY(renderAudio(melodyExprB(), distinctPath, {u"-c:a"_s, u"flac"_s},
        u"Other Theme"_s, u"Different Artist"_s, u"Other LP"_s));

    QString recFlac, recMp3, recOpus, recDistinct, fileFlac, playlistId;
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        QVERIFY(awaitScan(fixture, root));

        recFlac = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"Album/journey.flac"_s);
        recMp3 = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"Portable/journey.mp3"_s);
        recOpus = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"Mobile/journey.opus"_s);
        recDistinct = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"Other/different.flac"_s);
        fileFlac = sqlText(coreDb, R"(SELECT i.public_id FROM ops_file_placement p
            JOIN identity i ON i.rid=p.file_rid WHERE p.relative_path=?1)", u"Album/journey.flac"_s);
        QVERIFY(!recFlac.isEmpty() && !recMp3.isEmpty() && !recOpus.isEmpty() && !recDistinct.isEmpty());
        QVERIFY(recFlac != recMp3 && recFlac != recOpus && recFlac != recDistinct);

        // Seed a playlist so we can export and verify audio-match/1 + chromaprint/1 in MZT.
        auto occBody = md::object();
        md::setMember(occBody, "status", md::stringValue("resolved"));
        md::setMember(occBody, "recording", md::stringValue(recFlac.toStdString()));
        md::setMember(occBody, "bound_to", md::stringValue(fileFlac.toStdString()));
        auto display = md::object();
        md::setMember(display, "title", md::stringValue("Harmonic Journey"));
        md::setMember(display, "artist", md::stringValue("Wave Lab"));
        md::setMember(occBody, "display", std::move(display));
        domain::CreatePlaylist pl;
        pl.name = "Audio Match Export";
        pl.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occBody)});
        const auto created = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), domain::PlaylistCommand{std::move(pl)}, std::nullopt});
        QVERIFY2(created.has_value() && created->playlistId.has_value(),
                 created.has_value() ? "missing playlistId" : created.error().detail.c_str());
        playlistId = QString::fromStdString(*created->playlistId);
        QVERIFY(fixture.shutdown());
    }

    QByteArray out, err;
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"fingerprint"_s, u"--all"_s}, out, err), 0);
    const QJsonObject fpJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(fpJson.value(u"ok"_s).toBool(), out.constData());
    QCOMPARE(fpJson.value(u"admitted"_s).toInt(), 4);
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_chromaprint_index"), 4);
    QVERIFY(sqlInt(coreDb, "SELECT count(*) FROM ops_chromaprint_band") > 40);

    // Sub-linear LSH candidate query finds the cross-codec peers for the FLAC file.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto lsh = store->chromaprintLshCandidates(fileFlac.toStdString());
        QVERIFY(lsh);
        QVERIFY(lsh->size() >= 2);
    }

    // Run local audio match: FLAC + MP3 + Opus auto-unify via reversible same-as while distinct stays separate.
    const int matchRc = runTool(ctlBin, {u"--json"_s, u"identity"_s, u"match"_s, u"--all"_s}, out, err);
    QVERIFY2(matchRc == 0, QByteArray("out=" + out + " err=" + err).constData());
    const QJsonObject matchJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(matchJson.value(u"ok"_s).toBool(), out.constData());
    QVERIFY2(matchJson.value(u"auto_accepted"_s).toInt() >= 2, out.constData());
    QVERIFY(sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='audio-match/1'") >= 2);

    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto gFlac = store->canonical(domain::AliasRelation::SameAs, recFlac.toStdString());
        const auto gMp3 = store->canonical(domain::AliasRelation::SameAs, recMp3.toStdString());
        const auto gOpus = store->canonical(domain::AliasRelation::SameAs, recOpus.toStdString());
        const auto gDist = store->canonical(domain::AliasRelation::SameAs, recDistinct.toStdString());
        QVERIFY(gFlac && gMp3 && gOpus && gDist);
        QCOMPARE(gFlac->canonical, gMp3->canonical);
        QCOMPARE(gFlac->canonical, gOpus->canonical);
        QCOMPARE(gFlac->members.size(), std::size_t(3));
        QCOMPARE(gDist->members.size(), std::size_t(1));
        QVERIFY(gDist->canonical != gFlac->canonical);

        // All 3 matched files remain distinct individually playable sources.
        const auto sources = store->recordingSources(recFlac.toStdString());
        QVERIFY(sources);
        QCOMPARE(sources->size(), std::size_t(3));
    }

    // Rate the FLAC recording 90 -> MP3 & Opus personal views immediately reflect 90.
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto install = store->installation();
        QVERIFY(install);
        domain::EditAnnotation edit{
            install->listener, recFlac.toStdString(), QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{90u}};
        const auto rated = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt});
        QVERIFY(rated.has_value());

        const auto fresh = domain::CoreStore::open(pair->corePath());
        QVERIFY(fresh);
        const std::array<std::string, 3> subjects{recFlac.toStdString(), recMp3.toStdString(), recOpus.toStdString()};
        const auto views = fresh->personalViews(install->listener, subjects);
        QVERIFY(views && views->size() == 3);
        for (const auto &view : *views) {
            QCOMPARE(view.active.score, std::optional<int>(90));
        }
        QVERIFY(fixture.shutdown());
    }

    // Export .mzt and verify mdm-conform --profile muzaiten passes cleanly.
    const QString mztPath = state.filePath(u"audio-match-export.mzt"_s);
    const int expRc = runTool(ctlBin, {u"--json"_s, u"export"_s, u"playlist"_s, playlistId, mztPath}, out, err);
    QVERIFY2(expRc == 0, QByteArray("out=" + out + " err=" + err).constData());
    const int confRc = runTool(conformBin, {u"--profile"_s, u"muzaiten"_s, mztPath}, out, err);
    QVERIFY2(confRc == 0, QByteArray("out=" + out + " err=" + err).constData());
    const QJsonObject confJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(confJson.value(u"format"_s).toString(), u"mzt"_s);
    QCOMPARE(confJson.value(u"diagnostics"_s).toArray().size(), 0);
}

void CoreLocalAudioMatchTest::conflictingMbidAndTrimmedAreCandidateOnlyAndRetractStaysSplit()
{
    const QString ctlBin = QString::fromLocal8Bit(qgetenv("MUZAITEN_BINARY"));
    QVERIFY2(!ctlBin.isEmpty() && QFileInfo::exists(ctlBin), "MUZAITEN_BINARY required");

    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto prevGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([prevRoot, prevGen] {
        qputenv("MUZAITEN_STATE_ROOT", prevRoot);
        if (prevGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", prevGen);
    });

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString mbidA = root + u"/MbidA/track.flac"_s;
    const QString mbidB = root + u"/MbidB/track.mp3"_s;
    const QString trimmed = root + u"/Trimmed/short.mp3"_s;

    // Two files with identical audio but distinct MusicBrainz Recording IDs -> candidate ONLY.
    QVERIFY(renderAudio(melodyExprA(), mbidA, {u"-c:a"_s, u"flac"_s},
        u"Same Melody"_s, u"Wave Lab"_s, u"Release A"_s, u"11111111-2222-4333-8444-555555555555"_s));
    QVERIFY(renderAudio(melodyExprA(), mbidB, {u"-c:a"_s, u"libmp3lame"_s, u"-b:a"_s, u"192k"_s},
        u"Same Melody"_s, u"Wave Lab"_s, u"Release B"_s, u"66666666-7777-4888-8999-aaaaaaaaaaaa"_s));
    // Trimmed 7s excerpt (duration diff 5s > max(3s, 2%)) -> candidate ONLY.
    QVERIFY(renderAudio(melodyExprA(), trimmed, {u"-c:a"_s, u"libmp3lame"_s, u"-b:a"_s, u"192k"_s},
        u"Same Melody"_s, u"Wave Lab"_s, u"Short Edit"_s, {}, u"7"_s));

    QString recA, recB, recTrimmed;
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        QVERIFY(awaitScan(fixture, root));

        recA = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"MbidA/track.flac"_s);
        recB = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"MbidB/track.mp3"_s);
        recTrimmed = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"Trimmed/short.mp3"_s);
        QVERIFY(!recA.isEmpty() && !recB.isEmpty() && !recTrimmed.isEmpty());
        QVERIFY(fixture.shutdown());
    }

    QByteArray out, err;
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"fingerprint"_s, u"--all"_s}, out, err), 0);
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"match"_s, u"--all"_s}, out, err), 0);
    const QJsonObject matchJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(matchJson.value(u"ok"_s).toBool(), out.constData());
    QCOMPARE(matchJson.value(u"auto_accepted"_s).toInt(), 0);
    QVERIFY2(matchJson.value(u"candidates"_s).toInt() >= 2, out.constData());

    // None of the three were auto-merged.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        QCOMPARE(store->canonical(domain::AliasRelation::SameAs, recA.toStdString())->members.size(), std::size_t(1));
        QCOMPARE(store->canonical(domain::AliasRelation::SameAs, recB.toStdString())->members.size(), std::size_t(1));
        QCOMPARE(store->canonical(domain::AliasRelation::SameAs, recTrimmed.toStdString())->members.size(), std::size_t(1));
    }

    // List candidate matches via CLI.
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"matches"_s, u"--state"_s, u"candidate"_s}, out, err), 0);
    const QJsonArray candArr = QJsonDocument::fromJson(out).object().value(u"matches"_s).toArray();
    QVERIFY(candArr.size() >= 2);

    // Operator explicitly accepts (recA, recB) -> unified.
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"accept"_s, recA, recB}, out, err), 0);
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto gA = store->canonical(domain::AliasRelation::SameAs, recA.toStdString());
        const auto gB = store->canonical(domain::AliasRelation::SameAs, recB.toStdString());
        QCOMPARE(gA->canonical, gB->canonical);
        QCOMPARE(gA->members.size(), std::size_t(2));
    }

    // Operator retracts (recA, recB) -> split permanently; subsequent identity match respects retraction.
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"retract"_s, recA, recB}, out, err), 0);
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"match"_s, u"--all"_s}, out, err), 0);
    const QJsonObject rematchJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(rematchJson.value(u"auto_accepted"_s).toInt(), 0);
    QVERIFY(rematchJson.value(u"blocked"_s).toInt() >= 1);
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        QCOMPARE(store->canonical(domain::AliasRelation::SameAs, recA.toStdString())->members.size(), std::size_t(1));
    }
}

void CoreLocalAudioMatchTest::indexedChromaprintFilterUsesPrimaryKeyLookup()
{
    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto prevGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([prevRoot, prevGen] {
        qputenv("MUZAITEN_STATE_ROOT", prevRoot);
        if (prevGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", prevGen);
    });

    QTemporaryDir state;
    QVERIFY(state.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const std::string targetListing = md::TypeId::mint("listing").format();
    const std::string missingListing = md::TypeId::mint("listing").format();
    const std::string targetRecording = md::TypeId::mint("rec").format();
    const std::string targetEvidence = md::TypeId::mint("evid").format();

    {
        sqlite3 *db = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreDb).constData(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
        int persistWal = 1;
        sqlite3_file_control(db, "main", SQLITE_FCNTL_PERSIST_WAL, &persistWal);
        const QScopeGuard closeDb([&] { sqlite3_close(db); });
        QCOMPARE(sqlite3_exec(db, "PRAGMA foreign_keys=OFF; BEGIN IMMEDIATE;", nullptr, nullptr, nullptr), SQLITE_OK);

        sqlite3_stmt *insId = nullptr;
        sqlite3_stmt *insFp = nullptr;
        QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO identity(rid, public_id, required_kind) VALUES (?1, ?2, ?3)",
                                    -1, &insId, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO ops_chromaprint_index(file_rid, evidence_rid, algorithm, duration_ms, frames, fingerprint) "
                                        "VALUES (?1, ?2, 2, 180000, 1400, ?3)", -1, &insFp, nullptr), SQLITE_OK);
        const QScopeGuard finStmts([&] { sqlite3_finalize(insId); sqlite3_finalize(insFp); });

        const QByteArray fillerBlob(4096, '\x5A');
        for (int i = 0; i < 1500; ++i) {
            const sqlite3_int64 fileRid = 10000 + i * 2;
            const sqlite3_int64 evRid = fileRid + 1;
            const std::string fid = md::TypeId::mint("file").format();
            const std::string eid = md::TypeId::mint("evid").format();
            sqlite3_reset(insId);
            sqlite3_bind_int64(insId, 1, fileRid);
            sqlite3_bind_text(insId, 2, fid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insId, 3, "file", -1, SQLITE_STATIC);
            QCOMPARE(sqlite3_step(insId), SQLITE_DONE);

            sqlite3_reset(insId);
            sqlite3_bind_int64(insId, 1, evRid);
            sqlite3_bind_text(insId, 2, eid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insId, 3, "evidence", -1, SQLITE_STATIC);
            QCOMPARE(sqlite3_step(insId), SQLITE_DONE);

            sqlite3_reset(insFp);
            sqlite3_bind_int64(insFp, 1, fileRid);
            sqlite3_bind_int64(insFp, 2, evRid);
            sqlite3_bind_blob(insFp, 3, fillerBlob.constData(), fillerBlob.size(), SQLITE_STATIC);
            QCOMPARE(sqlite3_step(insFp), SQLITE_DONE);
        }

        // Insert one listing linked to a recording with an indexed chromaprint, and one unindexed listing.
        const sqlite3_int64 listRid = 50000;
        const sqlite3_int64 recRid = 50001;
        const sqlite3_int64 evRid = 50002;
        const sqlite3_int64 missRid = 50003;
        auto addId = [&](sqlite3_int64 rid, const std::string &pub, const char *kind) {
            sqlite3_reset(insId);
            sqlite3_bind_int64(insId, 1, rid);
            sqlite3_bind_text(insId, 2, pub.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insId, 3, kind, -1, SQLITE_STATIC);
            QCOMPARE(sqlite3_step(insId), SQLITE_DONE);
        };
        addId(listRid, targetListing, "listing");
        addId(recRid, targetRecording, "recording");
        addId(evRid, targetEvidence, "evidence");
        addId(missRid, missingListing, "listing");

        const QByteArray targetBlob("target-fp-payload");
        sqlite3_reset(insFp);
        sqlite3_bind_int64(insFp, 1, listRid);
        sqlite3_bind_int64(insFp, 2, evRid);
        sqlite3_bind_blob(insFp, 3, targetBlob.constData(), targetBlob.size(), SQLITE_STATIC);
        QCOMPARE(sqlite3_step(insFp), SQLITE_DONE);

        QCOMPARE(sqlite3_exec(db, "INSERT INTO link_key(k, from_rid, relation, to_term, to_rid, state) VALUES (50004, 50000, 'listing-of', 'rec', 50001, 3);",
                              nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_exec(db, "COMMIT; PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr), SQLITE_OK);
    }
    ::chmod(QFile::encodeName(coreDb).constData(), 0600);
    ::chmod(QFile::encodeName(coreDb + u"-wal"_s).constData(), 0600);
    ::chmod(QFile::encodeName(coreDb + u"-shm"_s).constData(), 0600);

    const auto store = domain::CoreStore::open(pair->corePath());
    QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());

    const auto filtered = store->indexedChromaprints(targetListing);
    QVERIFY(filtered.has_value());
    QCOMPARE(filtered->size(), std::size_t(1));
    QCOMPARE(filtered->front().fileId, targetListing);
    QCOMPARE(filtered->front().recordingId, targetRecording);
    QCOMPARE(filtered->front().evidenceId, targetEvidence);

    const auto missingFiltered = store->indexedChromaprints(missingListing);
    QVERIFY(missingFiltered.has_value());
    QVERIFY(missingFiltered->empty());

    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < 20; ++i) {
        const auto present = store->hasIndexedChromaprint(targetListing);
        QVERIFY(present.has_value() && *present);
        const auto absent = store->hasIndexedChromaprint(missingListing);
        QVERIFY(absent.has_value() && !*absent);
    }
    QVERIFY2(timer.elapsed() < 200, qPrintable(QStringLiteral("PK chromaprint probes took %1 ms").arg(timer.elapsed())));
}

QTEST_MAIN(CoreLocalAudioMatchTest)
#include "test_core_local_audio_match.moc"
