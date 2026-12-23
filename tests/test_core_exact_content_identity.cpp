#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalFileBinding.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include "RuntimeFixture.h"

#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace binding = muzaiten::domain::binding;
namespace md = muzaiten::musicdata;

namespace {

bool writeSineFlac(const QString &path, int freqHz, const QString &title, const QString &artist,
    const QString &album, const QString &trackNumber, const QString &date = {})
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, {u"-y"_s, u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
        u"-i"_s, QStringLiteral("sine=frequency=%1:sample_rate=44100:duration=0.4").arg(freqHz),
        u"-ac"_s, u"2"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, path});
    if (!ffmpeg.waitForFinished(15000) || ffmpeg.exitCode() != 0) return false;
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
    if (!trackNumber.isEmpty()) props.insert("TRACKNUMBER", TagLib::String(trackNumber.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!date.isEmpty()) props.insert("DATE", TagLib::String(date.toUtf8().constData(), TagLib::String::UTF8));
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

bool writeSilentWav(const QString &path)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    constexpr quint32 rate = 44100;
    constexpr quint32 bytes = rate * 4 / 2;
    stream.writeRawData("RIFF", 4);
    stream << quint32{36 + bytes};
    stream.writeRawData("WAVEfmt ", 8);
    stream << quint32{16} << quint16{1} << quint16{2} << rate << quint32{rate * 4} << quint16{4} << quint16{16};
    stream.writeRawData("data", 4);
    stream << bytes;
    stream.writeRawData(QByteArray(bytes, '\0').constData(), bytes);
    return stream.status() == QDataStream::Ok;
}

bool writeFlacWithZeroMd5(const QString &srcPath, const QString &dstPath)
{
    QFile in(srcPath);
    if (!in.open(QIODevice::ReadOnly)) return false;
    QByteArray bytes = in.readAll();
    if (bytes.size() < 42 || bytes.left(4) != "fLaC") return false;
    for (int i = 26; i < 42; ++i) bytes[i] = '\0';
    if (!QDir().mkpath(QFileInfo(dstPath).absolutePath())) return false;
    QFile out(dstPath);
    return out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size();
}

bool writeLargeFlacOver32MiB(const QString &dstPath, const QString &title, const QString &artist,
    const QString &album, const QString &trackNumber, const QString &date)
{
    if (!QDir().mkpath(QFileInfo(dstPath).absolutePath())) return false;
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, {u"-y"_s, u"-v"_s, u"error"_s,
        u"-f"_s, u"lavfi"_s, u"-i"_s, u"anoisesrc=r=96000:d=100:s=1"_s,
        u"-f"_s, u"lavfi"_s, u"-i"_s, u"anoisesrc=r=96000:d=100:s=2"_s,
        u"-filter_complex"_s, u"amerge=inputs=2"_s, u"-ac"_s, u"2"_s,
        u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, u"-compression_level"_s, u"0"_s, dstPath});
    if (!ffmpeg.waitForFinished(30000) || ffmpeg.exitCode() != 0) return false;
    const auto native = QFile::encodeName(dstPath);
    TagLib::FileRef ref(native.constData(), false);
    if (ref.isNull() || !ref.file()) return false;
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(title.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ALBUMARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ALBUM", TagLib::String(album.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String(trackNumber.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("DISCNUMBER", TagLib::String("1"));
    props.insert("DATE", TagLib::String(date.toUtf8().constData(), TagLib::String::UTF8));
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

bool submitCoreCommand(RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) {
        qWarning() << "submit rejected:" << QString::fromStdString(req.error().detail);
        return false;
    }
    if (!QTest::qWaitFor([&] { return out.has_value(); }, 10000)) return false;
    if (!out->has_value()) {
        qWarning() << "command failed:" << QString::fromStdString(out->error().detail);
        return false;
    }
    return true;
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

int sqlInt(const QString &dbPath, const char *sql, const QString &arg = {})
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
    const QByteArray utf8 = arg.toUtf8();
    if (!arg.isEmpty()) sqlite3_bind_text(stmt, 1, utf8.constData(), utf8.size(), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_ROW) return -1;
    return sqlite3_column_int(stmt, 0);
}

} // namespace

class CoreExactContentIdentityTest final : public QObject {
    Q_OBJECT

private slots:
    void flacStreamInfoMd5ParserAndZeroGuard();
    void largeFlacMoveAbove32MiB();
    void duplicateLosslessCopiesAutoUnifyAndRetract();
    void zeroMd5AndSilenceDoNotMerge();
};

void CoreExactContentIdentityTest::flacStreamInfoMd5ParserAndZeroGuard()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString flac = temp.filePath(u"tone.flac"_s);
    QVERIFY(writeSineFlac(flac, 440, u"Tone"_s, u"Artist"_s, u"Album"_s, u"1"_s));

    const auto readProof = [](const QString &path) -> std::optional<binding::ContentMatch> {
        const QByteArray native = QFile::encodeName(path);
        const int fd = ::open(native.constData(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return {};
        const QScopeGuard closeFd([&] { ::close(fd); });
        struct stat st{};
        if (::fstat(fd, &st) != 0) return {};
        return binding::FileContentProof::readFlacStreamInfoMd5(fd, static_cast<std::uint64_t>(st.st_size));
    };

    const auto match = readProof(flac);
    QVERIFY(match.has_value());
    QCOMPARE(match->basis, binding::ContentBasis::FlacStreamInfoMd5);
    QCOMPARE(match->sha256.size(), std::size_t(32));
    QCOMPARE(match->sampleRate, std::uint32_t(44100));
    QCOMPARE(match->channels, std::uint16_t(2));
    QCOMPARE(match->bitDepth, std::uint16_t(16));
    QVERIFY(match->frames > 0);
    QVERIFY(!binding::FileContentProof::isZeroMd5(match->sha256, match->frames * match->channels * 2));

    // Leading ID3v2 header must be skipped transparently.
    const QString id3Flac = temp.filePath(u"id3-prefixed.flac"_s);
    {
        QFile in(flac), out(id3Flac);
        QVERIFY(in.open(QIODevice::ReadOnly) && out.open(QIODevice::WriteOnly));
        QByteArray id3(20, '\0');
        id3[0] = 'I'; id3[1] = 'D'; id3[2] = '3'; id3[3] = 3; id3[9] = 10;
        QCOMPARE(out.write(id3), id3.size());
        const QByteArray payload = in.readAll();
        QCOMPARE(out.write(payload), payload.size());
    }
    const auto id3Match = readProof(id3Flac);
    QVERIFY(id3Match.has_value());
    QCOMPARE(*id3Match, *match);

    // Zeroed MD5 must be rejected.
    const QString zeroMd5 = temp.filePath(u"zero-md5.flac"_s);
    QVERIFY(writeFlacWithZeroMd5(flac, zeroMd5));
    QVERIFY(!readProof(zeroMd5).has_value());

    // Silent WAV guard detects digital silence accurately.
    const QString silent = temp.filePath(u"silent.wav"_s);
    QVERIFY(writeSilentWav(silent));
    QVERIFY(binding::FileContentProof::isSilentWaveFile(QFile::encodeName(silent).toStdString()));
    QVERIFY(!binding::FileContentProof::isSilentWaveFile(QFile::encodeName(flac).toStdString()));
}

void CoreExactContentIdentityTest::largeFlacMoveAbove32MiB()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString original = root + u"/Original/hi-res.flac"_s;
    QVERIFY(writeLargeFlacOver32MiB(original, u"HiRes Track"_s, u"Big Band"_s, u"HiRes LP"_s, u"1"_s, u"2025"_s));
    QVERIFY(QFileInfo(original).size() > qint64(binding::maxLocalBindingBytes));

    RuntimeFixture fixture;
    QVERIFY(fixture.start({}, 10000, &generation));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    QVERIFY(awaitScan(fixture, root));

    // >32 MiB FLAC has whole IS NULL but ops_binding_audio_proof populated with flac-streaminfo-md5.
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_content WHERE whole IS NULL"), 1);
    QCOMPARE(sqlText(coreDb, "SELECT audio_basis FROM ops_binding_audio_proof"), u"flac-streaminfo-md5"_s);
    const QString recBefore = sqlText(coreDb, "SELECT recording FROM ops_file_capture");
    QVERIFY(!recBefore.isEmpty());

    // Rate the recording 80/100 before moving the >32 MiB FLAC.
    {
        auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto install = store->installation();
        QVERIFY(install);
        domain::EditAnnotation edit{
            install->listener, recBefore.toStdString(), QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{80u}};
        QVERIFY(submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt}));
    }

    // Move the >32 MiB FLAC to a new directory and rescan.
    const QString moved = root + u"/Moved/hi-res-renamed.flac"_s;
    QVERIFY(QDir().mkpath(QFileInfo(moved).absolutePath()));
    QVERIFY(QFile::rename(original, moved));
    QVERIFY(awaitScan(fixture, root));

    // Verify local-move/1 bound the moved file to the original recording and rating survived.
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_source WHERE rule='org.muzaiten.local-move/1' AND target=?1", recBefore), 1);
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto install = store->installation();
        QVERIFY(install);
        const std::array<std::string, 1> subjects{recBefore.toStdString()};
        const auto views = store->personalViews(install->listener, subjects);
        QVERIFY(views && !views->empty() && views->front().active.score == 80);
    }

    QVERIFY(fixture.shutdown());
}

void CoreExactContentIdentityTest::duplicateLosslessCopiesAutoUnifyAndRetract()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString copyA = root + u"/Album/01.flac"_s;
    const QString copyB = root + u"/Compilation/05.flac"_s;
    const QString conflictTitle = root + u"/Other/09.flac"_s;
    QVERIFY(writeSineFlac(copyA, 659, u"Shared Song"_s, u"The Artist"_s, u"Studio Album"_s, u"1"_s, u"2024"_s));
    QVERIFY(QDir().mkpath(QFileInfo(copyB).absolutePath()));
    QVERIFY(QFile::copy(copyA, copyB));
    // Retag copyB so whole-file SHA-256 differs (different album/track) while FLAC STREAMINFO MD5 matches.
    {
        TagLib::FileRef ref(QFile::encodeName(copyB).constData(), false);
        QVERIFY(!ref.isNull() && ref.file());
        auto props = ref.file()->properties();
        props.replace("ALBUM", TagLib::String("Greatest Hits"));
        props.replace("TRACKNUMBER", TagLib::String("5"));
        QVERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }
    // Same audio bytes, conflicting TITLE -> must NOT auto-merge.
    QVERIFY(QDir().mkpath(QFileInfo(conflictTitle).absolutePath()));
    QVERIFY(QFile::copy(copyA, conflictTitle));
    {
        TagLib::FileRef ref(QFile::encodeName(conflictTitle).constData(), false);
        QVERIFY(!ref.isNull() && ref.file());
        auto props = ref.file()->properties();
        props.replace("TITLE", TagLib::String("Different Track Name"));
        QVERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }

    RuntimeFixture fixture;
    QVERIFY(fixture.start({}, 10000, &generation));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    QVERIFY(awaitScan(fixture, root));

    const QString recA = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
        JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path='Album/01.flac')");
    const QString recB = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
        JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path='Compilation/05.flac')");
    const QString recConflict = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
        JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path='Other/09.flac')");
    QVERIFY(!recA.isEmpty() && !recB.isEmpty() && !recConflict.isEmpty());
    QVERIFY(recA != recB && recA != recConflict);

    // copyA and copyB automatically unified via reversible org.muzaiten.local-content-match/1 same-as link.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto groupA = store->canonical(domain::AliasRelation::SameAs, recA.toStdString());
        const auto groupB = store->canonical(domain::AliasRelation::SameAs, recB.toStdString());
        const auto groupC = store->canonical(domain::AliasRelation::SameAs, recConflict.toStdString());
        QVERIFY(groupA && groupB && groupC);
        QCOMPARE(groupA->canonical, groupB->canonical);
        QCOMPARE(groupA->members.size(), std::size_t(2));
        QCOMPARE(groupC->members.size(), std::size_t(1));
        QVERIFY(groupC->canonical != groupA->canonical);
    }
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_revision WHERE rule='org.muzaiten.local-content-match/1'"), 1);

    // Rating copyA immediately applies to copyB's personal view, while both files remain distinct playable placements.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto install = store->installation();
        QVERIFY(install);
        domain::EditAnnotation edit{
            install->listener, recA.toStdString(), QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{90u}};
        QVERIFY(submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt}));

        const auto freshStore = domain::CoreStore::open(pair->corePath());
        QVERIFY(freshStore);
        const std::array<std::string, 2> subjects{recA.toStdString(), recB.toStdString()};
        const auto views = freshStore->personalViews(install->listener, subjects);
        QVERIFY(views && views->size() == 2);
        QCOMPARE(views->at(0).active.score, std::optional<int>(90));
        QCOMPARE(views->at(1).active.score, std::optional<int>(90));
    }
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_file_placement WHERE present=1"), 3);

    // Human retraction permanently splits the pair and subsequent scans do not re-link it.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto install = store->installation();
        QVERIFY(install);
        const std::string recAStr = recA.toStdString();
        const std::string recBStr = recB.toStdString();
        const auto [first, second] = std::minmax(recAStr, recBStr);
        const domain::LinkKey key{first, "same-as", domain::EntityTarget{second}};
        const auto heads = store->linkHeads(key);
        QVERIFY(heads && heads->state == domain::LinkState::Accepted && !heads->heads.ids.empty());
        auto body = md::object();
        md::setMember(body, "id", md::stringValue(md::TypeId::mint("link").format()));
        md::setMember(body, "origin", md::stringValue(install->writerOrigin));
        md::setMember(body, "from", md::stringValue(first));
        md::setMember(body, "relation", md::stringValue("same-as"));
        md::setMember(body, "to", md::stringValue(second));
        md::setMember(body, "state", md::stringValue("retracted"));
        md::setMember(body, "at", md::Value{static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch())});
        md::Value::Array parents;
        for (const auto &pid : heads->heads.ids) parents.push_back(md::stringValue(pid));
        md::setMember(body, "supersedes", md::Value{std::move(parents)});
        const auto raw = md::encodeRecord(body);
        domain::AdmitCatalogue batch;
        batch.carrier = md::Carrier::Mlb;
        batch.origin = install->writerOrigin;
        batch.records.push_back({md::RecordKind::Link, raw});
        QVERIFY(submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("link").format(), std::move(batch), std::nullopt}));
    }
    QVERIFY(awaitScan(fixture, root));
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto groupA = store->canonical(domain::AliasRelation::SameAs, recA.toStdString());
        QVERIFY(groupA);
        QCOMPARE(groupA->members.size(), std::size_t(1));
    }

    QVERIFY(fixture.shutdown());
}

void CoreExactContentIdentityTest::zeroMd5AndSilenceDoNotMerge()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString base = media.filePath(u"base.flac"_s);
    QVERIFY(writeSineFlac(base, 784, u"Same"_s, u"Band"_s, u"LP"_s, u"1"_s));
    const QString zeroA = root + u"/ZeroA/01.flac"_s;
    const QString zeroB = root + u"/ZeroB/01.flac"_s;
    QVERIFY(writeFlacWithZeroMd5(base, zeroA));
    QVERIFY(writeFlacWithZeroMd5(base, zeroB));
    // Change album on zeroB so whole-file SHA-256 differs; zero MD5 must NOT match as audio proof.
    {
        TagLib::FileRef ref(QFile::encodeName(zeroB).constData(), false);
        QVERIFY(!ref.isNull() && ref.file());
        auto props = ref.file()->properties();
        props.replace("ALBUM", TagLib::String("LP 2"));
        QVERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }
    // Two identical pure-silence WAVs must NOT merge even though whole-file SHA-256 matches.
    QVERIFY(writeSilentWav(root + u"/Silence/01.wav"_s));
    QVERIFY(writeSilentWav(root + u"/Silence/02.wav"_s));

    RuntimeFixture fixture;
    QVERIFY(fixture.start({}, 10000, &generation));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    QVERIFY(awaitScan(fixture, root));

    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_revision WHERE rule='org.muzaiten.local-content-match/1'"), 0);
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_audio_proof WHERE audio_basis='flac-streaminfo-md5'"), 0);
    QVERIFY(fixture.shutdown());
}

QTEST_MAIN(CoreExactContentIdentityTest)
#include "test_core_exact_content_identity.moc"
