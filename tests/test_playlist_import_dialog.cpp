#include "StoreFixtureFile.h"
#include "db/Database.h"
#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistImportWorker.h"
#include "playlist/PlaylistMatchIndex.h"
#include "playlist/PlaylistParseWorker.h"
#include "playlist/import/YouTubeImport.h"

#include <QDialog>
#include <QCheckBox>
#include <QComboBox>
#include <QHash>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QLabel>
#include <QTableWidget>
#include <QThread>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <thread>

#define private public
#include "ui/PlaylistImportDialog.h"
#undef private

namespace {

struct WorkerGate {
    QSemaphore entered;
    QSemaphore release;
};

std::shared_ptr<WorkerGate> delayParser(PlaylistImportDialog &dialog)
{
    dialog.ensureParser();
    auto gate = std::make_shared<WorkerGate>();
    QMetaObject::invokeMethod(dialog.m_parser, [gate]() {
        gate->entered.release();
        gate->release.tryAcquire(1, 5000);
    }, Qt::QueuedConnection);
    return gate;
}

void compareEntries(const QVector<PlaylistImport::ImportEntry> &actual,
                    const QVector<PlaylistImport::ImportEntry> &expected)
{
    QCOMPARE(actual.size(), expected.size());
    for (qsizetype i = 0; i < actual.size(); ++i) {
        const auto &a = actual.at(i);
        const auto &e = expected.at(i);
        QCOMPARE(a.rawLine, e.rawLine);
        QCOMPARE(a.title, e.title);
        QCOMPARE(a.artist, e.artist);
        QCOMPARE(a.album, e.album);
        QCOMPARE(a.directPath, e.directPath);
        QCOMPARE(a.durationMs, e.durationMs);
        QCOMPARE(a.addedAt, e.addedAt);
        QCOMPARE(a.externalId, e.externalId);
        QCOMPARE(a.comment, e.comment);
    }
}

} // namespace

class TestPlaylistImportDialog : public QObject {
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> m_root;
    QString m_dbPath;

    QString fixture(const QString &name, const QString &text)
    {
        const QString path = m_root->filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(text.toUtf8()) < 0) {
            return {};
        }
        return path;
    }

private slots:
    void init()
    {
        const QString parent = QDir::current().filePath(QStringLiteral("agent-state"));
        QVERIFY(QDir().mkpath(parent));
        m_root = std::make_unique<QTemporaryDir>(parent + QStringLiteral("/playlist-dialog-XXXXXX"));
        QVERIFY(m_root->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_root->path().toUtf8());
        m_dbPath = m_root->filePath(QStringLiteral("library.sqlite"));
        Database db(QStringLiteral("playlist-dialog-test"));
        QVERIFY(db.open(m_dbPath));
        Track track;
        track.path = m_root->filePath(QStringLiteral("first.flac"));
        track.parentDir = m_root->path();
        track.filename = QStringLiteral("first.flac");
        track.title = QStringLiteral("First Song");
        track.artistName = QStringLiteral("Fixture Artist");
        track.albumArtistName = track.artistName;
        track.albumTitle = QStringLiteral("Fixture Album");
        track.durationMs = 123000;
        QVERIFY(db.upsertTrack(track));
    }

    void unchangedLoadReusesEntriesAndHeader()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        const QString text = QStringLiteral(
            "{\"playlist\":{\"name\":\"Source\",\"comment\":\"fixture\"}}\n"
            "{\"title\":\"First Song\",\"artist\":\"Fixture Artist\",\"album\":\"Album\","
            "\"durationMs\":123000,\"addedAt\":1604954896,\"externalId\":\"fixture:1\",\"comment\":\"note\"}\n"
            "{\"title\":\"Unknown Song\"}\n");
        dialog.loadPath(fixture(QStringLiteral("playlist.jsonl"), text));
        QTRY_VERIFY(dialog.m_cacheValid);
        QCOMPARE(dialog.m_cachedParse.format, PlaylistImport::Format::Jsonl);
        QCOMPARE(dialog.m_cachedParse.entries.size(), 2);
        const auto expected = dialog.m_cachedParse.entries;
        QSignalSpy parses(dialog.m_parser, &PlaylistParseWorker::parsed);
        auto gate = delayParser(dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(parses.count(), 0);
        QVector<PlaylistImport::ImportEntry> actual;
        for (const auto &match : dialog.results()) actual.append(match.entry);
        compareEntries(actual, expected);
        QCOMPARE(dialog.results().first().outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(dialog.results().last().outcome.decision, PlaylistMatcher::Decision::Pending);
        QCOMPARE(dialog.header().name, QStringLiteral("Source"));
        QCOMPARE(dialog.header().comment, QStringLiteral("fixture"));
        QCOMPARE(dialog.m_preview->rowCount(), 2);
        gate->release.release();
    }

    void editedTextUsesEditorSnapshotAndNewFormat()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.loadPath(fixture(QStringLiteral("source.jsonl"), QStringLiteral(
            "{\"playlist\":{\"name\":\"Old\"}}\n{\"title\":\"Old Song\"}\n")));
        QTRY_VERIFY(dialog.m_cacheValid);
        dialog.m_input->setPlainText(QStringLiteral(
            "title,artist,album,duration_ms,path\r\n"
            "\"First\u00a0Song\",Fixture Artist,Album,123000,\n"
            "Unknown Song,Other Artist,,,\n"));
        QVERIFY(!dialog.m_cacheValid);
        const auto expected = PlaylistImport::parse(dialog.m_input->toPlainText());
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.m_cachedParse.format, PlaylistImport::Format::Csv);
        QVERIFY(!dialog.header().present);
        QVector<PlaylistImport::ImportEntry> actual;
        for (const auto &match : dialog.results()) actual.append(match.entry);
        compareEntries(actual, expected);
    }

    void delayedParseKeepsHeartbeatAndNewestMatch()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        auto gate = delayParser(dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        int heartbeats = 0;
        QTimer timer;
        timer.setInterval(1);
        connect(&timer, &QTimer::timeout, this, [&]() { ++heartbeats; });
        timer.start();
        dialog.m_input->setPlainText(QStringLiteral("Fixture Artist - Old Song"));
        dialog.runMatch();
        const auto cancelled = dialog.m_cancelled;
        QTRY_VERIFY_WITH_TIMEOUT(heartbeats >= 3, 500);
        QVERIFY(!dialog.m_addButton->isEnabled());
        dialog.m_input->setPlainText(QStringLiteral("Fixture Artist - First Song"));
        QVERIFY(cancelled->load());
        dialog.runMatch();
        gate->release.release();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.results().size(), 1);
        QCOMPARE(dialog.results().first().entry.title, QStringLiteral("First Song"));
    }

    void newerFileAndEditRejectLateResults()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        auto gate = delayParser(dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        dialog.loadPath(fixture(QStringLiteral("old.m3u"), QStringLiteral("#EXTM3U\nold.flac\n")));
        const quint64 oldGeneration = dialog.m_generation;
        const auto oldCancellation = dialog.m_cancelled;
        dialog.loadPath(fixture(QStringLiteral("new.txt"), QStringLiteral("Fixture Artist - First Song\n")));
        QVERIFY(oldCancellation->load());
        emit dialog.m_parser->fileRead(oldGeneration, QStringLiteral("Stale file"), {}, {});
        emit dialog.m_parser->parsed(oldGeneration, {});
        gate->release.release();
        QTRY_VERIFY(dialog.m_cacheValid);
        QCOMPARE(dialog.m_input->toPlainText(), QStringLiteral("Fixture Artist - First Song\n"));
        auto editGate = delayParser(dialog);
        QVERIFY(editGate->entered.tryAcquire(1, 5000));
        dialog.loadPath(fixture(QStringLiteral("again.txt"), QStringLiteral("Old file")));
        dialog.m_input->setPlainText(QStringLiteral("User edit"));
        editGate->release.release();
        QTest::qWait(50);
        QCOMPARE(dialog.m_input->toPlainText(), QStringLiteral("User edit"));
        QVERIFY(!dialog.m_cacheValid);
    }

    void fetchResultSupersedesLoadWithoutNetwork()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        auto gate = delayParser(dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        dialog.loadPath(fixture(QStringLiteral("old.txt"), QStringLiteral("Old file")));
        const quint64 oldGeneration = dialog.m_generation;
        dialog.ensureFetcher();
        dialog.cancelRequest();
        dialog.m_fetchGeneration = dialog.m_generation;
        QVector<PlaylistImport::ImportEntry> entries{PlaylistImport::parseLine(QStringLiteral("Fixture Artist - First Song"))};
        entries.first().externalId = QStringLiteral("fixture-id");
        emit dialog.m_fetcher->finished(entries, QStringLiteral("Fetched fixture"));
        const QString fetched = dialog.m_input->toPlainText();
        emit dialog.m_parser->fileRead(oldGeneration, QStringLiteral("Stale load"), {}, {});
        gate->release.release();
        QTest::qWait(50);
        QCOMPARE(dialog.m_input->toPlainText(), fetched);
        QVERIFY(fetched.startsWith(QStringLiteral("#EXTM3U")));
        dialog.m_input->setPlainText(QStringLiteral("Latest edit"));
        emit dialog.m_fetcher->finished(entries, QStringLiteral("Stale fetch"));
        QCOMPARE(dialog.m_input->toPlainText(), QStringLiteral("Latest edit"));
    }

    void closeAndDestructionCancelPendingParse()
    {
        auto dialog = std::make_unique<PlaylistImportDialog>(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        auto gate = delayParser(*dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        dialog->m_input->setPlainText(QStringLiteral("Fixture Artist - First Song"));
        dialog->runMatch();
        const auto cancelled = dialog->m_cancelled;
        dialog->reject();
        QVERIFY(cancelled->load());
        emit dialog->m_parser->parsed(dialog->m_generation, {});
        QCoreApplication::processEvents();
        QVERIFY(!dialog->m_cacheValid);
        QPointer<QThread> thread = dialog->m_parseThread;
        dialog.reset();
        QVERIFY(thread != nullptr); // destruction does not wait for the blocked worker
        gate->release.release();
        QTRY_VERIFY(thread == nullptr);
    }

    // Teardown completes only after a destroyed dialog's blocked job retires.
    void retiredJobsDrainBeforeTeardown()
    {
        auto dialog = std::make_unique<PlaylistImportDialog>(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        auto gate = delayParser(*dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        QPointer<QThread> thread = dialog->m_parseThread;
        dialog.reset();
        QVERIFY(thread != nullptr);
        QVERIFY(thread->isRunning());
        bool drained = false;
        PlaylistImportDialog::shutdownJobs(this, [&] { drained = true; });
        QVERIFY(!drained);
        gate->release.release();
        QTRY_VERIFY(drained);
        QVERIFY(thread == nullptr);
    }

    // Matching reads the library without creating or migrating it: a missing
    // library database is reported instead of being created empty.
    void matchingNeverCreatesTheLibrary()
    {
        const QString missingDir = m_root->filePath(QStringLiteral("missing"));
        const QString missing = missingDir + QStringLiteral("/library.sqlite");
        PlaylistImportDialog dialog(StoreFixtureFile::at(missing), QStringLiteral("Test"));
        dialog.m_input->setPlainText(QStringLiteral("Fixture Artist - First Song"));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_status->text().startsWith(QStringLiteral("Import error:")));
        QVERIFY(!QFileInfo::exists(missing));
        QVERIFY(!QFileInfo::exists(missingDir));
        QVERIFY(!dialog.m_addButton->isEnabled());
    }

    // The match index is read in batches that each consult the cancellation, so
    // a cancelled job never runs a library-sized build to completion.
    void matchIndexBuildStopsWhenCancelled()
    {
        Database db(QStringLiteral("playlist-index-test"));
        QVERIFY(db.openReadOnly(m_dbPath));
        int checks = 0;
        QVERIFY(!PlaylistImport::buildMatchIndex(db, [&checks]() { return ++checks > 1; }));
        QCOMPARE(checks, 2);
        const auto index = PlaylistImport::buildMatchIndex(db, []() { return false; });
        QVERIFY(index.has_value());
        QCOMPARE(index->size(), PlaylistImport::buildMatchIndex(db).size());
        QCOMPARE(index->size(), 1);
    }

    void staleMatchingSignalsCannotRestorePreview()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.m_input->setPlainText(QStringLiteral("Fixture Artist - First Song"));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        const quint64 generation = dialog.m_generation;
        const PlaylistImportMatch old = dialog.results().first();
        dialog.m_input->setPlainText(QStringLiteral("Edited Song"));
        dialog.onMatched(generation, old);
        dialog.onProgress(generation, 1, 1);
        dialog.onFinished(generation);
        dialog.onError(generation, QStringLiteral("stale"));
        QCOMPARE(dialog.m_preview->rowCount(), 0);
        QVERIFY(dialog.results().isEmpty());
        QVERIFY(!dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.m_status->text(), QStringLiteral("Edited; match again."));
    }

    void newestMatchCancelsRunningBatch()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.ensureWorker();
        auto gate = std::make_shared<WorkerGate>();
        QMetaObject::invokeMethod(dialog.m_worker, [gate]() {
            gate->entered.release();
            gate->release.tryAcquire(1, 5000);
        }, Qt::QueuedConnection);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        dialog.m_input->setPlainText(QStringLiteral("Old Artist - Old Song"));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_matching);
        const auto cancelled = dialog.m_cancelled;
        dialog.m_input->setPlainText(QStringLiteral("Fixture Artist - First Song"));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_matching);
        QVERIFY(cancelled->load());
        gate->release.release();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.results().size(), 1);
        QCOMPARE(dialog.results().first().entry.title, QStringLiteral("First Song"));
    }

    void exactOnlyIsCapturedAtMatchRequest()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        auto gate = delayParser(dialog);
        QVERIFY(gate->entered.tryAcquire(1, 5000));
        dialog.m_input->setPlainText(QStringLiteral("Fixture Artist First Song"));
        dialog.m_exactMatch->setChecked(true);
        dialog.runMatch();
        dialog.m_exactMatch->setChecked(false);
        gate->release.release();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.results().first().outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void missingFileKeepsEditableText()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.m_input->setPlainText(QStringLiteral("User text"));
        dialog.loadPath(m_root->filePath(QStringLiteral("missing.m3u")));
        QTRY_VERIFY(dialog.m_status->text().startsWith(QStringLiteral("Load failed:")));
        QCOMPARE(dialog.m_input->toPlainText(), QStringLiteral("User text"));
        QVERIFY(!dialog.m_addButton->isEnabled());
    }

    void emptyFileKeepsExistingTextAndCache()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.loadPath(fixture(QStringLiteral("first.txt"), QStringLiteral("Fixture Artist - First Song")));
        QTRY_VERIFY(dialog.m_cacheValid);
        const QString before = dialog.m_input->toPlainText();
        dialog.loadPath(fixture(QStringLiteral("empty.jsonl"), QStringLiteral("{ broken }\n")));
        QTRY_COMPARE(dialog.m_status->text(), QStringLiteral("No entries found in the file."));
        QCOMPARE(dialog.m_input->toPlainText(), before);
        QVERIFY(dialog.m_cacheValid);
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.results().first().entry.title, QStringLiteral("First Song"));
    }

    void loadedCanonicalText_data()
    {
        QTest::addColumn<QString>("text");
        QTest::newRow("plain") << QStringLiteral("Artist - First\u00a0Song\r\nArtist - Second\rThird\u2028Fourth\u2029Fifth\n");
        QTest::newRow("m3u") << QStringLiteral("#EXTM3U\r\n#EXTINF:123,Artist - First\u00a0Song\r\n/fixture/first.flac\r\n");
        QTest::newRow("csv") << QStringLiteral("title,artist\r\n\"First\u00a0Song\",Artist\r\n");
        QTest::newRow("jsonl") << QStringLiteral("{\"playlist\":{\"name\":\"A\u00a0Mix\"}}\r\n{\"title\":\"First\u00a0Song\"}\r\n");
    }

    void loadedCanonicalText()
    {
        QFETCH(QString, text);
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.loadPath(fixture(QStringLiteral("source.txt"), text));
        QTRY_VERIFY(dialog.m_cacheValid);
        PlaylistImport::ImportHeader expectedHeader;
        const auto expected = PlaylistImport::parse(dialog.m_input->toPlainText(),
                                                    PlaylistImport::Format::Auto, &expectedHeader);
        compareEntries(dialog.m_cachedParse.entries, expected);
        QCOMPARE(dialog.m_cachedParse.header.present, expectedHeader.present);
        QCOMPARE(dialog.m_cachedParse.header.name, expectedHeader.name);
        QCOMPARE(dialog.m_cachedParse.header.comment, expectedHeader.comment);
    }

    // The loaded count is the number of entries in the text the editor shows,
    // and an unedited Match imports exactly those entries. The editor turns
    // U+2028 and U+2029 into line breaks, so these files load more entries
    // than a command-line import of the same bytes, which splits on '\n' only.
    void loadedCountFollowsEditorLineBreaks_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("editorText");
        QTest::addColumn<int>("count");
        QTest::addColumn<int>("rawCount");
        QTest::newRow("separators-plain")
            << QStringLiteral("separators-plain.txt")
            << QStringLiteral("Fixture Artist - First Song\nFixture Artist - Second Song\n")
            << QStringLiteral("Fixture Artist - First\nSong\nFixture Artist - Second\nSong\n")
            << 4 << 2;
        QTest::newRow("csv-quoted-separator")
            << QStringLiteral("csv-quoted-newline.csv")
            << QStringLiteral("title,artist\n\"First Song\",Fixture Artist\n")
            << QStringLiteral("title,artist\n\"First\nSong\",Fixture Artist\n")
            << 2 << 1;
    }

    void loadedCountFollowsEditorLineBreaks()
    {
        QFETCH(QString, name);
        QFETCH(QString, text);
        QFETCH(QString, editorText);
        QFETCH(int, count);
        QFETCH(int, rawCount);
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        const QString path = fixture(name, text);
        QCOMPARE(PlaylistImport::parseFile(path).size(), rawCount);
        dialog.loadPath(path);
        QTRY_VERIFY(dialog.m_cacheValid);
        QCOMPARE(dialog.m_input->toPlainText(), editorText);
        QCOMPARE(dialog.m_status->text(),
                 QStringLiteral("%1 entries loaded; press Match.").arg(count));
        QCOMPARE(dialog.m_cachedParse.entries.size(), count);
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.results().size(), count);
    }

    // A loaded file is counted in the format its extension selects, the same
    // entries a command-line import of that file produces; content detection
    // would read these files as plain text and count different entries.
    void loadedCountUsesExtensionFormat_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("text");
        QTest::addColumn<PlaylistImport::Format>("format");
        QTest::addColumn<int>("count");
        QTest::newRow("csv-alias-header")
            << QStringLiteral("alias.csv")
            << QStringLiteral("song,artist\nFirst Song,Fixture Artist\n")
            << PlaylistImport::Format::Csv << 1;
        QTest::newRow("headerless-m3u")
            << QStringLiteral("paths.m3u")
            << QStringLiteral("/fixture/first.flac\n/fixture/second.flac\n")
            << PlaylistImport::Format::M3U << 2;
        QTest::newRow("jsonl-leading-garbage")
            << QStringLiteral("mix.jsonl")
            << QStringLiteral("not json\n{\"title\":\"First Song\"}\n")
            << PlaylistImport::Format::Jsonl << 1;
    }

    void loadedCountUsesExtensionFormat()
    {
        QFETCH(QString, name);
        QFETCH(QString, text);
        QFETCH(PlaylistImport::Format, format);
        QFETCH(int, count);
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        const QString path = fixture(name, text);
        dialog.loadPath(path);
        QTRY_VERIFY(dialog.m_cacheValid);
        QCOMPARE(dialog.m_status->text(),
                 QStringLiteral("%1 entries loaded; press Match.").arg(count));
        QCOMPARE(dialog.m_cachedParse.format, format);
        compareEntries(dialog.m_cachedParse.entries, PlaylistImport::parseFile(path));
        QVERIFY(PlaylistImport::parse(text).size() != count
                || PlaylistImport::detectFormat(text) != format);
    }

    void emptyAndMalformed_data()
    {
        QTest::addColumn<QString>("text");
        QTest::newRow("empty") << QString();
        QTest::newRow("comments") << QStringLiteral("# comment\n \n");
        QTest::newRow("m3u") << QStringLiteral("#EXTM3U\n#EXTINF:123,Artist - Song\n");
        QTest::newRow("jsonl") << QStringLiteral("{ broken }\n{\"comment\":\"no title\"}\n");
        QTest::newRow("header-only") << QStringLiteral("{\"playlist\":{\"name\":\"Empty\"}}\n");
    }

    void emptyAndMalformed()
    {
        QFETCH(QString, text);
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.loadPath(fixture(QStringLiteral("empty.txt"), text));
        QTRY_COMPARE(dialog.m_status->text(), QStringLiteral("No entries found in the file."));
        QVERIFY(!dialog.m_cacheValid);
        QVERIFY(dialog.m_input->toPlainText().isEmpty());
        dialog.runMatch();
        QTRY_COMPARE(dialog.m_status->text(), QStringLiteral("Nothing to match."));
        QVERIFY(!dialog.m_addButton->isEnabled());
    }

    void candidateRowsKeepEntryOrder()
    {
        {
            Database db(QStringLiteral("playlist-dialog-test"));
            QVERIFY(db.open(m_dbPath));
            for (const QString name : {QStringLiteral("second.flac"), QStringLiteral("third.flac")}) {
                Track track;
                track.path = m_root->filePath(name);
                track.parentDir = m_root->path();
                track.filename = name;
                track.title = QStringLiteral("First Song");
                track.artistName = QStringLiteral("Fixture Artist");
                track.albumArtistName = track.artistName;
                track.albumTitle = QStringLiteral("Fixture Album");
                track.durationMs = 123000;
                QVERIFY(db.upsertTrack(track));
            }
        }
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.m_input->setPlainText(QStringLiteral(
            "Fixture Artist - First Song\nUnknown Song\nFixture Artist - First Song\n"));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.m_preview->rowCount(), 3);
        QCOMPARE(dialog.results().size(), 3);
        QCOMPARE(dialog.results().at(0).outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QCOMPARE(dialog.results().at(1).outcome.decision, PlaylistMatcher::Decision::Pending);
        QCOMPARE(dialog.results().at(2).outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QCOMPARE(dialog.m_preview->item(0, 3)->data(Qt::UserRole).toStringList().size(), 3);
        QCOMPARE(dialog.m_preview->item(2, 3)->data(Qt::UserRole).toStringList().size(), 3);
        QVERIFY(dialog.m_preview->item(1, 3)->data(Qt::UserRole).toStringList().isEmpty());
        QCOMPARE(dialog.m_preview->item(1, 1)->text(), QStringLiteral("Unknown Song"));
        QVERIFY(dialog.m_preview->findChildren<QComboBox *>().isEmpty());

        const auto index = dialog.m_preview->model()->index(2, 3);
        dialog.m_preview->edit(index);
        auto *combo = dialog.m_preview->findChild<QComboBox *>();
        QVERIFY(combo != nullptr);
        QCOMPARE(combo->currentIndex(), 0);
        combo->setCurrentIndex(1);
        const QString chosen = combo->currentData().toString();
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 1)));
        QCOMPARE(dialog.resolvedPaths().size(), 1);
        QCOMPARE(dialog.resolvedPaths().value(2), chosen);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

        dialog.m_preview->edit(index);
        combo = dialog.m_preview->findChild<QComboBox *>();
        QVERIFY(combo != nullptr);
        QCOMPARE(combo->currentData().toString(), chosen);
        combo->setCurrentIndex(combo->count() - 1);
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, combo->currentIndex())));
        QCOMPARE(dialog.resolvedPaths().value(2), PlaylistImportDialog::noMatchMarker());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

        dialog.m_preview->edit(index);
        combo = dialog.m_preview->findChild<QComboBox *>();
        QVERIFY(combo != nullptr);
        combo->setCurrentIndex(0);
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 0)));
        QVERIFY(dialog.resolvedPaths().isEmpty());
    }

    // A triage choice belongs to its import entry, not to the table row that
    // shows it: after the preview is re-sorted, resolvedPaths() still keys the
    // choice by the entry's result index, so Add resolves the intended line.
    void candidateChoiceFollowsEntryAcrossSorting()
    {
        {
            Database db(QStringLiteral("playlist-dialog-test"));
            QVERIFY(db.open(m_dbPath));
            Track track;
            track.path = m_root->filePath(QStringLiteral("second.flac"));
            track.parentDir = m_root->path();
            track.filename = QStringLiteral("second.flac");
            track.title = QStringLiteral("First Song");
            track.artistName = QStringLiteral("Fixture Artist");
            track.albumArtistName = track.artistName;
            track.albumTitle = QStringLiteral("Fixture Album");
            track.durationMs = 123000;
            QVERIFY(db.upsertTrack(track));
        }
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.m_input->setPlainText(QStringLiteral(
            "Fixture Artist - First Song\nUnknown Song\nFixture Artist - First Song\n"));
        dialog.runMatch();
        QTRY_VERIFY(dialog.m_addButton->isEnabled());
        QCOMPARE(dialog.results().at(0).outcome.decision, PlaylistMatcher::Decision::MultiMatch);

        dialog.m_preview->edit(dialog.m_preview->model()->index(0, 3));
        auto *combo = dialog.m_preview->findChild<QComboBox *>();
        QVERIFY(combo != nullptr);
        const QString chosen = combo->itemData(1).toString();
        combo->setCurrentIndex(1);
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 1)));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(dialog.resolvedPaths(), (QHash<int, QString>{{0, chosen}}));

        dialog.m_preview->sortItems(1, Qt::DescendingOrder);
        QCOMPARE(dialog.m_preview->item(0, 1)->text(), QStringLiteral("Unknown Song"));
        QCOMPARE(dialog.resolvedPaths(), (QHash<int, QString>{{0, chosen}}));

        int movedRow = -1;
        for (int row = 0; row < dialog.m_preview->rowCount(); ++row) {
            if (dialog.m_preview->item(row, 3)->data(Qt::UserRole + 1).toString() == chosen) {
                movedRow = row;
            }
        }
        QVERIFY(movedRow > 0);
        dialog.m_preview->edit(dialog.m_preview->model()->index(movedRow, 3));
        combo = dialog.m_preview->findChild<QComboBox *>();
        QVERIFY(combo != nullptr);
        QCOMPARE(combo->currentData().toString(), chosen);
    }

    void acceptedLargeFile()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        QString text = QStringLiteral("#EXTM3U\n");
        for (int i = 0; i < 10000; ++i) {
            text += QStringLiteral("#EXTINF:123,Fixture Artist - Song %1\n/fixture/%1.flac\n").arg(i);
        }
        dialog.loadPath(fixture(QStringLiteral("large.m3u"), text));
        QTRY_VERIFY_WITH_TIMEOUT(dialog.m_cacheValid, 10000);
        QCOMPARE(dialog.m_cachedParse.entries.size(), 10000);
        QCOMPARE(dialog.m_cachedParse.entries.first().title, QStringLiteral("Song 0"));
        QCOMPARE(dialog.m_cachedParse.entries.last().title, QStringLiteral("Song 9999"));
        QCOMPARE(dialog.m_cachedParse.entries.last().directPath, QStringLiteral("/fixture/9999.flac"));
    }

    void oversizedFileKeepsTextAndCache()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.loadPath(fixture(QStringLiteral("first.txt"), QStringLiteral("Fixture Artist - First Song")));
        QTRY_VERIFY(dialog.m_cacheValid);
        const QString before = dialog.m_input->toPlainText();
        const QString path = m_root->filePath(QStringLiteral("oversized.txt"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.resize(PlaylistParseWorker::maximumBytes + 1));
        file.close();
        dialog.loadPath(path);
        QTRY_VERIFY(dialog.m_status->text().contains(QStringLiteral("Playlist is too large:")));
        QCOMPARE(dialog.m_input->toPlainText(), before);
        QVERIFY(dialog.m_cacheValid);
        QVERIFY(!dialog.m_addButton->isEnabled());
    }

    void tooManyEntries_data()
    {
        QTest::addColumn<bool>("load");
        QTest::newRow("file") << true;
        QTest::newRow("edited-text") << false;
    }

    void tooManyEntries()
    {
        QFETCH(bool, load);
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        const QString text = QStringLiteral("Artist - Song\n").repeated(
            PlaylistParseWorker::maximumEntries + 1);
        if (load) {
            dialog.m_input->setPlainText(QStringLiteral("Keep this text"));
            dialog.loadPath(fixture(QStringLiteral("many.txt"), text));
        } else {
            dialog.m_input->setPlainText(text);
            dialog.runMatch();
        }
        QTRY_VERIFY(dialog.m_status->text().contains(QStringLiteral("Playlist is too large:")));
        QCOMPARE(dialog.m_input->toPlainText(), load ? QStringLiteral("Keep this text") : text);
        QVERIFY(!dialog.m_cacheValid);
        QVERIFY(!dialog.m_addButton->isEnabled());
        QVERIFY(dialog.results().isEmpty());
    }

    void tooManyEditorLinesAvoidSnapshot()
    {
        PlaylistImportDialog dialog(StoreFixtureFile::at(m_dbPath), QStringLiteral("Test"));
        dialog.m_input->setPlainText(QStringLiteral("# comment\n").repeated(
            PlaylistParseWorker::maximumLines));
        dialog.runMatch();
        QCOMPARE(dialog.m_status->text(), PlaylistParseWorker::limitError());
        QVERIFY(dialog.m_parser == nullptr);
        QVERIFY(!dialog.m_addButton->isEnabled());
    }
};

QTEST_MAIN(TestPlaylistImportDialog)
#include "test_playlist_import_dialog.moc"
