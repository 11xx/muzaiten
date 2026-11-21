#include "NavigationFixture.h"
#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "scanner/TagReader.h"
#include "ui/FileExplorerView.h"
#include "ui/TrackPropertiesDialog.h"

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMenu>
#include <QScopeGuard>
#include <QSemaphore>
#include <QStatusBar>
#include <QTextBrowser>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QUuid>
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/resource.h>
#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;

namespace {

bool taggedAudio(const QString &path, const char *release, const char *title = "Shared title")
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) return false;
        QDataStream stream(&file);
        stream.setByteOrder(QDataStream::LittleEndian);
        constexpr quint32 rate = 8000;
        constexpr quint32 bytes = rate * 2;
        stream.writeRawData("RIFF", 4);
        stream << quint32{36 + bytes};
        stream.writeRawData("WAVEfmt ", 8);
        stream << quint32{16} << quint16{1} << quint16{1} << rate << quint32{rate * 2} << quint16{2} << quint16{16};
        stream.writeRawData("data", 4);
        stream << bytes;
        stream.writeRawData(QByteArray(bytes, '\0').constData(), bytes);
        if (stream.status() != QDataStream::Ok) return false;
    }
    const auto native = QFile::encodeName(path);
    TagLib::FileRef file(native.constData(), false);
    if (file.isNull()) return false;
    TagLib::PropertyMap tags;
    tags.insert("TITLE", TagLib::String(title));
    tags.insert("ARTIST", TagLib::StringList{TagLib::String("Exact performer"), TagLib::String("Guest performer")});
    tags.insert("ALBUMARTIST", TagLib::String("Exact album artist"));
    tags.insert("ALBUM", TagLib::String("Colliding edition"));
    tags.insert("TRACKNUMBER", TagLib::String("2/4"));
    tags.insert("DISCNUMBER", TagLib::String("1/2"));
    tags.insert("MUSICBRAINZ_ALBUMID", TagLib::String(release));
    tags.insert("MUSICBRAINZ_TRACKID", TagLib::String("3c10733f-d445-476a-8958-6e98212c4c10"));
    return file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000) || !*ready) return false;
    bool closed = false;
    owner.close([&] { closed = true; });
    return QTest::qWaitFor([&] { return closed; }, 10000);
}

ScanRoot scanRoot(const QString &path, bool enabled = true)
{
    ScanRoot root;
    root.path = path;
    root.name = QFileInfo(path).fileName();
    root.libraryEnabled = enabled;
    return root;
}

Track decoy(const QString &path)
{
    Track track;
    track.path = path;
    track.parentDir = QFileInfo(path).absolutePath();
    track.filename = QFileInfo(path).fileName();
    track.title = u"Legacy decoy"_s;
    track.albumTitle = u"Decoy edition"_s;
    track.artistName = u"Decoy performer"_s;
    return track;
}

FileExplorerView *libraryExplorer(MainWindow *window)
{
    for (auto *view : window->findChildren<FileExplorerView *>())
        if (view->mode() == FileExplorerMode::Library) return view;
    return nullptr;
}

QStringList labels(const QTreeWidget *tree)
{
    QStringList result;
    for (int i = 0; i < tree->topLevelItemCount(); ++i) result.push_back(tree->topLevelItem(i)->text(0));
    return result;
}

bool activate(QTreeWidget *tree, int row)
{
    if (!tree->topLevelItem(row)) return false;
    tree->setFocus();
    tree->setCurrentItem(tree->topLevelItem(row));
    QTest::keyClick(tree, Qt::Key_Return);
    return true;
}

bool saveShot(QWidget *window, const QString &name)
{
    const auto directory = qEnvironmentVariable("MUZAITEN_EXPLORER_SCREENSHOTS");
    if (directory.isEmpty()) return true;
    if (!QDir().mkpath(directory)) return false;
    return window->grab().save(QDir(directory).filePath(name + u".png"_s));
}

bool awaitScan(NavigationFixture &desktop, const QString &root, bool freezeFill = false)
{
    bool finished = false;
    bool succeeded = false;
    QObject request;
    QObject::connect(desktop.client(), &CoreClient::scanFinished, &request, [&](const ScanOutcome &outcome) {
        if (outcome.background) return;
        finished = true;
        succeeded = outcome.error.isEmpty() && !outcome.canceled;
    });
    desktop.client()->post([root, freezeFill](AppCore &core) {
        if (freezeFill) core.scanService()->setLocalSource(false);
        core.scanService()->startScan(root);
    });
    if (!QTest::qWaitFor([&] { return finished; }, 10000) || !succeeded) return false;
    for (int attempt = 0; attempt < 200; ++attempt) {
        std::optional<Async::Result<bool>> idle;
        desktop.client()->queryValue(&request, [](AppCore &core) { return core.scanService()->idle(); },
            [&](auto result) { idle = std::move(result); });
        if (!QTest::qWaitFor([&] { return idle.has_value(); }, 1000) || !idle->ok()) return false;
        if (*idle->value) return true;
        QTest::qWait(20);
    }
    return false;
}

struct DirectoryTrace {
    enum Pause { None, Slow, Current };
    std::atomic<Pause> pause = None;
    std::atomic<bool> measure = false;
    std::atomic<int> allStatements = 0, statements = 0, rows = 0, vmSteps = 0;
    std::atomic<qint64> bytes = 0;
    QSemaphore entered, release;
};
DirectoryTrace trace;

int traceDirectory(unsigned event, void *context, void *statement, void *)
{
    auto *sql = static_cast<sqlite3_stmt *>(statement);
    auto *db = static_cast<sqlite3 *>(context);
    if (trace.measure && event == SQLITE_TRACE_PROFILE
        && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/core.sqlite")) ++trace.allStatements;
    const QByteArrayView query(sqlite3_sql(sql));
    if (!query.startsWith("SELECT p.relative_path,i.public_id")) return 0;
    if (event == SQLITE_TRACE_STMT && trace.pause != DirectoryTrace::None) {
        char *expanded = sqlite3_expanded_sql(sql);
        const QByteArrayView parameters(expanded);
        auto expected = parameters.contains("Slow/") ? DirectoryTrace::Slow : DirectoryTrace::Current;
        const bool pause = (parameters.contains("Slow/") || parameters.contains("Música%_/"))
            && trace.pause.compare_exchange_strong(expected, DirectoryTrace::None);
        sqlite3_free(expanded);
        if (pause) {
            trace.entered.release();
            (void)trace.release.tryAcquire(1, 10000);
        }
    }
    if (!trace.measure) return 0;
    if (event == SQLITE_TRACE_PROFILE) {
        ++trace.statements;
        trace.vmSteps += sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_VM_STEP, 0);
    } else if (event == SQLITE_TRACE_ROW) {
        ++trace.rows;
        trace.bytes += sqlite3_column_bytes(sql, 0) + sqlite3_column_bytes(sql, 1) + sqlite3_column_bytes(sql, 7);
    }
    return 0;
}

int installTrace(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE | SQLITE_TRACE_ROW, traceDirectory, db);
    return SQLITE_OK;
}

const auto instrument = reinterpret_cast<void (*)()>(installTrace);

} // namespace

class LocalFileExplorerTest final : public QObject {
    Q_OBJECT
private slots:
    void selectedDesktopJourney();
    void measuredNarrowAndWideReads();
};

void LocalFileExplorerTest::selectedDesktopJourney()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state;
    QTemporaryDir media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto profile = StoreGeneration::select().profile();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(profile, generation));

    const auto root = media.filePath(u"Library"_s);
    const auto disabled = media.filePath(u"Library-extra"_s);
    const auto folder = root + u"/Música%_"_s;
    const auto nested = folder + u"/Nested"_s;
    const auto misleading = root + u"/Música%_x"_s;
    const auto slow = root + u"/Slow"_s;
    const auto first = folder + u"/01.wav"_s;
    const auto second = folder + u"/02.wav"_s;
    const auto third = nested + u"/03.wav"_s;
    const auto fourth = misleading + u"/04.wav"_s;
    constexpr auto releaseA = "f22ea1d5-1d91-4eda-a5c5-ba0573f2d9c4";
    constexpr auto releaseB = "a1d66a1b-6fdc-4fd2-b852-01e45d29d571";
    QVERIFY(taggedAudio(first, releaseA));
    QVERIFY(QFile::copy(first, second));
    QVERIFY(taggedAudio(third, releaseB));
    QVERIFY(taggedAudio(fourth, releaseB, "Prefix neighbor"));
    QVERIFY(QDir().mkpath(slow) && QFile::copy(first, slow + u"/old.wav"_s));
    QVERIFY(QDir().mkpath(disabled) && QFile::copy(first, disabled + u"/disabled.wav"_s));
    const auto replacement = folder + u"/opaque-\uFFFD.wav"_s;
    QVERIFY(QFile::copy(first, replacement));
    const auto opaque = QFile::encodeName(folder) + "/opaque-\xff.wav";
    const auto stagedOpaque = folder + u"/staged-opaque.wav"_s;
    QVERIFY(taggedAudio(stagedOpaque, releaseB, "Opaque filename title"));
    QCOMPARE(::rename(QFile::encodeName(stagedOpaque).constData(), opaque.constData()), 0);
    const QScopeGuard removeOpaque([&] { ::unlink(opaque.constData()); });

    {
        NavigationFixture legacy;
        QVERIFY2(legacy.start([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(root)));
            QVERIFY(core.database()->saveScanRoot(scanRoot(disabled, false)));
            QVERIFY(core.database()->upsertTrack(decoy(first)));
            QVERIFY(core.database()->upsertTrack(decoy(second)));
        }), qPrintable(legacy.startupError()));
        QVERIFY(!legacy.reader()->readsLocalCatalogue());
        legacy.showWindow();
        legacy.window()->showDemoFileExplorer(true, {}, {});
        auto *view = libraryExplorer(legacy.window());
        QVERIFY(view);
        auto *tree = view->findChild<QTreeWidget *>();
        QVERIFY(tree);
        QTRY_COMPARE(labels(tree), QStringList{u"Library"_s});
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(labels(tree), QStringList{u"Música%_"_s});
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(labels(tree), (QStringList{u"Legacy decoy"_s, u"Legacy decoy"_s}));
        QSignalSpy activated(view, &FileExplorerView::trackActivated);
        QVERIFY(activate(tree, 1));
        QTRY_COMPARE(activated.size(), 1);
        const auto row = qvariant_cast<Track>(activated.takeFirst().at(0));
        QCOMPARE(row.path, second);
        QVERIFY(!row.localFile);
        legacy.client()->player()->clearAll();
        QVERIFY(legacy.drain());
        QVERIFY(legacy.shutdown());
    }

    LocalFileIdentity firstId, secondId, thirdId;
    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] { sqlite3_cancel_auto_extension(instrument); });
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QVERIFY(desktop.reader()->readsLocalCatalogue());
        desktop.showWindow();
        auto *window = desktop.window();
        window->resize(1100, 720);
        window->showDemoFileExplorer(true, {}, {});
        auto *view = libraryExplorer(window);
        QVERIFY(view);
        auto *tree = view->findChild<QTreeWidget *>();
        QVERIFY(tree);
        QVERIFY(awaitScan(desktop, root, true));
        QVERIFY(awaitScan(desktop, disabled, true));
        QTRY_COMPARE(labels(tree), QStringList{u"Library"_s});
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(view->currentDirectory(), root);
        QTRY_COMPARE(labels(tree), (QStringList{u"Música%_"_s, u"Música%_x"_s, u"Slow"_s}));
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(labels(tree), (QStringList{u"Nested"_s, u"01.wav"_s, u"02.wav"_s, u"opaque-\uFFFD.wav"_s}));
        QVERIFY(window->statusBar()->currentMessage().contains(u"cannot be displayed"_s));
        {
            const auto path = domain::CorePath::checked(profile, generation);
            QVERIFY(path);
            const auto reader = domain::CoreStore::open(*path);
            QVERIFY(reader);
            const auto rootName = QFile::encodeName(root);
            const auto token = reader->fileRoot(rootName.toStdString());
            QVERIFY(token && *token);
            const auto invalid = reader->filePlacement((*token)->root, opaque.sliced(rootName.size() + 1).toStdString());
            const auto valid = reader->filePlacement((*token)->root,
                QFile::encodeName(replacement).sliced(rootName.size() + 1).toStdString());
            QVERIFY(invalid && *invalid && (*invalid)->present);
            QVERIFY(valid && *valid && (*valid)->present);
            QVERIFY((*invalid)->handle.file != (*valid)->handle.file);
        }
        QVERIFY(saveShot(window, u"01-placeholder"_s));
        QSignalSpy activated(view, &FileExplorerView::trackActivated);
        QVERIFY(activate(tree, 1));
        QTRY_COMPARE(activated.size(), 1);
        const auto pending = qvariant_cast<Track>(activated.takeFirst().at(0));
        QCOMPARE(pending.path, first);
        QVERIFY(pending.localFile);
        QVERIFY(pending.title.isEmpty());
        QTRY_VERIFY(window->statusBar()->currentMessage().contains(u"Reading this library file's metadata"_s));
        QVERIFY(desktop.client()->player()->currentTrack().path != first);

        desktop.client()->post([folder](AppCore &core) {
            core.scanService()->ensureDirectoryScanned(folder);
            core.scanService()->setLocalSource(true);
        });
        QTRY_COMPARE(labels(tree), (QStringList{u"Nested"_s, u"Shared title"_s, u"Shared title"_s, u"Shared title"_s}));
        const auto nativeTags = TagReader().read(second);
        QVERIFY(nativeTags.artistName.contains(u"Guest performer"_s));
        QCOMPARE(tree->topLevelItem(2)->text(1), nativeTags.artistName);
        QCOMPARE(tree->topLevelItem(2)->text(2), u"Colliding edition"_s);
        QVERIFY(saveShot(window, u"02-exact-file-rows"_s));
        QVERIFY(activate(tree, 2));
        QTRY_COMPARE(activated.size(), 1);
        const auto chosen = qvariant_cast<Track>(activated.takeFirst().at(0));
        QCOMPARE(chosen.path, second);
        QVERIFY(chosen.localFile);
        secondId = *chosen.localFile;
        QCOMPARE(chosen.musicBrainz.releaseId, QString::fromLatin1(releaseA));
        QCOMPARE(chosen.durationMs, nativeTags.durationMs);
        QCOMPARE(chosen.trackNumber, nativeTags.trackNumber);
        QCOMPARE(chosen.albumArtistName, nativeTags.albumArtistName);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, second);
        QCOMPARE(desktop.client()->player()->currentTrack().localFile, chosen.localFile);

        const auto propertyRect = tree->visualRect(tree->model()->index(2, 0));
        QVERIFY(propertyRect.isValid());
        QTimer::singleShot(0, [] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions()) {
                if (action->text() == u"Properties") {
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });
        tree->customContextMenuRequested(propertyRect.center());
        QTRY_VERIFY(window->findChild<TrackPropertiesDialog *>());
        auto *properties = window->findChild<TrackPropertiesDialog *>();
        auto *content = properties->findChild<QTextBrowser *>();
        QVERIFY(content);
        QVERIFY(content->toPlainText().contains(u"Guest performer"_s));
        QVERIFY(content->toPlainText().contains(QString::fromLatin1(releaseA)));
        QVERIFY(!content->toPlainText().contains(u"Legacy decoy"_s));
        properties->close();

        QVERIFY(activate(tree, 1));
        QTRY_COMPARE(activated.size(), 1);
        const auto firstRow = qvariant_cast<Track>(activated.takeFirst().at(0));
        QVERIFY(firstRow.localFile);
        firstId = *firstRow.localFile;
        QCOMPARE(firstId.id, pending.localFile->id);
        QVERIFY(firstId.placementVersion > pending.localFile->placementVersion);
        QVERIFY(firstId.id != secondId.id);
        QSignalSpy selected(view, &FileExplorerView::addToQueueRequested);
        view->setKeyBindingOverrides({{QString::fromLatin1(ExplorerAction::AddToQueue), {QKeySequence(Qt::ControlModifier | Qt::Key_Z)}}});
        tree->topLevelItem(1)->setSelected(true);
        tree->topLevelItem(2)->setSelected(true);
        QTest::keyClick(tree, Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(selected.size(), 1);
        const auto choices = qvariant_cast<QVector<Track>>(selected.takeFirst().at(0));
        QCOMPARE(choices.size(), 2);
        QVERIFY(std::ranges::any_of(choices, [&](const Track &track) { return track.path == first && track.localFile == firstId; }));
        QVERIFY(std::ranges::any_of(choices, [&](const Track &track) { return track.path == second && track.localFile == secondId; }));

        QSignalSpy navigationScans(desktop.client(), &CoreClient::scanFinished);
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(view->currentDirectory(), nested);
        QTRY_COMPARE(labels(tree), QStringList{u"Shared title"_s});
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(activated.size(), 1);
        const auto edition = qvariant_cast<Track>(activated.takeFirst().at(0));
        QCOMPARE(edition.path, third);
        QVERIFY(edition.localFile);
        thirdId = *edition.localFile;
        QVERIFY(thirdId.id != firstId.id && thirdId.id != secondId.id);
        QCOMPARE(edition.musicBrainz.releaseId, QString::fromLatin1(releaseB));
        QCOMPARE(edition.musicBrainz.recordingId, chosen.musicBrainz.recordingId);
        {
            const auto path = domain::CorePath::checked(profile, generation);
            QVERIFY(path);
            const auto reader = domain::CoreStore::open(*path);
            QVERIFY(reader);
            const auto token = reader->fileRoot(QFile::encodeName(root).toStdString());
            QVERIFY(token && *token);
            const auto actual = reader->filePlacement((*token)->root, "Música%_/02.wav");
            QVERIFY(actual && *actual);
            QCOMPARE((*actual)->handle.file, secondId.id.toStdString());
            QCOMPARE((*actual)->handle.version, secondId.placementVersion);
            const auto firstEdition = reader->currentFileCapture(secondId.id.toStdString());
            const auto otherEdition = reader->currentFileCapture(thirdId.id.toStdString());
            QVERIFY(firstEdition && *firstEdition && (*firstEdition)->track);
            QVERIFY(otherEdition && *otherEdition && (*otherEdition)->track);
            QVERIFY((*firstEdition)->track != (*otherEdition)->track);
        }
        QTest::keyClick(tree, Qt::Key_Backspace);
        QTRY_COMPARE(view->currentDirectory(), folder);
        QTRY_COMPARE(tree->topLevelItemCount(), 4);
        auto *up = view->findChild<QToolButton *>(u"FileExplorerUpButton"_s);
        QVERIFY(up);
        QTest::mouseClick(up, Qt::LeftButton);
        QTRY_COMPARE(view->currentDirectory(), root);
        QTRY_COMPARE(tree->topLevelItemCount(), 3);

        {
            trace.pause = DirectoryTrace::Slow;
            view->revealFile(slow + u"/old.wav"_s);
            const QScopeGuard release([] { trace.pause = DirectoryTrace::None; trace.release.release(); });
            QVERIFY(QTest::qWaitFor([] { return trace.entered.tryAcquire(); }, 5000));
            view->revealFile(fourth);
            QTRY_COMPARE(labels(tree), QStringList{u"Prefix neighbor"_s});
        }
        QTest::qWait(100);
        QCOMPARE(view->currentDirectory(), misleading);
        QCOMPARE(labels(tree), QStringList{u"Prefix neighbor"_s});

        view->revealFile(second);
        QTRY_COMPARE(tree->topLevelItemCount(), 4);
        {
            trace.pause = DirectoryTrace::Current;
            view->directoryRequested(folder);
            const QScopeGuard release([] { trace.pause = DirectoryTrace::None; trace.release.release(); });
            QVERIFY(QTest::qWaitFor([] { return trace.entered.tryAcquire(); }, 5000));
            desktop.client()->post([root, nested](AppCore &core) {
                auto configured = core.database()->scanRoots();
                for (auto &entry : configured) {
                    if (entry.path != root) continue;
                    entry.libraryEnabled = false;
                    core.database()->saveScanRoot(entry);
                }
                core.database()->saveScanRoot(scanRoot(nested));
            });
            QVERIFY(desktop.drain());
            view->directoryRequested(folder);
            QTRY_COMPARE(labels(tree), QStringList{u"Nested"_s});
        }
        QTest::qWait(100);
        QCOMPARE(view->currentDirectory(), folder);
        QCOMPARE(labels(tree), QStringList{u"Nested"_s});
        desktop.client()->post([root, nested](AppCore &core) {
            auto roots = core.database()->scanRoots();
            for (auto &entry : roots) {
                if (entry.path == nested) core.database()->removeScanRoot(entry.id);
                if (entry.path == root) {
                    entry.libraryEnabled = true;
                    core.database()->saveScanRoot(entry);
                }
            }
        });
        QVERIFY(desktop.drain());
        view->directoryRequested(folder);
        QTRY_COMPARE(tree->topLevelItemCount(), 4);
        QVERIFY(std::ranges::all_of(navigationScans,
            [](const auto &signal) { return qvariant_cast<ScanOutcome>(signal.at(0)).background; }));

        // A replacement can preserve both size and nanosecond mtime.
        QVERIFY(desktop.client()->player()->currentTrack().path != replacement);
        const auto other = media.filePath(u"substitute.wav"_s);
        QVERIFY(QFile::copy(third, other));
        const auto selectedPath = QFile::encodeName(replacement);
        const auto substitutePath = QFile::encodeName(other);
        struct stat original {};
        QCOMPARE(::stat(selectedPath.constData(), &original), 0);
        const timespec times[] = {original.st_atim, original.st_mtim};
        QCOMPARE(::utimensat(AT_FDCWD, substitutePath.constData(), times, 0), 0);
        const auto selectedWitness = scanPathWitness(selectedPath.toStdString());
        const auto substituteWitness = scanPathWitness(substitutePath.toStdString());
        QVERIFY(selectedWitness && substituteWitness);
        QVERIFY(selectedWitness->signature == substituteWitness->signature);
        QVERIFY(selectedWitness->inode != substituteWitness->inode);
        QCOMPARE(::rename(substitutePath.constData(), selectedPath.constData()), 0);
        window->statusBar()->clearMessage();
        QVERIFY(activate(tree, 3));
        QTRY_VERIFY(window->statusBar()->currentMessage().contains(u"no longer available"_s)
            || desktop.client()->player()->currentTrack().path == replacement);
        QVERIFY2(desktop.client()->player()->currentTrack().path != replacement,
            "The old explorer row played an unscanned replacement with the same size and mtime");

        const auto staleSelection = qvariant_cast<Track>(activated.constLast().at(0));
        QVERIFY(staleSelection.localFile);
        QVERIFY(awaitScan(desktop, root));
        QObject refreshed;
        std::optional<Async::Result<LibraryReader::DirectoryRows>> listing;
        desktop.reader()->localDirectory(&refreshed, 1, folder, [&](auto result) { listing = std::move(result); });
        QTRY_VERIFY(listing && listing->ok());
        const auto &currentRows = listing->value->tracks;
        const auto current = std::ranges::find(currentRows, replacement, &Track::path);
        QVERIFY2(current != currentRows.end(), "An ordinary scan did not recover the substituted file");
        QCOMPARE(current->musicBrainz.releaseId, QString::fromLatin1(releaseB));
        QVERIFY(current->localFile && current->localFile->placementVersion > staleSelection.localFile->placementVersion);
        std::optional<Async::Result<LibraryReader::LocalFileDetails>> stale;
        desktop.reader()->localFileDetails(&refreshed, staleSelection, [&](auto result) { stale = std::move(result); });
        QTRY_VERIFY(stale && stale->ok());
        QVERIFY(!*stale->value);
        view->revealFile(replacement);
        QTRY_COMPARE(tree->topLevelItemCount(), 4);

        // A path disappearing before the scanner catches up cannot play.
        window->statusBar()->clearMessage();
        QVERIFY(QFile::remove(replacement));
        QVERIFY(activate(tree, 3));
        QTRY_VERIFY(window->statusBar()->currentMessage().contains(u"no longer available"_s));
        QVERIFY(desktop.client()->player()->currentTrack().path != replacement);
        activated.clear();
        QVERIFY(QFile::copy(first, replacement));
        QVERIFY(awaitScan(desktop, root));

        const auto parkedFolder = media.filePath(u"Temporarily absent"_s);
        QVERIFY(QDir().rename(nested, parkedFolder));
        QVERIFY(awaitScan(desktop, root));
        QVERIFY(QDir().rename(parkedFolder, nested));
        QVERIFY(awaitScan(desktop, root));
        view->revealFile(third);
        QTRY_COMPARE(labels(tree), QStringList{u"Shared title"_s});
        activated.clear();
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(activated.size(), 1);
        const auto returnedRow = qvariant_cast<Track>(activated.takeFirst().at(0));
        QVERIFY(returnedRow.localFile && returnedRow.localFile->id == thirdId.id);
        QVERIFY(returnedRow.localFile->placementVersion > thirdId.placementVersion);
        QCOMPARE(returnedRow.musicBrainz.releaseId, QString::fromLatin1(releaseB));
        thirdId = *returnedRow.localFile;

        const auto offline = media.filePath(u"Unmounted"_s);
        QVERIFY(QDir().rename(root, offline));
        QVERIFY(awaitScan(desktop, root));
        QTRY_VERIFY(labels(tree).isEmpty());
        QTRY_COMPARE(view->currentDirectory(), QString());
        QVERIFY(QDir().rename(offline, root));
        QVERIFY(awaitScan(desktop, root));
        QTRY_COMPARE(labels(tree), QStringList{u"Library"_s});
        view->revealFile(second);
        QTRY_COMPARE(view->currentDirectory(), folder);
        QTRY_COMPARE(tree->topLevelItemCount(), 4);
        QVERIFY(activate(tree, tree->indexOfTopLevelItem(tree->currentItem())));
        QTRY_COMPARE(activated.size(), 1);
        QCOMPARE(qvariant_cast<Track>(activated.takeFirst().at(0)).localFile, std::optional(secondId));
        QVERIFY(saveShot(window, u"03-returned-root"_s));
        view->revealFile(root + u"/Missing/Absent.wav"_s);
        QTRY_COMPARE(view->currentDirectory(), QString());
        QCOMPARE(labels(tree), QStringList{u"Library"_s});

        QVERIFY(taggedAudio(second, releaseA, "Retagged title"));
        QVERIFY(awaitScan(desktop, root));
        view->revealFile(second);
        QTRY_VERIFY(labels(tree).contains(u"Retagged title"_s));
        QVERIFY(activate(tree, tree->indexOfTopLevelItem(tree->currentItem())));
        QTRY_COMPARE(activated.size(), 1);
        const auto retagged = qvariant_cast<Track>(activated.takeFirst().at(0));
        QCOMPARE(retagged.path, second);
        QCOMPARE(retagged.title, u"Retagged title"_s);
        QVERIFY(retagged.localFile);
        QCOMPARE(retagged.localFile->id, secondId.id);
        QVERIFY(retagged.localFile->placementVersion > secondId.placementVersion);

        QVERIFY(desktop.shutdown());
    }

    NavigationFixture restarted({}, RuntimeHost::Mode::Threaded);
    QVERIFY(restarted.start({}, 10000, &generation));
    restarted.showWindow();
    auto *window = restarted.window();
    window->showDemoFileExplorer(true, nested, {});
    auto *view = libraryExplorer(window);
    QVERIFY(view);
    auto *tree = view->findChild<QTreeWidget *>();
    QTRY_COMPARE(labels(tree), QStringList{u"Shared title"_s});
    QSignalSpy activated(view, &FileExplorerView::trackActivated);
    QVERIFY(activate(tree, 0));
    QTRY_COMPARE(activated.size(), 1);
    QCOMPARE(qvariant_cast<Track>(activated.takeFirst().at(0)).localFile, std::optional(thirdId));

    // A running directory read is fenced out when the window closes.
    trace.pause = DirectoryTrace::Slow;
    view->revealFile(slow + u"/old.wav"_s);
    {
        const QScopeGuard release([] { trace.pause = DirectoryTrace::None; trace.release.release(); });
        QVERIFY(QTest::qWaitFor([] { return trace.entered.tryAcquire(); }, 5000));
        QPointer<MainWindow> closed(window);
        restarted.shell().quit();
        QTRY_VERIFY(closed.isNull());
    }
    QVERIFY(restarted.shutdown());
}

void LocalFileExplorerTest::measuredNarrowAndWideReads()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media, otherSource;
    QVERIFY(state.isValid() && media.isValid() && otherSource.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(StoreGeneration::select().profile(), generation));
    const auto narrow = media.filePath(u"Narrow/01.wav"_s);
    QVERIFY(taggedAudio(narrow, "f22ea1d5-1d91-4eda-a5c5-ba0573f2d9c4"));

    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] {
        trace.measure = false;
        sqlite3_cancel_auto_extension(instrument);
    });
    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    desktop.showWindow();
    auto *window = desktop.window();
    QVERIFY(awaitScan(desktop, media.path()));
    window->showDemoFileExplorer(true, {}, {});
    auto *view = libraryExplorer(window);
    QVERIFY(view);
    auto *tree = view->findChild<QTreeWidget *>();
    QTRY_COMPARE(labels(tree), QStringList{u"Narrow"_s});

    struct Sample { int sql = 0, cursor = 0, rows = 0, vm = 0; qint64 bytes = 0; };
    const auto sample = [&](const QString &path, int count, const char *label, Sample &out) {
        trace.allStatements = 0;
        trace.statements = 0;
        trace.rows = 0;
        trace.vmSteps = 0;
        trace.bytes = 0;
        QElapsedTimer timer;
        timer.start();
        qint64 lastBeat = 0, maxGap = 0;
        QTimer heartbeat;
        QObject::connect(&heartbeat, &QTimer::timeout, &heartbeat, [&] {
            const auto now = timer.elapsed();
            maxGap = std::max(maxGap, now - lastBeat);
            lastBeat = now;
        });
        heartbeat.start(5);
        trace.measure = true;
        view->directoryRequested(path);
        const bool rendered = QTest::qWaitFor([&] {
            return view->currentDirectory() == path && tree->topLevelItemCount() == count;
        }, 10000);
        trace.measure = false;
        heartbeat.stop();
        out.sql = trace.allStatements;
        out.cursor = trace.statements;
        out.rows = trace.rows;
        out.vm = trace.vmSteps;
        out.bytes = trace.bytes;
        rusage resources {};
        getrusage(RUSAGE_SELF, &resources);
        qInfo().nospace() << label << " Core SQL " << out.sql << ", directory statements " << out.cursor
            << ", rows " << out.rows << ", projected path/id/archive bytes " << out.bytes
            << ", VM steps " << out.vm << ", render ms " << timer.elapsed()
            << ", largest timer gap ms " << std::max(maxGap, timer.elapsed() - lastBeat)
            << ", process peak RSS KiB " << resources.ru_maxrss;
        return rendered && std::max(maxGap, timer.elapsed() - lastBeat) < 500;
    };

    Sample before, after, wide;
    QVERIFY(sample(QFileInfo(narrow).absolutePath(), 1, "Narrow before", before));
    QCOMPARE(before.rows, 1);
    QVERIFY(before.bytes > 100);
    QCOMPARE(labels(tree), QStringList{u"Shared title"_s});
    const auto many = [&](const QString &path, int count) {
        if (!QDir().mkpath(path)) return false;
        const auto seed = QFile::encodeName(narrow);
        for (int i = 0; i < count; ++i) {
            const auto entry = QFile::encodeName(path + u"/%1.wav"_s.arg(i, 5, 10, QLatin1Char('0')));
            if (::link(seed.constData(), entry.constData()) != 0) return false;
        }
        return true;
    };
    constexpr int wideCount = 4097;
    QVERIFY(many(media.filePath(u"Unrelated/subtree"_s), 12000));
    QVERIFY(many(otherSource.filePath(u"Independent"_s), 2048));
    const auto widePath = media.filePath(u"Wide"_s);
    QVERIFY(many(widePath, wideCount));
    QVERIFY(awaitScan(desktop, media.path(), true));
    QVERIFY(awaitScan(desktop, otherSource.path(), true));
    view->directoryRequested({});
    QTRY_COMPARE(view->currentDirectory(), QString());
    QTRY_COMPARE(tree->topLevelItemCount(), 4);
    QVERIFY(sample(QFileInfo(narrow).absolutePath(), 1, "Narrow after", after));
    QCOMPARE(after.sql, before.sql);
    QCOMPARE(after.cursor, before.cursor);
    QCOMPARE(after.rows, before.rows);
    QCOMPARE(after.bytes, before.bytes);
    // A following key can add the final out-of-range cursor check.
    QVERIFY(after.vm <= before.vm + 2);

    QVERIFY(sample(widePath, wideCount, "Wide", wide));
    QCOMPARE(wide.cursor, 1);
    QCOMPARE(wide.rows, wideCount);
    QCOMPARE(tree->topLevelItem(0)->text(0), u"00000.wav"_s);
    QCOMPARE(tree->topLevelItem(wideCount - 1)->text(0), u"04096.wav"_s);
    QSignalSpy activated(view, &FileExplorerView::trackActivated);
    QVERIFY(activate(tree, wideCount - 1));
    QTRY_COMPARE(activated.size(), 1);
    const auto chosen = qvariant_cast<Track>(activated.takeFirst().at(0));
    QCOMPARE(chosen.path, widePath + u"/04096.wav"_s);
    QVERIFY(chosen.localFile && !chosen.localFile->id.isEmpty());
    QVERIFY(desktop.shutdown());
}

QTEST_MAIN(LocalFileExplorerTest)
#include "test_local_file_explorer.moc"
