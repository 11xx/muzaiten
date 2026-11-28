#include "NavigationFixture.h"
#include "core/AsyncResult.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"
#include "reco/SelectedRadioLibrary.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "runtime/LocalCatalogue.h"
#include "ui/ArtistSidebar.h"
#include "ui/AudioAnalysisData.h"
#include "ui/AudioAnalysisDialogs.h"
#include "ui/FileExplorerView.h"
#include "ui/MusicExplorerView.h"
#include "ui/PlaylistView.h"
#include "ui/QueueScreen.h"
#include "ui/QueueTable.h"
#include "ui/ReadFailureBanner.h"
#include "ui/RightSidebar.h"
#include "ui/SearchView.h"

#include <QAction>
#include <QApplication>
#include <QDataStream>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QPushButton>
#include <QScopeGuard>
#include <QShortcut>
#include <QTableView>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QtTest>
#include <sqlite3.h>
#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;

namespace {

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair,
                                    [&](auto value) { ready = std::move(value); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000)) return false;
    if (!*ready) {
        qWarning().noquote() << QString::fromStdString(ready->error().detail);
        return false;
    }
    bool closed = false;
    owner.close([&] { closed = true; });
    return QTest::qWaitFor([&] { return closed; }, 10000);
}

bool writeTaggedWav(const QString &path, const char *title, const char *artist, const char *album,
                    quint32 sampleRate, quint16 channels, quint16 bitsPerSample, quint8 fillByte = 0x11,
                    const char *mediaTag = nullptr)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) return false;
        QDataStream stream(&file);
        stream.setByteOrder(QDataStream::LittleEndian);
        const quint16 bytesPerSample = static_cast<quint16>(bitsPerSample / 8);
        const quint16 blockAlign = static_cast<quint16>(channels * bytesPerSample);
        const quint32 byteRate = sampleRate * blockAlign;
        const quint32 dataBytes = byteRate;
        stream.writeRawData("RIFF", 4);
        stream << quint32{36 + dataBytes};
        stream.writeRawData("WAVEfmt ", 8);
        stream << quint32{16} << quint16{1} << channels << sampleRate << byteRate << blockAlign << bitsPerSample;
        stream.writeRawData("data", 4);
        stream << dataBytes;
        QByteArray pcm(static_cast<qsizetype>(dataBytes), static_cast<char>(fillByte));
        stream.writeRawData(pcm.constData(), static_cast<qsizetype>(dataBytes));
        if (stream.status() != QDataStream::Ok) return false;
    }
    const auto native = QFile::encodeName(path);
    TagLib::FileRef file(native.constData(), false);
    if (file.isNull()) return false;
    TagLib::PropertyMap tags;
    tags.insert("TITLE", TagLib::String(title));
    tags.insert("ARTIST", TagLib::String(artist));
    tags.insert("ALBUMARTIST", TagLib::String(artist));
    tags.insert("ALBUM", TagLib::String(album));
    tags.insert("TRACKNUMBER", TagLib::String("1/2"));
    if (mediaTag != nullptr && mediaTag[0] != '\0') {
        tags.insert("MEDIA", TagLib::String(mediaTag));
    }
    return file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool awaitScan(NavigationFixture &desktop, const QString &root)
{
    bool finished = false;
    bool succeeded = false;
    QObject request;
    QObject::connect(desktop.client(), &CoreClient::scanFinished, &request, [&](const ScanOutcome &outcome) {
        if (outcome.background) return;
        finished = true;
        succeeded = outcome.error.isEmpty() && !outcome.canceled;
    });
    desktop.client()->post([root](AppCore &core) {
        core.scanService()->startScan(root);
    });
    if (!QTest::qWaitFor([&] { return finished; }, 10000) || !succeeded) return false;
    for (int attempt = 0; attempt < 200; ++attempt) {
        std::optional<Async::Result<bool>> idle;
        desktop.client()->queryValue(&request, [](AppCore &core) { return core.scanService()->idle(); },
            [&](auto result) { idle = std::move(result); });
        if (!QTest::qWaitFor([&] { return idle.has_value(); }, 10000) || !idle->ok()) return false;
        if (*idle->value) return true;
        QTest::qWait(20);
    }
    return false;
}

void writeSchema5Features(const QString &featuresPath, qint64 groupId, const QStringList &paths)
{
    QFile::remove(featuresPath);
    sqlite3 *db = nullptr;
    QCOMPARE(sqlite3_open(QFile::encodeName(featuresPath).constData(), &db), SQLITE_OK);
    const QScopeGuard close([&] { sqlite3_close(db); });
    const char *schema =
        "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
        "INSERT INTO meta VALUES('schema_version', '5');"
        "CREATE TABLE content_groups(id INTEGER PRIMARY KEY);"
        "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok');"
        "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT);";
    QCOMPARE(sqlite3_exec(db, schema, nullptr, nullptr, nullptr), SQLITE_OK);
    auto *groupSql = sqlite3_mprintf("INSERT INTO content_groups(id) VALUES(%lld)", static_cast<long long>(groupId));
    QCOMPARE(sqlite3_exec(db, groupSql, nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_free(groupSql);

    sqlite3_stmt *insertFile = nullptr;
    QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO files(path, content_group_id, status) VALUES(?1, ?2, 'ok')",
                                -1, &insertFile, nullptr), SQLITE_OK);
    const QScopeGuard finalizeFile([&] { sqlite3_finalize(insertFile); });

    sqlite3_stmt *insertSource = nullptr;
    QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) VALUES(?1, ?2, ?3, NULL)",
                                -1, &insertSource, nullptr), SQLITE_OK);
    const QScopeGuard finalizeSource([&] { sqlite3_finalize(insertSource); });

    for (const QString &path : paths) {
        const QByteArray encoded = QFile::encodeName(path);
        sqlite3_bind_text(insertFile, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(insertFile, 2, groupId);
        QCOMPARE(sqlite3_step(insertFile), SQLITE_DONE);
        sqlite3_reset(insertFile);

        const auto source = AnalysisSource::observe(path);
        QVERIFY(source.has_value());
        qint64 budget = AnalysisSource::maxFileBytes;
        const QByteArray version = AnalysisSource::version(*source).toUtf8();
        const QByteArray contentKey = AnalysisSource::contentKey(path, *source, budget).toUtf8();
        QVERIFY(!contentKey.isEmpty());

        sqlite3_bind_text(insertSource, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertSource, 2, version.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertSource, 3, contentKey.constData(), -1, SQLITE_TRANSIENT);
        QCOMPARE(sqlite3_step(insertSource), SQLITE_DONE);
        sqlite3_reset(insertSource);
    }
}

void writeSchema3Features(const QString &featuresPath, qint64 groupId, const QStringList &paths)
{
    QFile::remove(featuresPath);
    sqlite3 *db = nullptr;
    QCOMPARE(sqlite3_open(QFile::encodeName(featuresPath).constData(), &db), SQLITE_OK);
    const QScopeGuard close([&] { sqlite3_close(db); });
    const char *schema =
        "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
        "INSERT INTO meta VALUES('schema_version', '3');"
        "CREATE TABLE content_groups(id INTEGER PRIMARY KEY);"
        "CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
        " content_group_id INTEGER, analyzed_at INTEGER NOT NULL, status TEXT NOT NULL DEFAULT 'ok');";
    QCOMPARE(sqlite3_exec(db, schema, nullptr, nullptr, nullptr), SQLITE_OK);
    auto *groupSql = sqlite3_mprintf("INSERT INTO content_groups(id) VALUES(%lld)", static_cast<long long>(groupId));
    QCOMPARE(sqlite3_exec(db, groupSql, nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_free(groupSql);

    sqlite3_stmt *insertFile = nullptr;
    QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO files(path, mtime, size, content_group_id, analyzed_at, status) VALUES(?1, 1, 1024, ?2, 100, 'ok')",
                                -1, &insertFile, nullptr), SQLITE_OK);
    const QScopeGuard finalizeFile([&] { sqlite3_finalize(insertFile); });
    for (const QString &path : paths) {
        const QByteArray encoded = QFile::encodeName(path);
        sqlite3_bind_text(insertFile, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(insertFile, 2, groupId);
        QCOMPARE(sqlite3_step(insertFile), SQLITE_DONE);
        sqlite3_reset(insertFile);
    }
}

int countLegacyPinRows(const QString &libraryPath)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(libraryPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    const QScopeGuard close([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM content_group_pins", -1, &stmt, nullptr) != SQLITE_OK) {
        return -1;
    }
    const QScopeGuard finalize([&] { sqlite3_finalize(stmt); });
    return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
}

QString legacyPinForGroup(const QString &libraryPath, qint64 groupId)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(libraryPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return {};
    }
    const QScopeGuard close([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT pinned_path FROM content_group_pins WHERE content_group_id = ?1",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        return {};
    }
    const QScopeGuard finalize([&] { sqlite3_finalize(stmt); });
    sqlite3_bind_int64(stmt, 1, groupId);
    if (sqlite3_step(stmt) != SQLITE_ROW) return {};
    const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    return text ? QString::fromUtf8(text) : QString();
}

int findCopyRowByPath(QTableWidget *copiesTable, const QString &path)
{
    for (int row = 0; row < copiesTable->rowCount(); ++row) {
        if (copiesTable->item(row, 5) && copiesTable->item(row, 5)->text() == path) {
            return row;
        }
    }
    return -1;
}

} // namespace

class TestUiRefusalsAndDuplicates final : public QObject {
    Q_OBJECT

private slots:
    void coreDuplicateCopiesLoadPinUnpinAndMovedFileReopen();
    void coreModeRejectsLegacyPinWrites();
    void legacyProfileDuplicateCopiesParity();
    void firstReadRefusalShowsTypedInlineBannerAndRetries();
    void refreshRefusalPreservesConfirmedRowsAcrossViewsAndRetries();
    void supersededRequestDoesNotOverwriteOrFlashError();
    void unrelatedIoAndMalformedFaultsRetainDistinctClassification();
    void failedTrackFlagLoadKeepsPlayWorkingAndShowsUnknownNotFalse();
    void searchTrackFlagRefusalShowsInlineBannerAndRetriesWithoutRebuildingIndex();
    void wiredMusicExplorerTrackRefusalAndDuplicatePinBusyBurst();
};

void TestUiRefusalsAndDuplicates::coreDuplicateCopiesLoadPinUnpinAndMovedFileReopen()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair.has_value());

    const QString lowPath = media.filePath(u"copy-low.wav"_s);
    const QString highPath = media.filePath(u"copy-high.wav"_s);
    // Identical stereo PCM16 payload produces the same AnalysisSource::contentKey
    // across both copies so schema-5 source qualification groups them together;
    // MEDIA=Vinyl vs MEDIA=CD differentiates QualityRank::score.
    QVERIFY(writeTaggedWav(lowPath, "Core Duplicate Song", "Core Artist", "Core Album", 44100, 2, 16, 0x21, "Vinyl"));
    QVERIFY(writeTaggedWav(highPath, "Core Duplicate Song", "Core Artist", "Core Album", 44100, 2, 16, 0x21, "CD"));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    // Seed misleading legacy track and pin rows in library.sqlite to prove Core
    // mode reads neither legacy tracks nor legacy content_group_pins.
    {
        Database legacy(u"seed-misleading-legacy-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(legacy.open(stores.library(false).path()), qPrintable(legacy.lastError()));
        Track staleTrack;
        staleTrack.path = lowPath;
        staleTrack.parentDir = media.path();
        staleTrack.filename = u"copy-low.wav"_s;
        staleTrack.title = u"WRONG LEGACY TITLE"_s;
        staleTrack.artistName = u"WRONG LEGACY ARTIST"_s;
        staleTrack.albumArtistName = u"WRONG LEGACY ARTIST"_s;
        staleTrack.albumTitle = u"WRONG LEGACY ALBUM"_s;
        staleTrack.codec = u"wav"_s;
        QVERIFY(legacy.upsertTrack(staleTrack));
        QVERIFY(legacy.setContentGroupPin(7, lowPath));
    }

    const QString featuresPath = stores.features();
    writeSchema5Features(featuresPath, 7, {lowPath, highPath});

    const auto corePinForPath = [&](const QString &path) -> std::optional<bool> {
        const auto core = domain::CoreStore::open(pair->corePath());
        if (!core) return std::nullopt;
        const auto installation = core->installation();
        if (!installation) return std::nullopt;
        Database cfg(u"read-core-pin-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        if (!cfg.openReadOnly(stores.library(false).path())) return std::nullopt;
        const auto files = SelectedRadioLibrary::read(*core, cfg);
        if (!files) return std::nullopt;
        const auto it = files->constFind(path);
        if (it == files->cend() || !it->track.localFile) return std::nullopt;
        const auto pinned = SelectedRadioLibrary::readFlag(
            *core, *installation, it->track.localFile->id.toStdString(), domain::RadioAnnotation::ContentPin);
        if (!pinned) return std::nullopt;
        return *pinned;
    };

    {
        DuplicateCopiesDialog dialog(desktop.reader(), desktop.writer(), desktop.client(), featuresPath);
        auto *groupsTable = dialog.findChild<QTableWidget *>(u"DuplicateGroupsTable"_s);
        auto *copiesTable = dialog.findChild<QTableWidget *>(u"DuplicateCopiesTable"_s);
        auto *pinButton = dialog.findChild<QPushButton *>(u"DuplicatePinButton"_s);
        auto *unpinButton = dialog.findChild<QPushButton *>(u"DuplicateUnpinButton"_s);
        QVERIFY(groupsTable && copiesTable && pinButton && unpinButton);

        QTRY_COMPARE(groupsTable->rowCount(), 1);
        QTRY_COMPARE(copiesTable->rowCount(), 2);

        // Core metadata (not misleading legacy title/pin) must be displayed.
        const int lowRow = findCopyRowByPath(copiesTable, lowPath);
        const int highRow = findCopyRowByPath(copiesTable, highPath);
        QVERIFY(lowRow >= 0 && highRow >= 0);
        QCOMPARE(copiesTable->item(lowRow, 3)->text(), u"Core Duplicate Song"_s);
        QCOMPARE(copiesTable->item(lowRow, 1)->text(), QString());
        QCOMPARE(copiesTable->item(highRow, 0)->text(), u"Best"_s);
        QCOMPARE(corePinForPath(lowPath), std::optional<bool>{false});
        QCOMPARE(corePinForPath(highPath), std::optional<bool>{false});

        // Pin lowPath via Core owner.
        copiesTable->setCurrentCell(lowRow, 0);
        QVERIFY(pinButton->isEnabled());
        pinButton->click();

        QTRY_VERIFY(corePinForPath(lowPath) == true);
        QTRY_VERIFY([&] {
            const int row = findCopyRowByPath(copiesTable, lowPath);
            return row >= 0 && copiesTable->item(row, 1)->text() == u"Pinned"_s
                && copiesTable->item(row, 0)->text() == u"Best"_s;
        }());
        QCOMPARE(corePinForPath(highPath), std::optional<bool>{false});

        // Unpin group via Core owner.
        unpinButton->click();
        QTRY_VERIFY(corePinForPath(lowPath) == false);
        QTRY_VERIFY([&] {
            const int row = findCopyRowByPath(copiesTable, highPath);
            const int other = findCopyRowByPath(copiesTable, lowPath);
            return row >= 0 && other >= 0
                && copiesTable->item(row, 0)->text() == u"Best"_s
                && copiesTable->item(other, 1)->text().isEmpty();
        }());
        // Legacy pin row remained untouched by Core-mode unpin.
        QCOMPARE(legacyPinForGroup(stores.library(false).path(), 7), lowPath);
    }

    // Move lowPath on disk without updating features.sqlite, rescan into Core,
    // reopen DuplicateCopiesDialog, and confirm content_key resolves the moved
    // copy and pins/unpins it cleanly through Core.
    const QString movedPath = media.filePath(u"moved/copy-low-moved.wav"_s);
    QVERIFY(QDir().mkpath(QFileInfo(movedPath).absolutePath()));
    QVERIFY(QFile::rename(lowPath, movedPath));
    QVERIFY(awaitScan(desktop, media.path()));

    {
        DuplicateCopiesDialog reopened(desktop.reader(), desktop.writer(), desktop.client(), featuresPath);
        auto *groupsTable = reopened.findChild<QTableWidget *>(u"DuplicateGroupsTable"_s);
        auto *copiesTable = reopened.findChild<QTableWidget *>(u"DuplicateCopiesTable"_s);
        auto *pinButton = reopened.findChild<QPushButton *>(u"DuplicatePinButton"_s);
        auto *unpinButton = reopened.findChild<QPushButton *>(u"DuplicateUnpinButton"_s);
        QVERIFY(groupsTable && copiesTable && pinButton && unpinButton);

        QTRY_COMPARE(groupsTable->rowCount(), 1);
        QTRY_COMPARE(copiesTable->rowCount(), 2);
        const int movedRow = findCopyRowByPath(copiesTable, movedPath);
        QVERIFY(movedRow >= 0);
        QCOMPARE(findCopyRowByPath(copiesTable, lowPath), -1);

        copiesTable->setCurrentCell(movedRow, 0);
        pinButton->click();
        QTRY_VERIFY(corePinForPath(movedPath) == true);
        QTRY_VERIFY([&] {
            const int row = findCopyRowByPath(copiesTable, movedPath);
            return row >= 0 && copiesTable->item(row, 1)->text() == u"Pinned"_s
                && copiesTable->item(row, 0)->text() == u"Best"_s;
        }());

        unpinButton->click();
        QTRY_VERIFY(corePinForPath(movedPath) == false);
    }

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::coreModeRejectsLegacyPinWrites()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString a = media.filePath(u"a.wav"_s);
    const QString b = media.filePath(u"b.wav"_s);
    QVERIFY(writeTaggedWav(a, "Track A", "Artist", "Album", 44100, 2, 16, 0x10, "Vinyl"));
    QVERIFY(writeTaggedWav(b, "Track A", "Artist", "Album", 44100, 2, 16, 0x10, "CD"));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    const QString featuresPath = stores.features();
    writeSchema5Features(featuresPath, 11, {a, b});

    // Direct LibraryWriter attempts to write legacy content_group_pins must fail.
    QObject context;
    std::optional<Async::Result<bool>> setWrite;
    desktop.writer()->write(&context, 0, LibraryWriter::Store::Library,
        [a](LibraryWriter::Stores &s, QString &error) {
            if (s.library.setContentGroupPin(11, a)) return true;
            error = s.library.lastError();
            return false;
        }, [&](Async::Result<bool> r) { setWrite = std::move(r); });
    QTRY_VERIFY(setWrite.has_value());
    QVERIFY(!setWrite->ok());
    QVERIFY(setWrite->error.message.contains(u"disabled while Core is active"_s));

    std::optional<Async::Result<bool>> removeWrite;
    desktop.writer()->write(&context, 0, LibraryWriter::Store::Library,
        [](LibraryWriter::Stores &s, QString &error) {
            if (s.library.removeContentGroupPin(11)) return true;
            error = s.library.lastError();
            return false;
        }, [&](Async::Result<bool> r) { removeWrite = std::move(r); });
    QTRY_VERIFY(removeWrite.has_value());
    QVERIFY(!removeWrite->ok());
    QVERIFY(removeWrite->error.message.contains(u"disabled while Core is active"_s));
    QCOMPARE(countLegacyPinRows(stores.library(false).path()), 0);

    // Even if DuplicateCopiesDialog is constructed without a CoreClient while Core
    // is active, clicking Pin/Unpin must refuse visibly and never fall back to legacy.
    DuplicateCopiesDialog dialog(desktop.reader(), desktop.writer(), /*core=*/nullptr, featuresPath);
    auto *copiesTable = dialog.findChild<QTableWidget *>(u"DuplicateCopiesTable"_s);
    auto *pinButton = dialog.findChild<QPushButton *>(u"DuplicatePinButton"_s);
    auto *banner = dialog.findChild<ReadFailureBanner *>();
    QVERIFY(copiesTable && pinButton && banner);
    QTRY_COMPARE(copiesTable->rowCount(), 2);

    pinButton->click();
    QTRY_VERIFY(banner->hasError());
    QVERIFY(banner->messageText().contains(u"Core owner is unavailable"_s));
    QCOMPARE(countLegacyPinRows(stores.library(false).path()), 0);

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::legacyProfileDuplicateCopiesParity()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const QString lowPath = media.filePath(u"legacy-low.mp3"_s);
    const QString highPath = media.filePath(u"legacy-high.flac"_s);

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
    QVERIFY2(desktop.start(), qPrintable(desktop.startupError()));
    QVERIFY(!desktop.reader()->readsLocalCatalogue());

    {
        Track low;
        low.path = lowPath;
        low.parentDir = media.path();
        low.filename = u"legacy-low.mp3"_s;
        low.title = u"Legacy Song"_s;
        low.artistName = low.albumArtistName = u"Legacy Artist"_s;
        low.albumTitle = u"Legacy Album"_s;
        low.codec = u"mp3"_s;
        low.bitrateKbps = 192;

        Track high = low;
        high.path = highPath;
        high.filename = u"legacy-high.flac"_s;
        high.codec = u"flac"_s;
        high.bitDepth = 24;
        high.sampleRateHz = 96000;
        high.bitrateKbps = 0;

        QVERIFY(desktop.core().database()->upsertTrack(low));
        QVERIFY(desktop.core().database()->upsertTrack(high));
    }
    const QString featuresPath = stores.features();
    writeSchema3Features(featuresPath, 21, {lowPath, highPath});

    DuplicateCopiesDialog dialog(desktop.reader(), desktop.writer(), desktop.client(), featuresPath);
    auto *groupsTable = dialog.findChild<QTableWidget *>(u"DuplicateGroupsTable"_s);
    auto *copiesTable = dialog.findChild<QTableWidget *>(u"DuplicateCopiesTable"_s);
    auto *pinButton = dialog.findChild<QPushButton *>(u"DuplicatePinButton"_s);
    auto *unpinButton = dialog.findChild<QPushButton *>(u"DuplicateUnpinButton"_s);
    QVERIFY(groupsTable && copiesTable && pinButton && unpinButton);

    QTRY_COMPARE(groupsTable->rowCount(), 1);
    QTRY_COMPARE(copiesTable->rowCount(), 2);
    const int lowRow = findCopyRowByPath(copiesTable, lowPath);
    const int highRow = findCopyRowByPath(copiesTable, highPath);
    QVERIFY(lowRow >= 0 && highRow >= 0);
    QCOMPARE(copiesTable->item(highRow, 0)->text(), u"Best"_s);

    copiesTable->setCurrentCell(lowRow, 0);
    pinButton->click();
    QTRY_COMPARE(legacyPinForGroup(stores.library(false).path(), 21), lowPath);
    QTRY_VERIFY([&] {
        const int row = findCopyRowByPath(copiesTable, lowPath);
        return row >= 0 && copiesTable->item(row, 1)->text() == u"Pinned"_s;
    }());

    unpinButton->click();
    QTRY_COMPARE(countLegacyPinRows(stores.library(false).path()), 0);

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::firstReadRefusalShowsTypedInlineBannerAndRetries()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString privatePath = media.filePath(u"secret-folder-xyz/private-track-999.wav"_s);
    QVERIFY(writeTaggedWav(privatePath, "Private Title 999", "Secret Artist 999", "Private Album 999", 44100, 2, 16));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    Async::clearDiagnostics();

    // Inject tiny browse memory budget before first UI read.
    auto budgets = desktop.reader()->readBudgets();
    budgets.browseMemoryBytes = 32;
    desktop.reader()->setReadBudgets(budgets);

    desktop.showWindow();
    auto *artists = desktop.window()->findChild<ArtistSidebar *>(u"MainArtistSidebar"_s);
    QVERIFY(artists != nullptr);
    auto *banner = artists->findChild<ReadFailureBanner *>(u"ArtistReadFailureBanner"_s);
    QVERIFY(banner != nullptr);

    QTRY_VERIFY(banner->hasError());
    QVERIFY(banner->isVisible());
    QVERIFY(!banner->isRefreshFailure());
    QCOMPARE(banner->error().kind, Async::ErrorKind::BudgetRefused);
    QCOMPARE(banner->error().operation, u"browse_catalogue"_s);
    QCOMPARE(banner->error().resourceKind, u"memory"_s);
    QCOMPARE(banner->error().unit, u"bytes"_s);
    QCOMPARE(banner->error().budget, std::optional<qint64>{32});
    QVERIFY(banner->error().observed.has_value() && *banner->error().observed > 32);
    QVERIFY(banner->messageText().contains(u"Could not load items"_s));
    QCOMPARE(artists->rowCount(), 0);

    // Diagnostic log captures typed metadata without leaking private paths or tags.
    const auto diagnostics = Async::recentDiagnostics();
    QVERIFY(!diagnostics.isEmpty());
    bool foundBrowseRefusal = false;
    for (const auto &entry : diagnostics) {
        const QString line = Async::formatDiagnosticLine(entry);
        QVERIFY2(!line.contains(u"secret-folder-xyz"_s), qPrintable(line));
        QVERIFY2(!line.contains(u"private-track-999"_s), qPrintable(line));
        QVERIFY2(!line.contains(u"Secret Artist 999"_s), qPrintable(line));
        QVERIFY2(!line.contains(u"Private Title 999"_s), qPrintable(line));
        if (entry.surface == u"artists"_s && entry.kind == Async::ErrorKind::BudgetRefused
            && entry.operation == u"browse_catalogue"_s) {
            foundBrowseRefusal = true;
        }
    }
    QVERIFY(foundBrowseRefusal);

    // Restore budget and click Retry on the inline banner.
    desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
    banner->retryButton()->click();

    QTRY_VERIFY(!banner->hasError());
    QVERIFY(!banner->isVisible());
    QTRY_COMPARE(artists->rowCount(), 1);
    QCOMPARE(artists->currentArtistName(), u"Secret Artist 999"_s);

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::refreshRefusalPreservesConfirmedRowsAcrossViewsAndRetries()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString trackPath = media.filePath(u"dir-one/confirmed.wav"_s);
    QVERIFY(writeTaggedWav(trackPath, "Confirmed Song", "Confirmed Artist", "Confirmed Album", 44100, 2, 16));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    // Create a Core playlist containing the scanned track so PlaylistView has confirmed items.
    {
        const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
        QVERIFY(pair.has_value());
        const auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core.has_value());
        Database cfg(u"playlist-seed-cfg-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY(cfg.openReadOnly(stores.library(false).path()));
        const auto files = SelectedRadioLibrary::read(*core, cfg);
        QVERIFY(files.has_value());
        QVERIFY(files->contains(trackPath));
        const Track scannedTrack = files->value(trackPath).track;

        PlaylistItem item;
        item.titleSnapshot = scannedTrack.title;
        item.artistSnapshot = scannedTrack.artistName;
        item.albumSnapshot = scannedTrack.albumTitle;
        item.durationMs = scannedTrack.durationMs;
        item.recordingId = scannedTrack.localCatalogue->recording;
        item.boundSourceId = scannedTrack.localFile->id;
        item.status = PlaylistItemStatus::Matched;

        domain::CreatePlaylist create;
        create.name = "Confirmed Playlist";
        create.occurrences.push_back(LocalCatalogue::playlistInput(item));
        QString createdId, createError;
        bool createDone = false;
        desktop.client()->submitPlaylist(desktop.client(), domain::PlaylistCommand{std::move(create)},
            [&](QString id, QStringList, QString err) {
                createdId = std::move(id);
                createError = std::move(err);
                createDone = true;
            });
        QTRY_VERIFY(createDone);
        QVERIFY2(createError.isEmpty() && !createdId.isEmpty(), qPrintable(createError));
    }

    desktop.showWindow();

    // 1. ArtistSidebar refresh failure preserves confirmed artists and recovers on Retry.
    auto *artists = desktop.window()->findChild<ArtistSidebar *>(u"MainArtistSidebar"_s);
    QVERIFY(artists != nullptr);
    QTRY_COMPARE(artists->rowCount(), 1);
    auto *artistBanner = artists->findChild<ReadFailureBanner *>(u"ArtistReadFailureBanner"_s);
    QVERIFY(artistBanner != nullptr && !artistBanner->hasError());

    {
        auto small = desktop.reader()->readBudgets();
        small.browseMemoryBytes = 32;
        desktop.reader()->setReadBudgets(small);
        QMetaObject::invokeMethod(desktop.window(), [w = desktop.window()] {
            w->findChild<ArtistSidebar *>(u"MainArtistSidebar"_s)->retryRequested();
        });
        QTRY_VERIFY(artistBanner->hasError());
        QVERIFY(artistBanner->isRefreshFailure());
        QCOMPARE(artistBanner->error().kind, Async::ErrorKind::BudgetRefused);
        QCOMPARE(artists->rowCount(), 1);
        QCOMPARE(artists->currentArtistName(), u"Confirmed Artist"_s);

        desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
        artistBanner->retryButton()->click();
        QTRY_VERIFY(!artistBanner->hasError());
        QCOMPARE(artists->rowCount(), 1);
    }

    // 2. Library FileExplorerView refresh failure preserves confirmed entries and recovers on Retry.
    desktop.window()->showDemoFileExplorer(true, media.filePath(u"dir-one"_s), {});
    FileExplorerView *explorer = nullptr;
    for (auto *view : desktop.window()->findChildren<FileExplorerView *>()) {
        if (view->mode() == FileExplorerMode::Library) {
            explorer = view;
            break;
        }
    }
    QVERIFY(explorer != nullptr);
    auto *explorerBanner = explorer->findChild<ReadFailureBanner *>(u"FileExplorerReadFailureBanner"_s);
    QVERIFY(explorerBanner != nullptr);
    QTRY_VERIFY2(explorer->entryCount() == 1,
                 qPrintable(QStringLiteral("entryCount=%1 dir=%2 hasErr=%3 err=%4")
                                .arg(explorer->entryCount())
                                .arg(explorer->currentDirectory())
                                .arg(explorer->hasLoadError())
                                .arg(explorerBanner->error().message)));
    QVERIFY(!explorerBanner->hasError());

    {
        auto small = desktop.reader()->readBudgets();
        small.directoryMemoryBytes = 32;
        desktop.reader()->setReadBudgets(small);
        emit explorer->retryRequested();

        QTRY_VERIFY(explorerBanner->hasError());
        QVERIFY(explorerBanner->isRefreshFailure());
        QCOMPARE(explorerBanner->error().kind, Async::ErrorKind::BudgetRefused);
        QCOMPARE(explorer->entryCount(), 1);

        desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
        explorerBanner->retryButton()->click();
        QTRY_VERIFY(!explorerBanner->hasError());
        QCOMPARE(explorer->entryCount(), 1);
    }

    // 3. PlaylistView refresh failure preserves confirmed items and recovers on Retry.
    desktop.window()->showDemoPlaylist(u"Confirmed Playlist"_s, {});
    auto *playlists = desktop.window()->findChild<PlaylistView *>();
    QVERIFY(playlists != nullptr);
    auto *itemTable = playlists->findChild<QTableView *>(u"PlaylistItemTable"_s);
    QVERIFY(itemTable != nullptr);
    QTRY_COMPARE(itemTable->model()->rowCount(), 1);
    auto *playlistBanner = playlists->findChild<ReadFailureBanner *>(u"PlaylistReadFailureBanner"_s);
    QVERIFY(playlistBanner != nullptr && !playlistBanner->hasError());

    {
        auto small = desktop.reader()->readBudgets();
        small.playlistMemoryBytes = 16;
        desktop.reader()->setReadBudgets(small);
        playlists->reloadItems();

        QTRY_VERIFY(playlistBanner->hasError());
        QVERIFY(playlistBanner->isRefreshFailure());
        QCOMPARE(playlistBanner->error().kind, Async::ErrorKind::BudgetRefused);
        QCOMPARE(itemTable->model()->rowCount(), 1);

        desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
        playlistBanner->retryButton()->click();
        QTRY_VERIFY(!playlistBanner->hasError());
        QCOMPARE(itemTable->model()->rowCount(), 1);
    }

    // 4. SearchView refresh failure preserves confirmed search results and recovers on Retry.
    {
        SearchView searchView(nullptr, IdleReleaseController::kDefaultIdleMs, desktop.client()->environment().localCatalogue);
        searchView.resize(800, 400);
        searchView.show();
        searchView.ensureIndexLoaded(stores.library(false));
        auto *box = searchView.findChild<QLineEdit *>();
        auto *list = searchView.findChild<QListView *>();
        auto *searchBanner = searchView.findChild<ReadFailureBanner *>(u"SearchReadFailureBanner"_s);
        QVERIFY(box && list && searchBanner);

        box->setText(u"Confirmed"_s);
        QTRY_COMPARE(list->model()->rowCount(), 1);
        QVERIFY(!searchBanner->hasError());

        // Refining a non-empty query must keep visible results until the new
        // result set swaps in rather than flashing empty on keystroke.
        box->setText(u"Confirm"_s);
        QCOMPARE(list->model()->rowCount(), 1);
        QTRY_COMPARE(list->model()->rowCount(), 1);

        searchView.setSearchReadBudgets(128 * 1024 * 1024, 0);
        searchView.forceRefresh();

        QTRY_VERIFY(searchBanner->hasError());
        QVERIFY(searchBanner->isRefreshFailure());
        QCOMPARE(searchBanner->error().kind, Async::ErrorKind::BudgetRefused);
        QCOMPARE(searchBanner->error().operation, u"search_index"_s);
        QCOMPARE(list->model()->rowCount(), 1);

        searchView.setSearchReadBudgets(128 * 1024 * 1024, 300000);
        searchBanner->retryButton()->click();
        QTRY_VERIFY(!searchBanner->hasError());
        QCOMPARE(list->model()->rowCount(), 1);
    }

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::supersededRequestDoesNotOverwriteOrFlashError()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString dirA = media.filePath(u"dir-a"_s);
    const QString dirB = media.filePath(u"dir-b"_s);
    QVERIFY(writeTaggedWav(QDir(dirA).filePath(u"a1.wav"_s), "A1", "Artist A", "Album A", 44100, 2, 16));
    QVERIFY(writeTaggedWav(QDir(dirB).filePath(u"b1.wav"_s), "B1", "Artist B", "Album B", 44100, 2, 16));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    // Issue a directory read that would be refused under a tiny budget, then
    // immediately supersede it with a second revision under a normal budget.
    QObject context;
    std::optional<Async::Result<LibraryReader::DirectoryRows>> firstResult;
    std::optional<Async::Result<LibraryReader::DirectoryRows>> secondResult;

    auto small = desktop.reader()->readBudgets();
    small.directoryMemoryBytes = 16;
    desktop.reader()->setReadBudgets(small);
    desktop.reader()->localDirectory(&context, 1, dirA, [&](auto r) { firstResult = std::move(r); });

    desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
    desktop.reader()->localDirectory(&context, 2, dirB, [&](auto r) { secondResult = std::move(r); });

    QTRY_VERIFY(firstResult.has_value() && secondResult.has_value());
    QVERIFY(firstResult->status == Async::Status::Superseded || firstResult->status == Async::Status::Failed);
    QVERIFY(secondResult->ok());
    QCOMPARE(secondResult->value->tracks.size(), 1);
    QCOMPARE(secondResult->value->tracks.front().title, u"B1"_s);

    // At the MusicExplorerView boundary, a superseded/failed callback for a
    // previously expanded album must never flash an error banner or overwrite
    // the newly expanded album.
    MusicExplorerView explorer;
    explorer.resize(700, 500);
    explorer.show();
    Album albumA;
    albumA.albumArtistName = u"Artist"_s;
    albumA.title = u"Album A"_s;
    Album albumB;
    albumB.albumArtistName = u"Artist"_s;
    albumB.title = u"Album B"_s;

    std::function<void(Async::Result<QVector<Track>>)> heldCallbackA;
    explorer.setTrackResultProvider([&](const Album &album, QObject *, std::function<void(Async::Result<QVector<Track>>)> done) {
        if (album.title == u"Album A"_s) {
            heldCallbackA = std::move(done);
            return;
        }
        Track t;
        t.path = QDir(dirB).filePath(u"b1.wav"_s);
        t.title = u"B1"_s;
        t.artistName = u"Artist"_s;
        t.albumTitle = u"Album B"_s;
        Async::Result<QVector<Track>> ok;
        ok.status = Async::Status::Ok;
        ok.value = QVector<Track>{t};
        done(std::move(ok));
    });
    explorer.setAlbums({albumA, albumB});
    explorer.selectAlbumTitle(u"Album A"_s, false);
    QVERIFY(static_cast<bool>(heldCallbackA));

    // Switch to Album B before Album A replies.
    explorer.selectAlbumTitle(u"Album B"_s, false);
    QCOMPARE(explorer.trackRowCount(), 1);
    QVERIFY(!explorer.hasTrackLoadError());

    // Now deliver a late BudgetRefused failure for stale Album A.
    Async::Result<QVector<Track>> staleFailure;
    staleFailure.status = Async::Status::Failed;
    staleFailure.error = {u"budget_refused"_s, u"Late refusal"_s, Async::ErrorKind::BudgetRefused, u"tracks"_s};
    heldCallbackA(std::move(staleFailure));

    // Album B rows remain untouched and no error banner flashes.
    QCOMPARE(explorer.expandedAlbumTitle(), u"Album B"_s);
    QCOMPARE(explorer.trackRowCount(), 1);
    QVERIFY(!explorer.hasTrackLoadError());

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::unrelatedIoAndMalformedFaultsRetainDistinctClassification()
{
    // Verify typed classification distinctions.
    const auto busy = Async::errorFromCore({domain::CoreErrorCode::Busy, "database is locked"}, u"test"_s);
    QCOMPARE(busy.kind, Async::ErrorKind::Busy);

    const auto diskFull = Async::errorFromCore({domain::CoreErrorCode::ResourceRefused, "database or disk is full"}, u"test"_s);
    QCOMPARE(diskFull.kind, Async::ErrorKind::DiskSpace);

    const auto budget = Async::errorFromCore({domain::CoreErrorCode::ResourceRefused, "catalogue exceeds memory limit"}, u"test"_s);
    QCOMPARE(budget.kind, Async::ErrorKind::BudgetRefused);

    const auto malformed = Async::errorFromCore({domain::CoreErrorCode::UnknownSchema, "unsupported schema"}, u"test"_s);
    QCOMPARE(malformed.kind, Async::ErrorKind::MalformedData);

    const auto cancelled = Async::errorFromCore({domain::CoreErrorCode::Cancelled, "cancelled"}, u"test"_s);
    QCOMPARE(cancelled.kind, Async::ErrorKind::Cancelled);

    const auto ioFault = Async::errorFromCore({domain::CoreErrorCode::Storage, "disk I/O error"}, u"test"_s);
    QCOMPARE(ioFault.kind, Async::ErrorKind::IoFault);
    QVERIFY(ioFault.kind != Async::ErrorKind::BudgetRefused);

    // End-to-end corrupt store read through LibraryReader retains MalformedData
    // (never misclassified as BudgetRefused).
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair.has_value());

    {
        Database lib(u"init-lib-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY(lib.open(stores.library(false).path()));
    }

    // Corrupt the Core SQLite header bytes on disk.
    {
        QString coreDbFile;
        const QString genText = QString::fromStdString(generation.text());
        QDirIterator it(state.path(), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString candidate = it.next();
            if (candidate.contains(genText) && QFileInfo(candidate).fileName().contains(u"core"_s)
                && candidate.endsWith(u".sqlite"_s)) {
                coreDbFile = candidate;
                break;
            }
        }
        QVERIFY2(!coreDbFile.isEmpty(), "Could not locate generated Core sqlite file");
        QFile corruptFile(coreDbFile);
        QVERIFY(corruptFile.open(QIODevice::ReadWrite));
        QCOMPARE(corruptFile.write(QByteArray(128, 'X')), 128);
        corruptFile.flush();
    }

    LibraryReader::Paths paths;
    paths.library = stores.library(false);
    paths.selectedHistory = std::make_shared<domain::HistoryPath>(*pair);
    auto catalogue = std::make_shared<domain::CorePath>(pair->corePath());
    LibraryReader reader(paths, catalogue, nullptr);

    QObject ctx;
    std::optional<Async::Result<LibraryReader::CatalogueRows>> readResult;
    reader.localCatalogue(&ctx, 1, {LibraryReader::CatalogueQuery::Page::Artists},
        [&](Async::Result<LibraryReader::CatalogueRows> r) { readResult = std::move(r); });
    QTRY_VERIFY(readResult.has_value());
    QCOMPARE(readResult->status, Async::Status::Failed);
    QVERIFY(readResult->error.kind == Async::ErrorKind::MalformedData
            || readResult->error.kind == Async::ErrorKind::IoFault);
    QVERIFY(readResult->error.kind != Async::ErrorKind::BudgetRefused);
    QVERIFY(readResult->error.kind != Async::ErrorKind::Busy);

    bool stopped = false;
    QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
    reader.stop();
    QTRY_VERIFY(stopped);
}

void TestUiRefusalsAndDuplicates::failedTrackFlagLoadKeepsPlayWorkingAndShowsUnknownNotFalse()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString trackPath = media.filePath(u"flagged-song.wav"_s);
    QVERIFY(writeTaggedWav(trackPath, "Flagged Song", "Flag Artist", "Flag Album", 44100, 2, 16));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    // Set never_radio = true on the track in Core.
    bool setFlagOk = false;
    desktop.client()->queryValue(desktop.client(), [trackPath](AppCore &core) {
        return core.setTrackFlagForSong(trackPath, u"never_radio"_s, true);
    }, [&](Async::Result<bool> r) {
        if (r.ok()) setFlagOk = *r.value;
    });
    QTRY_VERIFY(setFlagOk);

    // Inject zero-entry track-flag budget BEFORE queueing the track so the
    // queue's track-flag load refuses cleanly.
    auto small = desktop.reader()->readBudgets();
    small.trackFlagEntries = 0;
    desktop.reader()->setReadBudgets(small);

    desktop.showWindow();
    desktop.window()->showDemoQueue({});
    auto *queueScreen = desktop.window()->findChild<QueueScreen *>();
    QVERIFY(queueScreen != nullptr);
    auto *queueView = queueScreen->findChild<QTableView *>();
    auto *banner = queueScreen->findChild<ReadFailureBanner *>(u"QueueAnnotationFailureBanner"_s);
    QVERIFY(queueView && banner);

    Track queued;
    {
        const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
        QVERIFY(pair.has_value());
        const auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core.has_value());
        Database cfg(u"queue-seed-cfg-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY(cfg.openReadOnly(stores.library(false).path()));
        const auto files = SelectedRadioLibrary::read(*core, cfg);
        QVERIFY(files.has_value());
        QVERIFY(files->contains(trackPath));
        queued = files->value(trackPath).track;
    }
    desktop.client()->player()->resetQueue({queued});

    QTRY_VERIFY(banner->hasError());
    QCOMPARE(banner->error().kind, Async::ErrorKind::BudgetRefused);
    QCOMPARE(banner->error().operation, u"track_flags"_s);

    struct MenuSnapshot {
        bool playPresent = false;
        bool playEnabled = false;
        QString neverRadioText;
        bool neverRadioCheckable = false;
        bool neverRadioChecked = false;
        QString neverRadioState;
        QString noLearnText;
        bool noLearnCheckable = false;
        QString noLearnState;
    };
    const auto inspectRow0Menu = [&](bool triggerPlay) -> MenuSnapshot {
        MenuSnapshot snap;
        QRect rect;
        for (int col = 0; col < queueView->model()->columnCount() && !rect.isValid(); ++col) {
            rect = queueView->visualRect(queueView->model()->index(0, col));
        }
        if (!rect.isValid()) return snap;
        QTimer::singleShot(0, queueView, [&snap, triggerPlay] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            QAction *playAction = nullptr;
            for (QAction *action : menu->actions()) {
                if (action->text() == u"Play"_s) {
                    snap.playPresent = true;
                    snap.playEnabled = action->isEnabled();
                    playAction = action;
                } else if (action->text().startsWith(u"Never play on radio"_s)) {
                    snap.neverRadioText = action->text();
                    snap.neverRadioCheckable = action->isCheckable();
                    snap.neverRadioChecked = action->isChecked();
                    snap.neverRadioState = action->property("flagState").toString();
                } else if (action->text().startsWith(u"Don't learn from this"_s)) {
                    snap.noLearnText = action->text();
                    snap.noLearnCheckable = action->isCheckable();
                    snap.noLearnState = action->property("flagState").toString();
                }
            }
            if (triggerPlay && playAction) {
                playAction->trigger();
            }
            menu->close();
        });
        queueView->customContextMenuRequested(rect.center());
        return snap;
    };

    // Unknown flags must NOT be presented as confirmed false, and Play must work.
    const MenuSnapshot failedSnap = inspectRow0Menu(/*triggerPlay=*/true);
    QVERIFY(failedSnap.playPresent);
    QVERIFY(failedSnap.playEnabled);
    QCOMPARE(failedSnap.neverRadioText, u"Never play on radio (unknown)"_s);
    QVERIFY(!failedSnap.neverRadioCheckable);
    QCOMPARE(failedSnap.neverRadioState, u"unknown"_s);
    QCOMPARE(failedSnap.noLearnText, u"Don't learn from this (unknown)"_s);
    QVERIFY(!failedSnap.noLearnCheckable);
    QCOMPARE(failedSnap.noLearnState, u"unknown"_s);

    // Confirm Play actually engaged playback without being blocked by the flag refusal.
    QTRY_COMPARE(desktop.client()->player()->queueIndex(), 0);
    QTRY_COMPARE(desktop.client()->player()->currentTrack().path, trackPath);

    // Restore track-flag budget and click Retry on the queue banner.
    desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
    banner->retryButton()->click();

    QTRY_VERIFY(!banner->hasError());
    const MenuSnapshot recoveredSnap = inspectRow0Menu(/*triggerPlay=*/false);
    QCOMPARE(recoveredSnap.neverRadioText, u"Never play on radio"_s);
    QVERIFY(recoveredSnap.neverRadioCheckable);
    QVERIFY(recoveredSnap.neverRadioChecked);
    QCOMPARE(recoveredSnap.neverRadioState, u"true"_s);
    QCOMPARE(recoveredSnap.noLearnText, u"Don't learn from this"_s);
    QVERIFY(recoveredSnap.noLearnCheckable);
    QCOMPARE(recoveredSnap.noLearnState, u"false"_s);

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::searchTrackFlagRefusalShowsInlineBannerAndRetriesWithoutRebuildingIndex()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString trackPath = media.filePath(u"search-flagged.wav"_s);
    QVERIFY(writeTaggedWav(trackPath, "Search Flagged Song", "Search Artist", "Search Album", 44100, 2, 16));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    bool setFlagOk = false;
    desktop.client()->queryValue(desktop.client(), [trackPath](AppCore &core) {
        return core.setTrackFlagForSong(trackPath, u"never_radio"_s, true);
    }, [&](Async::Result<bool> r) {
        if (r.ok()) setFlagOk = *r.value;
    });
    QTRY_VERIFY(setFlagOk);

    desktop.showWindow();
    bool switchedToSearch = false;
    for (auto *shortcut : desktop.window()->findChildren<QShortcut *>()) {
        if (shortcut->key() == QKeySequence(u"4"_s) && shortcut->isEnabled()) {
            shortcut->activated();
            switchedToSearch = true;
            break;
        }
    }
    QVERIFY(switchedToSearch);

    auto *searchView = desktop.window()->findChild<SearchView *>();
    QVERIFY(searchView != nullptr);
    auto *box = searchView->findChild<QLineEdit *>();
    auto *list = searchView->findChild<QListView *>();
    auto *indexBanner = searchView->findChild<ReadFailureBanner *>(u"SearchReadFailureBanner"_s);
    auto *annotationBanner = searchView->findChild<ReadFailureBanner *>(u"SearchAnnotationFailureBanner"_s);
    QVERIFY(box && list && indexBanner && annotationBanner);

    // Wait for the search index to load cleanly, then inject a track_flags refusal.
    QTRY_VERIFY(!indexBanner->hasError());
    auto small = desktop.reader()->readBudgets();
    small.trackFlagEntries = 0;
    desktop.reader()->setReadBudgets(small);

    box->setText(u"Search Flagged"_s);
    QTRY_COMPARE(list->model()->rowCount(), 1);
    QTRY_VERIFY(annotationBanner->hasError());
    QVERIFY(annotationBanner->isVisible());
    QVERIFY(!indexBanner->hasError());
    QVERIFY(searchView->hasAnnotationLoadError());
    QCOMPARE(annotationBanner->error().kind, Async::ErrorKind::BudgetRefused);
    QCOMPARE(annotationBanner->error().operation, u"track_flags"_s);
    QCOMPARE(list->model()->rowCount(), 1);

    struct MenuSnapshot {
        QString neverRadioText;
        bool neverRadioCheckable = false;
        bool neverRadioChecked = false;
        QString neverRadioState;
        QString noLearnText;
        bool noLearnCheckable = false;
        QString noLearnState;
    };
    const auto inspectRow0Menu = [&]() -> MenuSnapshot {
        MenuSnapshot snap;
        const QRect rect = list->visualRect(list->model()->index(0, 0));
        if (!rect.isValid()) return snap;
        QTimer::singleShot(0, list, [&snap] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (QAction *action : menu->actions()) {
                if (action->text().startsWith(u"Never play on radio"_s)) {
                    snap.neverRadioText = action->text();
                    snap.neverRadioCheckable = action->isCheckable();
                    snap.neverRadioChecked = action->isChecked();
                    snap.neverRadioState = action->property("flagState").toString();
                } else if (action->text().startsWith(u"Don't learn from this"_s)) {
                    snap.noLearnText = action->text();
                    snap.noLearnCheckable = action->isCheckable();
                    snap.noLearnState = action->property("flagState").toString();
                }
            }
            menu->close();
        });
        list->customContextMenuRequested(rect.center());
        return snap;
    };

    const MenuSnapshot refusedSnap = inspectRow0Menu();
    QCOMPARE(refusedSnap.neverRadioText, u"Never play on radio (unknown)"_s);
    QVERIFY(!refusedSnap.neverRadioCheckable);
    QCOMPARE(refusedSnap.neverRadioState, u"unknown"_s);
    QCOMPARE(refusedSnap.noLearnText, u"Don't learn from this (unknown)"_s);
    QVERIFY(!refusedSnap.noLearnCheckable);
    QCOMPARE(refusedSnap.noLearnState, u"unknown"_s);

    // Retry must reload only the track_flags annotations while preserving the
    // confirmed results and never rebuilding or resetting the search index.
    QSignalSpy modelResetSpy(list->model(), &QAbstractItemModel::modelReset);
    desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
    annotationBanner->retryButton()->click();

    QTRY_VERIFY(!annotationBanner->hasError());
    QVERIFY(!annotationBanner->isVisible());
    QVERIFY(!searchView->hasAnnotationLoadError());
    QCOMPARE(list->model()->rowCount(), 1);
    QCOMPARE(modelResetSpy.count(), 0);

    const MenuSnapshot recoveredSnap = inspectRow0Menu();
    QCOMPARE(recoveredSnap.neverRadioText, u"Never play on radio"_s);
    QVERIFY(recoveredSnap.neverRadioCheckable);
    QVERIFY(recoveredSnap.neverRadioChecked);
    QCOMPARE(recoveredSnap.neverRadioState, u"true"_s);
    QCOMPARE(recoveredSnap.noLearnText, u"Don't learn from this"_s);
    QVERIFY(recoveredSnap.noLearnCheckable);
    QCOMPARE(recoveredSnap.noLearnState, u"false"_s);

    // Clearing the query clears any active annotation banner too.
    desktop.reader()->setReadBudgets(small);
    box->setText(u"Flagged"_s);
    QTRY_COMPARE(list->model()->rowCount(), 1);
    QTRY_VERIFY(annotationBanner->hasError());
    box->clear();
    QTRY_COMPARE(list->model()->rowCount(), 0);
    QTRY_VERIFY(!annotationBanner->hasError());
    QVERIFY(!annotationBanner->isVisible());

    QVERIFY(desktop.shutdown());
}

void TestUiRefusalsAndDuplicates::wiredMusicExplorerTrackRefusalAndDuplicatePinBusyBurst()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const QString copyA = media.filePath(u"a.wav"_s);
    const QString copyB = media.filePath(u"b.wav"_s);
    QVERIFY(writeTaggedWav(copyA, "Track One", "Explorer Artist", "Explorer Album", 44100, 2, 16, 0x31, "Vinyl"));
    QVERIFY(writeTaggedWav(copyB, "Track One", "Explorer Artist", "Explorer Album", 44100, 2, 16, 0x31, "CD"));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(awaitScan(desktop, media.path()));

    const QString featuresPath = stores.features();
    writeSchema5Features(featuresPath, 19, {copyA, copyB});

    desktop.showWindow();
    auto *artists = desktop.window()->findChild<ArtistSidebar *>(u"MainArtistSidebar"_s);
    QVERIFY(artists != nullptr);
    QTRY_COMPARE(artists->rowCount(), 1);

    // Switch to Music Explorer through MainWindow's wired shortcut so the real
    // MainWindow::ensureMusicExplorerView track result provider is exercised.
    bool triggered = false;
    for (auto *shortcut : desktop.window()->findChildren<QShortcut *>()) {
        if (shortcut->key() == QKeySequence(u"2"_s) && shortcut->isEnabled()) {
            shortcut->activated();
            triggered = true;
            break;
        }
    }
    QVERIFY(triggered);
    auto *explorer = desktop.window()->findChild<MusicExplorerView *>();
    QVERIFY(explorer != nullptr);
    QTRY_COMPARE(explorer->rowCount(), 1);

    auto *trackBanner = explorer->findChild<ReadFailureBanner *>(u"MusicExplorerTrackFailureBanner"_s);
    QVERIFY(trackBanner != nullptr);

    // Shrink the directory/track-list memory budget so the wired localCatalogue
    // track read fails with BudgetRefused instead of throwing bad_function_call.
    auto small = desktop.reader()->readBudgets();
    small.directoryMemoryBytes = 16;
    desktop.reader()->setReadBudgets(small);

    explorer->setCurrentRow(0);
    explorer->expandCurrentAlbum(false);
    QTRY_VERIFY(trackBanner->hasError());
    QCOMPARE(trackBanner->error().kind, Async::ErrorKind::BudgetRefused);
    QCOMPARE(explorer->trackRowCount(), 0);

    // Restore budgets and recover via the inline Retry button.
    desktop.reader()->setReadBudgets(LibraryReader::ReadBudgets{});
    trackBanner->retryButton()->click();
    QTRY_VERIFY(!trackBanner->hasError());
    QTRY_VERIFY(explorer->trackRowCount() >= 1);

    // Trigger rapid pin bursts exceeding DomainCoordinator::maxPending (16) so
    // any synchronous Busy rejection in AppCore::editContentGroupPin delivers
    // its reply cleanly without invoking a moved-from callback.
    constexpr int burstCount = 24;
    int completed = 0;
    int succeeded = 0;
    QObject requester;
    for (int i = 0; i < burstCount; ++i) {
        const QString target = (i % 2 == 0) ? copyA : copyB;
        desktop.client()->editContentGroupPin(&requester, 19, target,
            [&](Async::Result<bool> result) {
                ++completed;
                if (result.ok() && *result.value) ++succeeded;
            });
    }
    QTRY_COMPARE_WITH_TIMEOUT(completed, burstCount, 15000);
    QVERIFY(succeeded >= 1);

    QVERIFY(desktop.shutdown());
}

QTEST_MAIN(TestUiRefusalsAndDuplicates)

#include "test_ui_refusals_and_duplicates.moc"
