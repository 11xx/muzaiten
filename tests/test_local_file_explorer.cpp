#include "MpdLoopbackFixture.h"
#include "NavigationFixture.h"
#include "app/LegacySource.h"
#include "app/StartupStorage.h"
#include "core/ScanReadWitness.h"
#include "features/AnalysisSource.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "cli/SearchCli.h"
#include "mpris/MprisService.h"
#include "ipc/IpcSocket.h"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QDBusArgument>
#include <QLocalSocket>
#include <QProcess>
#include "search/SearchSource.h"
#include "search/SearchWorker.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "runtime/ImportService.h"
#include "runtime/QueueSession.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/LastFmScrobbler.h"
#include "extensions/ExtensionHost.h"
#include "ui/ListeningHistoryPanel.h"
#include "runtime/LocalCatalogue.h"
#include "reco/RadioSession.h"
#include "app/RadioPreparation.h"
#include "reco/WeightLearnerData.h"
#include "reco/RadioMix.h"
#include "features/FeatureStore.h"
#include "scanner/TagReader.h"
#include "ui/AlbumGrid.h"
#include "ui/ArtistSidebar.h"
#include "ui/FileExplorerView.h"
#include "ui/MusicExplorerView.h"
#include "ui/PlaylistAddDialog.h"
#include "ui/PlaylistImportDialog.h"
#include "ui/PlaylistView.h"
#include "ui/PlayerBar.h"
#include "ui/RatingSyncController.h"
#include "ui/StarRating.h"
#include "ui/QueueScreen.h"
#include "ui/QueueTable.h"
#include "ui/SearchResultsModel.h"
#include "ui/SearchView.h"
#include "ui/TrackPropertiesDialog.h"
#include "ui/TableViewState.h"
#include "ui/StarRatingDelegate.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <QDataStream>
#include <QDir>
#include <QDragEnterEvent>
#include <QMutex>
#include <QMutexLocker>
#include <QSemaphore>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QInputDialog>
#include <QListView>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QTableView>
#include <QLabel>
#include <QMenu>
#include <QScopeGuard>
#include <QRandomGenerator>
#include <QShortcut>
#include <QSemaphore>
#include <QStatusBar>
#include <QTabBar>
#include <QTextBrowser>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QUuid>
#include <algorithm>
#include <array>
#include <atomic>
#include <fcntl.h>
#include <mutex>
#include <ranges>
#include <set>
#include <sqlite3.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <tuple>
#include <utility>
#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;

namespace {

QAction *mpdImportAction(MainWindow *window)
{
    for (auto *action : window->findChildren<QAction *>()) {
        if (action->text() == u"Import MPD library metadata"_s) return action;
    }
    return nullptr;
}

void configureMpd(NavigationFixture &desktop, const MpdLoopbackFixture &fixture, const QString &root)
{
    desktop.client()->post([root, port = fixture.port()](AppCore &core) {
        QVERIFY(core.database()->setSetting(u"mpd.host"_s, u"127.0.0.1"_s));
        QVERIFY(core.database()->setSetting(u"mpd.port"_s, QString::number(port)));
        QVERIFY(core.database()->setSetting(u"mpd.musicDirectory"_s, root));
        QVERIFY(core.database()->setSetting(u"mpd.configPath"_s, u"private-mpd.conf"_s));
    });
    QVERIFY(desktop.drain());
}

bool importMpdFixture(NavigationFixture &desktop, const QString &root, QByteArray listing)
{
    MpdLoopbackFixture fixture;
    auto *action = mpdImportAction(desktop.window());
    if (!action || !fixture.listen()) return false;
    configureMpd(desktop, fixture, root);
    QSignalSpy finished(desktop.client(), &CoreClient::importMpdFinished);
    action->trigger();
    if (!QTest::qWaitFor([&] { return fixture.requested(); }, 3000)) return false;
    fixture.send(listing + "OK\n");
    return QTest::qWaitFor([&] { return finished.size() == 1; }, 3000)
        && finished.front().at(0).toInt() == 1 && finished.front().at(1).toString().isEmpty();
}

bool taggedAudio(const QString &path, const char *release, const char *title = "Shared title", const char *position = "2/4",
    const char *medium = "1/2")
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
    tags.insert("TRACKNUMBER", TagLib::String(position));
    if (medium) tags.insert("DISCNUMBER", TagLib::String(medium));
    if (release && *release) {
        tags.insert("MUSICBRAINZ_ALBUMID", TagLib::String(release));
        tags.insert("MUSICBRAINZ_TRACKID", TagLib::String("3c10733f-d445-476a-8958-6e98212c4c10"));
    }
    return file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool retagAudio(const QString &path, const char *performer, const char *release = nullptr)
{
    const auto native = QFile::encodeName(path);
    TagLib::FileRef file(native.constData(), false);
    if (file.isNull()) return false;
    auto tags = file.file()->properties();
    tags.replace("ARTIST", TagLib::StringList{TagLib::String(performer)});
    if (release) tags.replace("ALBUM", TagLib::StringList{TagLib::String(release)});
    return file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool taggedFlac(const QString &path, const char *release, const char *title = "Published title",
    const char *position = "1/2", const char *medium = "1/1")
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, {u"-y"_s, u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
        u"-i"_s, u"sine=frequency=440:sample_rate=48000"_s,
        u"-t"_s, u"0.15"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, path});
    if (!ffmpeg.waitForFinished(10000) || ffmpeg.exitCode() != 0) return false;
    const auto native = QFile::encodeName(path);
    TagLib::FileRef file(native.constData(), false);
    if (file.isNull()) return false;
    TagLib::PropertyMap tags;
    tags.insert("TITLE", TagLib::String(title));
    tags.insert("ARTIST", TagLib::StringList{TagLib::String("Exact performer")});
    tags.insert("ALBUMARTIST", TagLib::String("Exact album artist"));
    tags.insert("ALBUM", TagLib::String("Colliding edition"));
    tags.insert("TRACKNUMBER", TagLib::String(position));
    if (medium) tags.insert("DISCNUMBER", TagLib::String(medium));
    if (release && *release) {
        tags.insert("MUSICBRAINZ_ALBUMID", TagLib::String(release));
        tags.insert("MUSICBRAINZ_TRACKID", TagLib::String("3c10733f-d445-476a-8958-6e98212c4c10"));
    }
    return file.file()->setProperties(tags).isEmpty() && file.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000)) return false;
    if (!*ready) {
        qWarning().noquote() << QString::fromStdString(ready->error().detail);
        return false;
    }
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

namespace md = muzaiten::musicdata;

QString mintId(std::string_view kind)
{
    return QString::fromStdString(md::TypeId::mint(kind).format());
}

struct EditionFixture {
    QString artist = mintId("artist");
    QString release = mintId("release");
    QString slot1 = mintId("track");
    QString slot2 = mintId("track");
    QString recording1 = mintId("recording");
    QString recording2 = mintId("recording");
    QStringList firstCopies;
    QString second;
};

struct FixtureArtistAlias {
    QString id, from, to, parent;
};

bool seedEditions(const AppPaths::Profile &profile, const domain::GenerationId &generation, const QString &root,
    const QList<EditionFixture> &editions, const std::optional<FixtureArtistAlias> &alias = {})
{
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::ExistingPair, [&](auto result) { ready = std::move(result); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000) || !*ready) return false;
    const QScopeGuard close([&] {
        bool closed = false;
        owner.close([&] { closed = true; });
        if (!QTest::qWaitFor([&] { return closed; }, 10000)) qFatal("Fixture writer did not stop");
    });
    auto core = domain::CoreStore::open(path->corePath());
    if (!core) return false;
    const auto installation = core->installation();
    if (!installation) return false;
    const auto origin = QString::fromStdString(installation->writerOrigin);
    const auto submit = [&](auto body) -> domain::CoreResult<domain::CoreCommandOutcome> {
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> reply;
        QObject request;
        auto accepted = owner.submit(&request,
            domain::CoreCommand{QUuid::createUuid().toString().toStdString(), std::move(body), {}},
            [&](auto result) { reply = std::move(result); });
        if (!accepted) return std::unexpected(accepted.error());
        if (!QTest::qWaitFor([&] { return reply.has_value(); }, 10000))
            return std::unexpected(domain::CoreError{domain::CoreErrorCode::Busy, "Fixture command timed out"});
        if (!*reply) qWarning("%s", reply->error().detail.c_str());
        return std::move(*reply);
    };
    domain::AdmitCatalogue batch;
    batch.origin = installation->writerOrigin;
    const auto append = [&](md::RecordKind kind, const QJsonObject &body) {
        auto json = QJsonDocument(body).toJson(QJsonDocument::Compact);
        json.append('\n');
        batch.records.push_back({kind, md::buildTwinRecord(json.toStdString())});
    };
    if (alias) {
        const bool retract = !alias->parent.isEmpty();
        const auto parents = retract ? QJsonArray{alias->parent} : QJsonArray{};
        append(md::RecordKind::Link, {{"id", alias->id}, {"from", alias->from}, {"relation", "same-as"},
            {"to", alias->to}, {"state", retract ? "retracted" : "accepted"}, {"origin", origin},
            {"at", 0}, {"supersedes", parents}});
        return submit(std::move(batch)).has_value();
    }
    const auto begin = submit(domain::BeginFileScan{QFile::encodeName(root).toStdString()});
    if (!begin || !begin->fileScan) return false;
    domain::UpdateFilePlacements placements{*begin->fileScan, {}};
    const QDir folder(root);
    for (const auto &edition : editions) {
        auto files = edition.firstCopies;
        if (!edition.second.isEmpty()) files.push_back(edition.second);
        for (const auto &file : files) {
            const auto witness = scanPathWitness(QFile::encodeName(file).toStdString());
            if (!witness) return false;
            placements.files.push_back({QFile::encodeName(folder.relativeFilePath(file)).toStdString(), {}, witness->signature});
        }
    }
    const auto placed = submit(std::move(placements));
    if (!placed) return false;
    const auto link = [&](const QString &from, const QString &relation, const QString &to) {
        append(md::RecordKind::Link, {{"id", mintId("link")}, {"from", from}, {"relation", relation},
            {"to", to}, {"state", "accepted"}, {"origin", origin}, {"at", 0}, {"supersedes", QJsonArray{}}});
    };
    qsizetype index = 0;
    QSet<QString> artists;
    for (const auto &edition : editions) {
        if (!artists.contains(edition.artist)) {
            artists.insert(edition.artist);
            append(md::RecordKind::Artist, {{"id", edition.artist}, {"name", "Colliding artist"}});
        }
        append(md::RecordKind::Recording, {{"id", edition.recording1}, {"title", "Same opening"}});
        QJsonArray media{QJsonObject{{"position", 1}, {"tracks", QJsonArray{
            QJsonObject{{"id", edition.slot1}, {"position", 1}, {"title", "Same opening"}}}}}};
        if (!edition.second.isEmpty()) {
            append(md::RecordKind::Recording, {{"id", edition.recording2}, {"title", "Second medium"}});
            media.append(QJsonObject{{"position", 2}, {"tracks", QJsonArray{
                QJsonObject{{"id", edition.slot2}, {"position", 1}, {"title", "Second medium"}}}}});
        }
        append(md::RecordKind::Release, {{"id", edition.release}, {"title", "Colliding edition"}, {"media", media}});
        const QJsonArray credits{QJsonObject{{"artist", edition.artist}, {"name", "Colliding artist"}}};
        append(md::RecordKind::Evidence, {{"id", mintId("evidence")}, {"subject", edition.release},
            {"kind", "catalogue-metadata/1"}, {"origin", origin}, {"at", 0},
            {"method", "observed"}, {"attribution", QJsonObject{}},
            {"value", QJsonObject{{"service", "fixture"}, {"item", "album"}, {"key", edition.release},
                {"fields", QJsonObject{{"credits", credits}}}}}});
        link(edition.slot1, u"plays-recording"_s, edition.recording1);
        if (!edition.second.isEmpty()) link(edition.slot2, u"plays-recording"_s, edition.recording2);
        auto files = edition.firstCopies;
        if (!edition.second.isEmpty()) files.push_back(edition.second);
        for (qsizetype i = 0; i < files.size(); ++i) {
            const auto &file = files.at(i);
            const auto id = QString::fromStdString(placed->filePlacements.at(static_cast<std::size_t>(index++)).file);
            const auto witness = scanPathWitness(QFile::encodeName(file).toStdString());
            if (!witness) return false;
            append(md::RecordKind::File, {{"id", id}, {"locator", file},
                {"size", static_cast<qint64>(witness->signature.size)}, {"mtime", static_cast<qint64>(witness->signature.mtimeSeconds)}});
            link(id, u"file-of"_s, i < edition.firstCopies.size() ? edition.slot1 : edition.slot2);
        }
    }
    return submit(std::move(batch)).has_value();
}

bool triggerShortcut(QWidget *window, const QString &key)
{
    for (auto *shortcut : window->findChildren<QShortcut *>()) {
        if (shortcut->key() != QKeySequence(key) || !shortcut->isEnabled()) continue;
        shortcut->activated();
        return true;
    }
    return false;
}

Track panelTrack(const TrackTable *table, int row)
{
    return table->model()->index(row, 0).data(Qt::UserRole + 1).value<Track>();
}

int albumRow(const AlbumGrid *grid, const QString &release)
{
    for (int row = 0; row < grid->rowCount(); ++row)
        if (grid->model()->index(row, 0).data(Qt::ToolTipRole).toString().endsWith(release)) return row;
    return -1;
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

struct CatalogueTrace {
    std::atomic<bool> measure = false;
    std::atomic<int> sql = 0, vm = 0, enumerations = 0, mediaRows = 0;
    std::atomic<qint64> bytes = 0;
    std::atomic<bool> pause = false;
    QByteArray pausedFile;
    QSemaphore entered, release;
};
CatalogueTrace catalogueTrace;
std::atomic<int> playlistStatements = 0;
std::atomic<int> playlistEditorRowQueries = 0;
QByteArray legacyHistoryFile;
std::atomic<int> legacyHistoryStatements = 0;
std::atomic_bool traceLegacyRadio = false;
std::atomic<int> legacyRadioStatements = 0;
std::atomic<int> legacyRadioShapeColumns = 0;
struct RadioRuntimeTrace {
    std::atomic<bool> measure = false;
    std::atomic<int> runtimeCoreStatements = 0;
    std::atomic<int> runtimeDataRows = 0;
    std::atomic<int> runtimeFileRows = 0;
    std::atomic<int> runtimeSourceGroupRows = 0;
    std::atomic<int> runtimeCatalogueScans = 0;
    std::atomic<int> workerCoreRows = 0;
    std::mutex mutex;
    QHash<QByteArray, int> runtimeRowsBySql;

    void reset()
    {
        runtimeCoreStatements = 0;
        runtimeDataRows = 0;
        runtimeFileRows = 0;
        runtimeSourceGroupRows = 0;
        runtimeCatalogueScans = 0;
        workerCoreRows = 0;
        std::scoped_lock lock(mutex);
        runtimeRowsBySql.clear();
    }

    QString summary()
    {
        std::scoped_lock lock(mutex);
        QStringList parts;
        for (auto it = runtimeRowsBySql.cbegin(); it != runtimeRowsBySql.cend(); ++it) {
            parts.push_back(QStringLiteral("%1x %2").arg(it.value()).arg(QString::fromUtf8(it.key().left(120))));
        }
        return parts.join(QStringLiteral(" | "));
    }
} radioRuntimeTrace;
std::atomic_bool pauseQueueAnnotationRead = false;
QSemaphore queueAnnotationEntered, queueAnnotationRelease;
std::atomic_bool pauseRatingWrite = false;
QSemaphore ratingWriteEntered, ratingWriteRelease;
std::mutex playlistEditorPauseMutex;
bool pausePlaylistEditorRead = false;
QByteArray pausedPlaylistPublicId;
QSemaphore playlistEditorReadEntered, playlistEditorReadRelease;

void setPlaylistEditorPause(bool enabled, QByteArray publicId = {})
{
    std::scoped_lock lock(playlistEditorPauseMutex);
    pausePlaylistEditorRead = enabled;
    pausedPlaylistPublicId = enabled ? std::move(publicId) : QByteArray{};
}

struct PerfTrace {
    std::atomic<bool> measure = false;
    std::atomic<int> coreAll = 0;
    std::atomic<int> schemaVerifications = 0;
    std::atomic<int> aliasPointLookups = 0;
    std::atomic<int> aliasBulkPreloads = 0;
    std::atomic<int> catalogueMetadataEvidence = 0;
    std::atomic<int> sourceGroupFullScans = 0;
    std::atomic<int> coreMetaReads = 0;
    std::atomic<int> runtimeCoreMetaReads = 0;
    std::mutex featuresMutex;
    std::set<const void *> runtimeFeatureDbs;

    void reset()
    {
        coreAll = 0;
        schemaVerifications = 0;
        aliasPointLookups = 0;
        aliasBulkPreloads = 0;
        catalogueMetadataEvidence = 0;
        sourceGroupFullScans = 0;
        coreMetaReads = 0;
        runtimeCoreMetaReads = 0;
        std::scoped_lock lock(featuresMutex);
        runtimeFeatureDbs.clear();
    }

    int runtimeFeatureConnections()
    {
        std::scoped_lock lock(featuresMutex);
        return static_cast<int>(runtimeFeatureDbs.size());
    }
};
PerfTrace perfTrace;

int traceDirectory(unsigned event, void *context, void *statement, void *)
{
    auto *sql = static_cast<sqlite3_stmt *>(statement);
    auto *db = static_cast<sqlite3 *>(context);
    if (perfTrace.measure && event == SQLITE_TRACE_STMT) {
        const QByteArrayView dbFile(sqlite3_db_filename(db, "main"));
        const QByteArrayView stmt(sqlite3_sql(sql));
        if (dbFile.endsWith("/core.sqlite")) {
            ++perfTrace.coreAll;
            if (stmt.startsWith("SELECT sql FROM sqlite_master WHERE sql IS NOT NULL"))
                ++perfTrace.schemaVerifications;
            else if (stmt.startsWith("SELECT c.public_id FROM identity i JOIN alias a"))
                ++perfTrace.aliasPointLookups;
            else if (stmt.startsWith("SELECT m.public_id,c.public_id FROM alias a"))
                ++perfTrace.aliasBulkPreloads;
            else if (stmt == "SELECT canonical,body FROM ops_source_group")
                ++perfTrace.sourceGroupFullScans;
            else if (stmt.startsWith("SELECT local_generation,listener_id,writer_origin,frontier FROM core_meta")) {
                ++perfTrace.coreMetaReads;
                if (QThread::currentThread()->objectName() == u"muzaiten-runtime"_s)
                    ++perfTrace.runtimeCoreMetaReads;
            }
            else if (stmt.contains("CROSS JOIN evidence e") && stmt.contains("e.kind=?2")) {
                char *expanded = sqlite3_expanded_sql(sql);
                if (expanded && QByteArrayView(expanded).contains("catalogue-metadata/1"))
                    ++perfTrace.catalogueMetadataEvidence;
                sqlite3_free(expanded);
            }
        } else if (dbFile.endsWith("/features.sqlite")
            && QThread::currentThread()->objectName() == u"muzaiten-runtime"_s) {
            std::scoped_lock lock(perfTrace.featuresMutex);
            perfTrace.runtimeFeatureDbs.insert(db);
        }
    }
    if (trace.measure && event == SQLITE_TRACE_PROFILE
        && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/core.sqlite")) ++trace.allStatements;
    if (event == SQLITE_TRACE_STMT && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/playlists.sqlite"))
        ++playlistStatements;
    if (event == SQLITE_TRACE_STMT && !legacyHistoryFile.isEmpty()
        && QByteArrayView(sqlite3_db_filename(db, "main")) == QByteArrayView(legacyHistoryFile))
        ++legacyHistoryStatements;
    const QByteArrayView query(sqlite3_sql(sql));
    if (event == SQLITE_TRACE_STMT && pauseRatingWrite
        && query.startsWith("INSERT INTO ops_rating_intent")
        && pauseRatingWrite.exchange(false)) {
        ratingWriteEntered.release();
        (void)ratingWriteRelease.tryAcquire(1, 10000);
    }
    if (event == SQLITE_TRACE_STMT && query.startsWith("SELECT o.occurrence_rid,o.place,o.body,")
        && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/core.sqlite")) {
        ++playlistEditorRowQueries;
        bool shouldPause = false;
        QByteArray targetPublicId;
        {
            std::scoped_lock lock(playlistEditorPauseMutex);
            if (pausePlaylistEditorRead) {
                shouldPause = true;
                targetPublicId = pausedPlaylistPublicId;
            }
        }
        if (shouldPause) {
            char *expanded = sqlite3_expanded_sql(sql);
            const bool match = targetPublicId.isEmpty()
                || (expanded && QByteArrayView(expanded).contains(targetPublicId));
            sqlite3_free(expanded);
            bool stillPaused = false;
            if (match) {
                std::scoped_lock lock(playlistEditorPauseMutex);
                stillPaused = pausePlaylistEditorRead && pausedPlaylistPublicId == targetPublicId;
            }
            if (stillPaused) {
                playlistEditorReadEntered.release();
                (void)playlistEditorReadRelease.tryAcquire(1, 10000);
            }
        }
    }
    if (event == SQLITE_TRACE_STMT && pauseQueueAnnotationRead) {
        const bool bulkOnRuntime = query == "SELECT canonical,body FROM ops_source_group"
            && QThread::currentThread()->objectName() == u"muzaiten-runtime"_s;
        const bool pointRead = query.startsWith("SELECT p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,")
            && query.contains("r.absolute_path=?1 AND p.relative_path=?2");
        if ((bulkOnRuntime || pointRead) && pauseQueueAnnotationRead.exchange(false)) {
            queueAnnotationEntered.release();
            (void)queueAnnotationRelease.tryAcquire(1, 10000);
        }
    }
    if (event == SQLITE_TRACE_PROFILE && traceLegacyRadio
        && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/library.sqlite")
        && sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_RUN, 0) == 1) {
        // Startup validates declared columns without visiting a row. Each
        // selected column still receives one SQLITE_READ authorization.
        for (const auto suffix : {" FROM main.tracks LIMIT 0", " FROM main.user_track_flags LIMIT 0",
                " FROM main.user_track_ratings LIMIT 0", " FROM main.content_group_pins LIMIT 0"}) {
            if (query.startsWith("SELECT ") && query.endsWith(suffix))
                legacyRadioShapeColumns += sqlite3_column_count(sql);
        }
    }
    const bool media = query.startsWith("SELECT p.relative_path,i.public_id") && query.contains("i.public_id=?1");
    const bool summaryStream = query.startsWith("SELECT i.public_id,p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,r.absolute_path,p.relative_path");
    if (media && event == SQLITE_TRACE_STMT && catalogueTrace.pause) {
        char *expanded = sqlite3_expanded_sql(sql);
        const bool paused = QByteArrayView(expanded).contains(catalogueTrace.pausedFile) && catalogueTrace.pause.exchange(false);
        sqlite3_free(expanded);
        if (paused) {
            catalogueTrace.entered.release();
            (void)catalogueTrace.release.tryAcquire(1, 10000);
        }
    } else if (summaryStream && event == SQLITE_TRACE_ROW && catalogueTrace.pause) {
        const auto *id = reinterpret_cast<const char *>(sqlite3_column_text(sql, 0));
        const int len = sqlite3_column_bytes(sql, 0);
        if (id && QByteArrayView(id, len) == catalogueTrace.pausedFile && catalogueTrace.pause.exchange(false)) {
            catalogueTrace.entered.release();
            (void)catalogueTrace.release.tryAcquire(1, 10000);
        }
    }
    if (radioRuntimeTrace.measure && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/core.sqlite")) {
        const QString threadName = QThread::currentThread()->objectName();
        const bool isRuntime = threadName == u"muzaiten-runtime"_s;
        const bool isRadioWorker = threadName == u"muzaiten-radio"_s;
        if (isRuntime) {
            if (event == SQLITE_TRACE_PROFILE) {
                ++radioRuntimeTrace.runtimeCoreStatements;
                if (query.startsWith("SELECT r.absolute_path,p.relative_path,i.public_id")
                    || query == "SELECT canonical,body FROM ops_source_group"
                    || (query.contains("FROM entity e") && query.contains("e.kind='file'"))
                    || (query.contains("FROM ops_file_root r") && query.contains("CROSS JOIN ops_file_placement p")
                        && !query.contains("WHERE r.absolute_path=?1"))) {
                    ++radioRuntimeTrace.runtimeCatalogueScans;
                }
            } else if (event == SQLITE_TRACE_ROW) {
                if (!query.isEmpty() && !query.startsWith("PRAGMA ")
                    && !query.startsWith("SELECT sql FROM sqlite_master")) {
                    ++radioRuntimeTrace.runtimeDataRows;
                    if (query.contains("ops_file_placement") || query.contains("ops_file_capture")
                        || query.contains("ops_file_locator")) {
                        ++radioRuntimeTrace.runtimeFileRows;
                    }
                    if (query.contains("ops_source_group")) {
                        ++radioRuntimeTrace.runtimeSourceGroupRows;
                    }
                    std::scoped_lock lock(radioRuntimeTrace.mutex);
                    radioRuntimeTrace.runtimeRowsBySql[QByteArray(query.data(), query.size())] += 1;
                }
            }
        } else if (isRadioWorker && event == SQLITE_TRACE_ROW) {
            if (!query.isEmpty() && !query.startsWith("PRAGMA ")
                && !query.startsWith("SELECT sql FROM sqlite_master")) {
                ++radioRuntimeTrace.workerCoreRows;
            }
        }
    }
    if (catalogueTrace.measure && QByteArrayView(sqlite3_db_filename(db, "main")).endsWith("/core.sqlite")) {
        if (event == SQLITE_TRACE_PROFILE) {
            ++catalogueTrace.sql;
            catalogueTrace.vm += sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_VM_STEP, 1);
            if (query.startsWith("SELECT r.absolute_path,p.relative_path,i.public_id")) ++catalogueTrace.enumerations;
        } else if (media && event == SQLITE_TRACE_ROW) {
            ++catalogueTrace.mediaRows;
            catalogueTrace.bytes += sqlite3_column_bytes(sql, 0) + sqlite3_column_bytes(sql, 1) + sqlite3_column_bytes(sql, 7);
        }
    }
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
    if (traceLegacyRadio) {
        sqlite3_set_authorizer(db, [](void *context, int operation, const char *table, const char *, const char *, const char *) {
            auto *connection = static_cast<sqlite3 *>(context);
            if (operation == SQLITE_READ && table
                && QByteArrayView(sqlite3_db_filename(connection, "main")).endsWith("/library.sqlite")) {
                const QByteArrayView name(table);
                if (name == "tracks" || name == "user_track_flags" || name == "user_track_ratings" || name == "content_group_pins")
                    ++legacyRadioStatements;
            }
            return SQLITE_OK;
        }, db);
    }
    sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE | SQLITE_TRACE_ROW, traceDirectory, db);
    return SQLITE_OK;
}

QByteArray mpdRejectionFile;

int installMpdRejection(sqlite3 *db, char **error, const sqlite3_api_routines *)
{
    if (QByteArrayView(sqlite3_db_filename(db, "main")) != QByteArrayView(mpdRejectionFile)
        || sqlite3_db_readonly(db, "main") != 0) return SQLITE_OK;
    return sqlite3_exec(db, R"(CREATE TEMP TRIGGER fixture_mpd_reject BEFORE INSERT ON main.mpd_import_tracks
        WHEN NEW.uri='reject.flac' BEGIN SELECT RAISE(ABORT,'fixture rejected MPD batch'); END)",
        nullptr, nullptr, error);
}

const auto mpdRejection = reinterpret_cast<void (*)()>(installMpdRejection);

const auto instrument = reinterpret_cast<void (*)()>(installTrace);

} // namespace

class LocalFileExplorerTest final : public QObject {
    Q_OBJECT
private slots:
    void selectedDesktopJourney();
    void pendingExplorerPlaybackRefusalAndSupersession_data();
    void pendingExplorerPlaybackRefusalAndSupersession();
    void measuredNarrowAndWideReads();
    void selectedCataloguePanels();
    void freshAlbum_data();
    void freshAlbum();
    void largeCatalogueProjection();
    void selectedSearch();
    void selectedMpdImport();
    void corePlaylistParity();
    void corePlaylistLazyLoading();
    void playlistPickerActivation_data();
    void playlistPickerActivation();
    void playlistOriginalCandidates();
    void coreQueueParity();
    void coreQueueDesktop();
    void coreQueueRatingsAndLegacyPaths();
    void checkpointQueueListens();
    void coreHistoryParity();
    void coreFlagsParity();
    void portableTrackAnnotationsRequireAcceptedFile();
    void coreRadioParity();
    void coreRadioRuntimePointLookups();
    void portableControls();
    void portableImportDesktop_data();
    void portableImportDesktop();
    void legacyPlaylistIngress();
    void personalRatingControls();
    void playerBarPersonalEditsSurviveFrontierAdvances();
    void optimisticCoalescedRatingUx();
    void ratingsAfterTagPublishAvoidRebuildsAndStaleErrors();
    void bulkRatingAndFlagPacingAndShutdownFlush();
    void remoteMetadataRedaction();
    void coreHistoryDesktop();
    void sharingPrivacyOccurrenceExtensions();
    void bootAndBrowsePerformanceRegressions();
    void coreAlbumRatingsAndSorting();
    void unknownAndAlbumlessGrouping();
    void multiArtistSplitAndSidebarGrouping();
    void fileSummaryBackfillAndActiveRatingsParity();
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
        QSignalSpy dispatched(desktop.client()->player(), &PlayerClient::currentIndexChanged);
        QVERIFY(activate(tree, 1));
        QTRY_COMPARE(activated.size(), 1);
        const auto pending = qvariant_cast<Track>(activated.takeFirst().at(0));
        QCOMPARE(pending.path, first);
        QVERIFY(pending.localFile);
        QVERIFY(pending.title.isEmpty());
        // The pending row's single activation must start the exact file even
        // with automatic fill paused. No directory fill or second click helps it.
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, first);
        const auto started = desktop.client()->player()->currentTrack();
        QVERIFY(started.localFile);
        QCOMPARE(started.localFile->id, pending.localFile->id);
        QCOMPARE(started.localFile->placementVersion, pending.localFile->placementVersion + 1);
        QCOMPARE(started.localFile->observed, pending.localFile->observed);
        QCOMPARE(started.title, u"Shared title"_s);
        QVERIFY(desktop.drain());
        QCOMPARE(activated.size(), 0);
        QCOMPARE(dispatched.size(), 1);
        QCOMPARE(dispatched.front().at(1).toBool(), true);
        QCOMPARE(desktop.client()->player()->queue().size(), 1);
        {
            const auto corePath = domain::CorePath::checked(profile, generation);
            QVERIFY(corePath);
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto sibling = core->pendingFileRead(QFile::encodeName(second).toStdString());
            QVERIFY(sibling && *sibling);
        }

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
        QVERIFY(staleSelection.localFile && !staleSelection.localCatalogue);
        const auto queued = desktop.client()->player()->queue().size();
        window->statusBar()->clearMessage();
        view->playNextRequested({staleSelection});
        QTRY_VERIFY(window->statusBar()->currentMessage().contains(u"have changed"_s));
        QCOMPARE(desktop.client()->player()->queue().size(), queued);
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
        QTRY_COMPARE(desktop.client()->player()->currentTrack().localFile, retagged.localFile);

        // A file-instance row also belongs to Core when it has no catalogue membership.
        QVERIFY(!retagged.localCatalogue);
        view->trackRatingChangeRequested(retagged, 43);
        const auto corePath = domain::CorePath::checked(profile, generation);
        QVERIFY(corePath);
        QTRY_VERIFY([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto selection = core->ratingSelection(QFile::encodeName(second).toStdString());
            const auto installation = core->installation();
            if (!selection || !*selection || !installation) return false;
            const std::array subjects{(**selection).recording};
            const auto ratings = core->personalViews(installation->listener, subjects);
            return ratings && ratings->front().active.score == 43u;
        }());
        QVERIFY(desktop.drain());
        QObject ratingRead;
        std::optional<Async::Result<bool>> legacyRating;
        desktop.client()->queryValue(&ratingRead, [second](AppCore &core) {
            return core.database()->trackRatingSnapshot(second).hasUserRating;
        }, [&](auto result) { legacyRating = std::move(result); });
        QTRY_VERIFY(legacyRating && legacyRating->ok());

        bool offeredCorePicker = false;
        QTimer closePicker;
        closePicker.setInterval(10);
        connect(&closePicker, &QTimer::timeout, window, [&] {
            if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                offeredCorePicker = true;
                dialog->reject();
            }
        });
        closePicker.start();
        view->addToPlaylistRequested({retagged});
        QTRY_VERIFY(offeredCorePicker);
        QVERIFY(!*legacyRating->value);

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

void LocalFileExplorerTest::pendingExplorerPlaybackRefusalAndSupersession_data()
{
    QTest::addColumn<bool>("stopPlayback");
    QTest::newRow("newer-play") << false;
    QTest::newRow("stop") << true;
}

void LocalFileExplorerTest::pendingExplorerPlaybackRefusalAndSupersession()
{
    QFETCH(bool, stopPlayback);
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto profile = StoreGeneration::select().profile();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(profile, generation));
    const auto old = media.filePath(u"02-delayed.wav"_s);
    const auto latest = media.filePath(u"03-latest.wav"_s);
    QVERIFY(taggedAudio(old, nullptr, "Delayed"));
    QVERIFY(taggedAudio(latest, nullptr, "Latest"));
    QFile broken(media.filePath(u"01-broken.wav"_s));
    QVERIFY(broken.open(QIODevice::WriteOnly));
    QVERIFY(broken.write("Invalid audio") > 0);
    broken.close();

    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    const auto root = media.path();
    std::function<void()> supersede;
    QObject captureEvents;
    connect(desktop.client(), &CoreClient::scanFinished, &captureEvents, [&](const ScanOutcome &outcome) {
        if (!outcome.priorityRequest.isNull() && supersede) {
            QCOMPARE(outcome.indexed, 1);
            auto action = std::exchange(supersede, {});
            action();
        }
    });
    desktop.showWindow();
    QVERIFY(awaitScan(desktop, root, true));
    auto *window = desktop.window();
    window->showDemoFileExplorer(true, root, {});
    auto *view = libraryExplorer(window);
    QVERIFY(view);
    auto *tree = view->findChild<QTreeWidget *>();
    QVERIFY(tree);
    QTRY_COMPARE(labels(tree), (QStringList{u"01-broken.wav"_s, u"02-delayed.wav"_s, u"03-latest.wav"_s}));
    QSignalSpy dispatched(desktop.client()->player(), &PlayerClient::currentIndexChanged);

    // An unreadable pending file settles visibly and never enters the queue.
    QVERIFY(activate(tree, 0));
    QTRY_VERIFY(window->statusBar()->currentMessage().contains(u"Could not play 01-broken.wav"_s));
    QVERIFY(dispatched.isEmpty());
    QVERIFY(desktop.client()->player()->queue().isEmpty());

    // Supersede the original Play after the read commits and before the
    // window receives its completion. A refresh can replace the tree items.
    const auto rows = [&] { return labels(tree); };
    QTRY_VERIFY(rows().contains(u"02-delayed.wav"_s) && rows().contains(u"03-latest.wav"_s));
    const auto newer = tree->topLevelItem(rows().indexOf(u"03-latest.wav"_s))->data(0, Qt::UserRole + 2).value<Track>();
    QCOMPARE(newer.path, latest);
    supersede = [&] {
        if (stopPlayback) desktop.client()->player()->stop();
        else view->trackActivated(newer);
    };
    QVERIFY(activate(tree, rows().indexOf(u"02-delayed.wav"_s)));
    QTRY_VERIFY(!supersede);
    if (stopPlayback) {
        bool readerDrained = false;
        QObject probe;
        desktop.reader()->localDirectory(&probe, 1, root, [&](auto) { readerDrained = true; });
        QTRY_VERIFY(readerDrained);
        QVERIFY(desktop.drain());
        QVERIFY(dispatched.isEmpty());
        QVERIFY(desktop.client()->player()->queue().isEmpty());
    } else {
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, latest);
        QVERIFY(desktop.drain());
        QCOMPARE(dispatched.size(), 1);
        QCOMPARE(desktop.client()->player()->queue().size(), 1);
    }
    QVERIFY(desktop.shutdown());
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

void LocalFileExplorerTest::selectedCataloguePanels()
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

    const auto root = media.filePath(u"Catalogue"_s);
    constexpr auto foreign = "f22ea1d5-1d91-4eda-a5c5-ba0573f2d9c4";
    EditionFixture first, second, independent;
    second.artist = first.artist;
    first.firstCopies = {root + u"/edition-a/opening.wav"_s, root + u"/edition-a/other-copy.wav"_s};
    first.second = root + u"/edition-a/second-medium.wav"_s;
    second.firstCopies = {root + u"/edition-b/opening.wav"_s};
    independent.firstCopies = {root + u"/third-artist/opening.wav"_s};
    for (const auto &file : first.firstCopies + second.firstCopies + independent.firstCopies)
        QVERIFY(taggedAudio(file, foreign, "Same opening", "1/1", "1/2"));
    QVERIFY(taggedAudio(first.second, foreign, "Second medium", "1/1", "2/2"));
    QVERIFY(seedEditions(profile, generation, root, {first, second, independent}));

    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] { sqlite3_cancel_auto_extension(instrument); });
    const auto narrow = [&](MusicExplorerView *explorer, const char *label) {
        catalogueTrace.sql = 0;
        catalogueTrace.vm = 0;
        catalogueTrace.enumerations = 0;
        catalogueTrace.mediaRows = 0;
        catalogueTrace.bytes = 0;
        catalogueTrace.measure = true;
        const QScopeGuard stop([] { catalogueTrace.measure = false; });
        QElapsedTimer clock;
        clock.start();
        explorer->selectAlbumTitle(first.release, false);
        QTRY_COMPARE(explorer->trackRowCount(), 3);
        struct rusage use {};
        getrusage(RUSAGE_SELF, &use);
        qInfo("%s: Core SQL %d, VM steps %d, member rows %d, path/id/archive bytes %lld, elapsed ms %lld, peak RSS KiB %ld",
            label, catalogueTrace.sql.load(), catalogueTrace.vm.load(), catalogueTrace.mediaRows.load(),
            static_cast<long long>(catalogueTrace.bytes.load()), static_cast<long long>(clock.elapsed()), use.ru_maxrss);
        QCOMPARE(catalogueTrace.enumerations.load(), 0);
        QCOMPARE(catalogueTrace.mediaRows.load(), 3);
    };
    LocalFileIdentity selectedCopy;
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(root)));
            QVERIFY(core.database()->upsertTrack(decoy(first.firstCopies.first())));
            const auto source = core.database()->upsertMediaSource(u"mpd"_s, u"fixture"_s, root, {});
            QVERIFY(source > 0);
            MpdTrack mpd;
            mpd.uri = u"edition-a/opening.wav"_s;
            mpd.artistName = u"MPD performer"_s;
            mpd.albumArtistName = u"Legacy MPD decoy"_s;
            mpd.albumTitle = u"MPD release"_s;
            mpd.title = u"Legacy MPD row"_s;
            QVERIFY(core.database()->upsertMpdTrack(source, mpd));
        });
        QVERIFY(desktop.drain());
        desktop.showWindow();
        QVERIFY(importMpdFixture(desktop, root,
            "file: edition-a/opening.wav\nTitle: MPD row\nArtist: MPD performer\n"
            "AlbumArtist: MPD artist\nAlbum: MPD release\n"));
        auto *window = desktop.window();
        window->resize(1160, 760);
        window->activateWindow();
        auto *sidebar = window->findChild<ArtistSidebar *>();
        auto *grid = window->findChild<AlbumGrid *>();
        auto *tracks = window->findChild<TrackTable *>();
        QVERIFY(sidebar && grid && tracks);
        QVERIFY(awaitScan(desktop, root));
        QTRY_COMPARE_WITH_TIMEOUT(sidebar->rowCount(), 2, 10000);
        auto *artists = qobject_cast<QListView *>(sidebar->navigationWidget());
        QVERIFY(artists);
        for (int row = 0; row < sidebar->rowCount(); ++row)
            QCOMPARE(artists->model()->index(row, 0).data().toString(), u"Colliding artist"_s);
        for (int row = 0; row < sidebar->rowCount(); ++row) {
            sidebar->setCurrentRow(row);
            if (sidebar->currentArtistKey().endsWith(first.artist)) break;
        }
        QVERIFY(sidebar->currentArtistKey().endsWith(first.artist));
        sidebar->activateCurrentArtist();
        QTRY_COMPARE(grid->rowCount(), 2);
        QCOMPARE(grid->rowCount(), 2);
        const int a = albumRow(grid, first.release);
        const int b = albumRow(grid, second.release);
        QVERIFY(a >= 0 && b >= 0 && a != b);
        QCOMPARE(grid->model()->index(a, 0).data().toString(), u"Colliding edition"_s);
        QCOMPARE(grid->model()->index(b, 0).data().toString(), u"Colliding edition"_s);
        QVERIFY(grid->model()->index(a, 0).data(Qt::ToolTipRole).toString().startsWith(u"2 tracks"_s));

        QVERIFY(Search::firstPanelMatchRow(sidebar->searchDocuments(), u"Colliding artist"_s) >= 0);
        QVERIFY(Search::firstPanelMatchRow(grid->searchDocuments(), u"Colliding edition"_s) >= 0);
        grid->setCurrentRow(a);
        grid->markCurrentAlbum();
        grid->setCurrentRow(b);
        grid->markCurrentAlbum();
        const auto marked = grid->albumTitlesForAction();
        QCOMPARE(marked.size(), 2);
        QVERIFY(marked.contains(first.release) && marked.contains(second.release));
        grid->unmarkAllAlbums();

        grid->setCurrentRow(a);
        const auto secondRect = grid->visualRect(grid->model()->index(b, 0));
        QVERIFY(secondRect.isValid());
        bool choseContextAction = false;
        QTimer::singleShot(0, grid, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions()) {
                if (action->text() != u"Add to queue") continue;
                action->trigger();
                choseContextAction = true;
                break;
            }
            menu->close();
        });
        grid->customContextMenuRequested(secondRect.center());
        QVERIFY(choseContextAction);
        QTRY_COMPARE(desktop.client()->player()->queue().size(), 1);
        const auto editionB = desktop.client()->player()->queue().first();
        QCOMPARE(editionB.path, second.firstCopies.first());
        QVERIFY(editionB.localCatalogue);
        QCOMPARE(editionB.localCatalogue->release, second.release);
        QCOMPARE(editionB.localCatalogue->slot, second.slot1);
        QCOMPARE(editionB.localCatalogue->recording, second.recording1);
        QCOMPARE(editionB.musicBrainz.releaseId, QString::fromLatin1(foreign));

        grid->setCurrentRow(a);
        grid->addCurrentAlbumToQueue();
        QTRY_COMPARE(desktop.client()->player()->queue().size(), 3);
        QCOMPARE(desktop.client()->player()->queue().at(1).localCatalogue->slot, first.slot1);
        QCOMPARE(desktop.client()->player()->queue().at(2).localCatalogue->slot, first.slot2);

        grid->setCurrentRow(a);
        grid->activateCurrentAlbum();
        QTRY_COMPARE(tracks->rowCount(), 3);
        int copyRow = -1;
        for (int row = 0; row < tracks->rowCount(); ++row) {
            const auto track = panelTrack(tracks, row);
            QVERIFY(track.localCatalogue && track.localFile);
            QCOMPARE(track.localCatalogue->release, first.release);
            QCOMPARE(track.albumArtistName, u"Colliding artist"_s);
            QVERIFY(track.artistName.contains(u"Guest performer"_s));
            if (track.path == first.firstCopies.at(1)) copyRow = row;
        }
        QVERIFY(copyRow >= 0);
        tracks->setCurrentRow(copyRow);
        tracks->activateCurrentTrack();
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, first.firstCopies.at(1));
        QCOMPARE(desktop.client()->player()->currentTrack().localCatalogue->recording, first.recording1);
        selectedCopy = *desktop.client()->player()->currentTrack().localFile;
        QVERIFY(saveShot(window, u"05-core-catalogue-panels"_s));

        QVERIFY(triggerShortcut(window, u"2"_s));
        QTRY_VERIFY(window->findChild<MusicExplorerView *>());
        auto *explorer = window->findChild<MusicExplorerView *>();
        QTRY_COMPARE(explorer->rowCount(), 2);
        explorer->selectAlbumTitle(second.release, false);
        QTRY_COMPARE(explorer->trackRowCount(), 1);
        QCOMPARE(panelTrack(explorer->trackNavigationWidget(), 0).localCatalogue->release, second.release);
        QVERIFY(triggerShortcut(window, u"o"_s));
        QTRY_COMPARE(explorer->expandedAlbumKey(), first.release);
        QTRY_COMPARE(explorer->trackRowCount(), 3);
        QTRY_COMPARE(panelTrack(explorer->trackNavigationWidget(), explorer->currentTrackRow()).path, first.firstCopies.at(1));
        QCOMPARE(panelTrack(explorer->trackNavigationWidget(), 0).localCatalogue->release, first.release);
        QVERIFY(saveShot(window, u"06-core-music-explorer"_s));

        // Block an in-flight read for A, then expand the equal-titled B.
        // The GUI remains live and B's row owns the reply.
        catalogueTrace.pausedFile = selectedCopy.id.toUtf8();
        catalogueTrace.pause = true;
        const QScopeGuard resume([] {
            if (!catalogueTrace.pause.exchange(false)) catalogueTrace.release.release();
        });
        explorer->refreshExpandedTracks();
        QTRY_VERIFY(catalogueTrace.entered.available() == 1);
        catalogueTrace.entered.acquire();
        explorer->selectAlbumTitle(second.release, false);
        QCOMPARE(explorer->trackRowCount(), 0);
        bool uiAwake = false;
        QElapsedTimer pause;
        pause.start();
        QTimer::singleShot(0, window, [&] { uiAwake = true; });
        QTRY_VERIFY(uiAwake);
        qInfo() << "Catalogue UI processed a timer while the reader was paused in" << pause.elapsed() << "ms";
        QVERIFY(retagAudio(second.firstCopies.first(), "Concurrent performer"));
        QVERIFY(awaitScan(desktop, root));
        catalogueTrace.release.release();
        QTRY_COMPARE(explorer->trackRowCount(), 1);
        QCOMPARE(panelTrack(explorer->trackNavigationWidget(), 0).localCatalogue->release, second.release);
        QCOMPARE(panelTrack(explorer->trackNavigationWidget(), 0).artistName, u"Concurrent performer"_s);

        narrow(explorer, "Catalogue narrow");

        explorer->selectAlbumTitle(first.release, false);
        QTRY_COMPARE(explorer->trackRowCount(), 3);
        auto *expanded = explorer->trackNavigationWidget();
        Track oldCopy;
        for (int row = 0; row < expanded->rowCount(); ++row) {
            const auto track = panelTrack(expanded, row);
            if (track.path == first.firstCopies.at(1)) oldCopy = track;
        }
        QVERIFY(oldCopy.localFile && oldCopy.localCatalogue);
        QVERIFY(retagAudio(oldCopy.path, "Retagged performer", "Candidate title"));
        desktop.client()->player()->clearAll();
        QTRY_VERIFY(desktop.client()->player()->queue().isEmpty());
        expanded->trackActivated(oldCopy);
        QTRY_VERIFY(window->statusBar()->currentMessage().contains(u"files have changed"_s));
        QVERIFY(desktop.client()->player()->queue().isEmpty());
        QVERIFY(awaitScan(desktop, root));
        QTRY_VERIFY([&] {
            for (int row = 0; row < expanded->rowCount(); ++row) {
                const auto current = panelTrack(expanded, row);
                if (current.path == oldCopy.path && current.artistName == u"Retagged performer"
                    && current.localFile && current.localCatalogue) {
                    return current.localFile->id == oldCopy.localFile->id
                        && current.localCatalogue->release == first.release
                        && current.localCatalogue->slot == first.slot1;
                }
            }
            return false;
        }());
        QCOMPARE(explorer->expandedAlbumTitle(), u"Colliding edition"_s);

        const auto offline = media.filePath(u"Offline"_s);
        QVERIFY(QDir().rename(root, offline));
        (void)awaitScan(desktop, root);
        QTRY_COMPARE_WITH_TIMEOUT(sidebar->rowCount(), 0, 10000);
        QTRY_COMPARE(explorer->rowCount(), 0);
        QVERIFY(QDir().rename(offline, root));
        QVERIFY(awaitScan(desktop, root));
        QTRY_COMPARE_WITH_TIMEOUT(sidebar->rowCount(), 2, 10000);
        auto *tabs = sidebar->findChild<QTabBar *>();
        QVERIFY(tabs);
        tabs->setCurrentIndex(1);
        QTRY_COMPARE(sidebar->rowCount(), 1);
        QCOMPARE(sidebar->currentArtistName(), u"MPD artist"_s);
        QTRY_COMPARE(grid->currentAlbumTitle(), u"MPD release"_s);
        tabs->setCurrentIndex(0);
        QTRY_COMPARE(sidebar->rowCount(), 2);
        QVERIFY(sidebar->currentArtistKey().endsWith(first.artist));
        QVERIFY(desktop.shutdown());
    }
    {
        QElapsedTimer restart;
        restart.start();
        catalogueTrace.sql = 0;
        catalogueTrace.vm = 0;
        catalogueTrace.enumerations = 0;
        catalogueTrace.measure = true;
        const QScopeGuard stop([] { catalogueTrace.measure = false; });
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
        auto *grid = desktop.window()->findChild<AlbumGrid *>();
        QTRY_COMPARE(sidebar->rowCount(), 2);
        QVERIFY(sidebar->currentArtistKey().endsWith(first.artist));
        QTRY_COMPARE(grid->rowCount(), 2);
        catalogueTrace.measure = false;
        qInfo() << "Catalogue restart to visible albums" << restart.elapsed() << "ms, Core SQL"
                << catalogueTrace.sql.load() << "VM steps" << catalogueTrace.vm.load()
                << "placement enumerations" << catalogueTrace.enumerations.load();
        QObject context;
        std::optional<Async::Result<LibraryReader::CatalogueRows>> reopened;
        desktop.reader()->localCatalogue(&context, 1,
            {LibraryReader::CatalogueQuery::Page::Tracks, sidebar->currentArtistKey(), {first.release}},
            [&](auto result) { reopened = std::move(result); });
        QTRY_VERIFY(reopened && reopened->ok());
        const auto found = std::ranges::find(reopened->value->tracks, first.firstCopies.at(1), &Track::path);
        QVERIFY(found != reopened->value->tracks.end());
        QCOMPARE(found->localFile->id, selectedCopy.id);
        QCOMPARE(found->localCatalogue->slot, first.slot1);
        QVERIFY(desktop.shutdown());
    }
    const auto alias = mintId("link");
    const auto [from, to] = std::minmax(first.artist, independent.artist);
    QVERIFY(seedEditions(profile, generation, {}, {}, FixtureArtistAlias{alias, from, to, {}}));
    const auto expectArtists = [&](int artists, int largestAlbumCount, bool measureGrowth) {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
        auto *list = qobject_cast<QListView *>(sidebar->navigationWidget());
        QTRY_VERIFY(sidebar->currentArtistKey().startsWith(u"core-artist/"));
        QTRY_COMPARE(sidebar->rowCount(), artists);
        int largest = 0;
        for (int row = 0; row < artists; ++row)
            largest = std::max(largest, list->model()->index(row, 0).data(Qt::UserRole + 1).toInt());
        QCOMPARE(largest, largestAlbumCount);
        if (measureGrowth) {
            QVERIFY(sidebar->selectArtist(u"core-artist/"_s + first.artist));
            sidebar->activateCurrentArtist();
            QVERIFY(triggerShortcut(desktop.window(), u"2"_s));
            auto *explorer = desktop.window()->findChild<MusicExplorerView *>();
            QVERIFY(explorer);
            QTRY_COMPARE(explorer->rowCount(), 2);
            explorer->selectAlbumTitle(second.release, false);
            QTRY_COMPARE(explorer->trackRowCount(), 1);
            narrow(explorer, "Catalogue narrow before unrelated placements");
            const auto unrelated = media.filePath(u"Unrelated"_s);
            QVERIFY(QDir().mkpath(unrelated));
            for (int i = 0; i < 1024; ++i)
                QVERIFY(QFile::copy(second.firstCopies.first(), QDir(unrelated).filePath(QString::number(i) + u".wav"_s)));
            desktop.client()->post([unrelated](AppCore &core) {
                core.database()->saveScanRoot(scanRoot(unrelated));
            });
            QVERIFY(desktop.drain());
            QVERIFY(awaitScan(desktop, unrelated, true));
            QTRY_COMPARE_WITH_TIMEOUT(sidebar->rowCount(), 3, 10000);
            QVERIFY(sidebar->selectArtist(u"core-artist/"_s + first.artist));
            sidebar->activateCurrentArtist();
            QTRY_COMPARE(explorer->rowCount(), 2);
            explorer->selectAlbumTitle(second.release, false);
            QTRY_COMPARE(explorer->trackRowCount(), 1);
            narrow(explorer, "Catalogue narrow after 1024 unrelated placements");
        }
        QVERIFY(desktop.shutdown());
    };
    expectArtists(1, 3, false);
    QVERIFY(seedEditions(profile, generation, {}, {},
        FixtureArtistAlias{mintId("link"), from, to, alias}));
    expectArtists(2, 2, true);
}

void LocalFileExplorerTest::freshAlbum_data()
{
    QTest::addColumn<QString>("releaseCode");
    QTest::addColumn<bool>("hasDisc");
    QTest::newRow("tag-only") << QString() << true;
    QTest::newRow("stated-code") << u"f22ea1d5-1d91-4eda-a5c5-ba0573f2d9c4"_s << true;
    QTest::newRow("no-disc") << QString() << false;
}

void LocalFileExplorerTest::freshAlbum()
{
    QFETCH(QString, releaseCode);
    QFETCH(bool, hasDisc);
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto path = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto root = media.filePath(u"Library"_s);
    const auto opening = root + u"/Album/01.wav"_s;
    const auto finale = root + u"/Album/02.wav"_s;
    const auto code = releaseCode.toLatin1();
    const char *disc = hasDisc ? "1/1" : nullptr;
    QVERIFY(taggedAudio(opening, code.constData(), "Opening", "1/2", disc));
    QVERIFY(taggedAudio(finale, code.constData(), "Finale", "2/2", disc));

    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] { sqlite3_cancel_auto_extension(instrument); });
    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    desktop.client()->post([root](AppCore &core) { QVERIFY(core.database()->saveScanRoot(scanRoot(root))); });
    QVERIFY(desktop.drain());
    desktop.showWindow();
    QVERIFY(awaitScan(desktop, root));
    auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
    auto *grid = desktop.window()->findChild<AlbumGrid *>();
    auto *table = desktop.window()->findChild<TrackTable *>();
    QVERIFY(sidebar && grid && table);
    QTRY_COMPARE(sidebar->rowCount(), 1);
    QTRY_COMPARE(grid->rowCount(), 1);
    sidebar->setCurrentRow(0);
    sidebar->activateCurrentArtist();
    grid->setCurrentRow(0);
    QTRY_VERIFY(grid->currentAlbumKey().startsWith(u"core-obs-album/"_s));
    grid->activateCurrentAlbum();
    QTRY_COMPARE(table->rowCount(), 2);
    const auto a = panelTrack(table, 0);
    const auto b = panelTrack(table, 1);
    QVERIFY(a.localFile && b.localFile && a.localCatalogue && b.localCatalogue);
    QVERIFY(a.localFile->id != b.localFile->id);
    if (hasDisc) {
        QVERIFY(a.localCatalogue->slot != b.localCatalogue->slot);
    } else {
        QVERIFY(a.localCatalogue->slot.isEmpty() && b.localCatalogue->slot.isEmpty());
    }
    QVERIFY(a.localCatalogue->release != b.localCatalogue->release);
    QCOMPARE(a.localCatalogue->albumKey, b.localCatalogue->albumKey);
    grid->addCurrentAlbumToQueue();
    QTRY_COMPARE(desktop.client()->player()->queue().size(), 2);
    QCOMPARE(desktop.client()->player()->queue().at(0).path, opening);
    QCOMPARE(desktop.client()->player()->queue().at(1).path, finale);
    QVERIFY(saveShot(desktop.window(), u"07-fresh-core-album"_s));

    const auto revision = [&] {
        const auto core = domain::CoreStore::open(*path);
        return core ? core->localCatalogueRevision().value_or(domain::LocalCatalogueRevision{})
                    : domain::LocalCatalogueRevision{};
    };
    const auto warmed = revision();
    catalogueTrace.enumerations = 0;
    catalogueTrace.sql = 0;
    catalogueTrace.vm = 0;
    catalogueTrace.measure = true;
    const QScopeGuard stop([] { catalogueTrace.measure = false; });
    QVERIFY(awaitScan(desktop, root));
    QObject request;
    std::optional<Async::Result<LibraryReader::CatalogueRows>> read;
    desktop.reader()->localCatalogue(&request, 1, {LibraryReader::CatalogueQuery::Page::Artists},
        [&](auto result) { read = std::move(result); });
    QTRY_VERIFY(read && read->ok());
    QCOMPARE(read->value->artists.size(), 1);
    QCOMPARE(catalogueTrace.enumerations.load(), 0);
    QCOMPARE(revision(), warmed);
    qInfo() << "Warm browse and unchanged scan: SQL" << catalogueTrace.sql.load()
            << "VM steps" << catalogueTrace.vm.load() << "placement enumerations" << catalogueTrace.enumerations.load();
    catalogueTrace.measure = false;

    QVERIFY(taggedAudio(root + u"/Other/01.wav"_s, code.constData(), "Other copy", "1/2", disc));
    QVERIFY(taggedAudio(root + u"/Album/03.wav"_s, code.constData(), "Another first slot", "1/2", disc));
    QVERIFY(awaitScan(desktop, root));
    QTRY_COMPARE(sidebar->rowCount(), 1);
    QTRY_COMPARE(grid->rowCount(), 2);
    for (int row = 0; row < grid->rowCount(); ++row) {
        grid->setCurrentRow(row);
        if (grid->currentAlbumKey() == a.localCatalogue->albumKey) break;
    }
    QCOMPARE(grid->currentAlbumKey(), a.localCatalogue->albumKey);
    grid->albumSelectionNarrowRequested({grid->currentAlbumKey()});
    QTRY_COMPARE(table->rowCount(), 3);
    QVERIFY(revision().revision > warmed.revision);
    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::largeCatalogueProjection()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto path = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto root = media.filePath(u"Library"_s);
    const auto opening = root + u"/Selected/01.wav"_s;
    const auto finale = root + u"/Selected/02.wav"_s;
    QVERIFY(taggedAudio(opening, "", "Opening", "1/2", "1/1"));
    QVERIFY(taggedAudio(finale, "", "Finale", "2/2", "1/1"));
    QVERIFY(taggedAudio(root + u"/Template/template.wav"_s, "", "Template", "1/1", nullptr));
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.client()->post([root](AppCore &core) { QVERIFY(core.database()->saveScanRoot(scanRoot(root))); });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, root));
        QVERIFY(desktop.shutdown());
    }

    // Synthetic copies exercise summary cardinality. The narrow read below
    // hydrates real scanner captures with a native placement and slot witness.
    // Keep the WAL owner alive while the read-only catalogue uses the shared index.
    sqlite3 *db = nullptr;
    const QScopeGuard close([&] { sqlite3_close(db); });
    {
        const auto coreFile = QDir(stores.profile().data).filePath(
            u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
        const int opened = sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READWRITE, nullptr);
        QCOMPARE(opened, SQLITE_OK);
        const auto seeded = sqlite3_exec(db, R"(
            BEGIN IMMEDIATE;
            CREATE TEMP TABLE fixture_files AS
                WITH RECURSIVE numbers(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM numbers WHERE n<100000)
                SELECT 'file_00000000000000000000'||printf('%06d',n) AS id,
                    printf('Many/%04d/%0210d/%06d.wav',(n-1)/100,0,n) AS relative_path
                FROM numbers;
            CREATE TEMP TABLE fixture_capture AS
                SELECT p.root,c.* FROM ops_file_placement p JOIN ops_file_capture c ON c.file_rid=p.file_rid
                WHERE p.relative_path='Template/template.wav' AND c.track IS NULL;
            INSERT INTO identity(public_id,required_kind) SELECT id,'file' FROM fixture_files;
            INSERT INTO ops_file_placement(root,relative_path,file_rid,version,byte_size,
                mtime_seconds,mtime_nanoseconds,present,pending)
                SELECT c.root,f.relative_path,i.rid,c.version,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,1,0
                FROM fixture_files f JOIN identity i ON i.public_id=f.id CROSS JOIN fixture_capture c;
            INSERT INTO ops_file_capture(file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,recording,
                track,assignments,evidence,archive,archive_size,comparable,subject_evidence,observed_at)
                SELECT p.file_rid,c.version,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,c.recording,
                    c.track,c.assignments,c.evidence,c.archive,c.archive_size,c.comparable,c.subject_evidence,c.observed_at
                FROM fixture_capture c JOIN ops_file_placement p ON p.root=c.root
                WHERE p.relative_path GLOB 'Many/*';
            COMMIT;
        )", nullptr, nullptr, nullptr);
        QVERIFY2(seeded == SQLITE_OK, sqlite3_errmsg(db));
        QCOMPARE(sqlite3_changes(db), 100000);
    }

    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] { sqlite3_cancel_auto_extension(instrument); });
    catalogueTrace.enumerations = 0;
    catalogueTrace.mediaRows = 0;
    catalogueTrace.measure = true;
    const QScopeGuard stop([] { catalogueTrace.measure = false; });
    LibraryReader reader({stores.library(), stores.playlists(), stores.history(), stores.features()},
        std::make_shared<const domain::CorePath>(*path), nullptr);
    QObject requester;
    Async::Revision revision = 0;
    using Page = LibraryReader::CatalogueQuery::Page;
    using Reply = Async::Result<LibraryReader::CatalogueRows>;
    const auto read = [&](LibraryReader::CatalogueQuery query) {
        auto reply = std::make_shared<std::optional<Reply>>();
        reader.localCatalogue(&requester, ++revision, std::move(query), [reply](auto rows) { *reply = std::move(rows); });
        if (!QTest::qWaitFor([&] { return reply->has_value(); }, 45000))
            return Reply{.error = {u"timeout"_s, u"Catalogue read timed out"_s}};
        return std::move(**reply);
    };

    QElapsedTimer clock;
    clock.start();
    const auto artists = read({Page::Artists});
    QVERIFY2(artists.ok(), qPrintable(artists.error.message));
    QCOMPARE(artists.value->artists.size(), 1);
    QCOMPARE(artists.value->artists.first().albumCount, 1002);
    QCOMPARE(catalogueTrace.enumerations.load(), 1);
    QCOMPARE(catalogueTrace.mediaRows.load(), 0);
    struct rusage use {};
    getrusage(RUSAGE_SELF, &use);
    qInfo() << "Large synthetic catalogue first artist" << clock.elapsed() << "ms, peak RSS KiB" << use.ru_maxrss;

    const auto &artist = artists.value->artists.first();
    const auto albums = read({Page::Albums, artist.browseId});
    QVERIFY2(albums.ok(), qPrintable(albums.error.message));
    QCOMPARE(albums.value->albums.size(), 1002);
    int total = 0;
    QString albumKey;
    for (const auto &album : albums.value->albums) {
        total += album.trackCount;
        if (album.representativeDir == root + u"/Selected"_s) albumKey = album.browseId;
    }
    QCOMPARE(total, 100003);
    QVERIFY(!albumKey.isEmpty());
    QCOMPARE(catalogueTrace.mediaRows.load(), 0);

    const auto tracks = read({Page::Tracks, artist.browseId, {albumKey}});
    QVERIFY2(tracks.ok(), qPrintable(tracks.error.message));
    QCOMPARE(tracks.value->tracks.size(), 2);
    QCOMPARE(tracks.value->tracks.at(0).path, opening);
    QCOMPARE(tracks.value->tracks.at(1).path, finale);
    for (qsizetype i = 0; i < 2; ++i) {
        const auto &track = tracks.value->tracks.at(i);
        QCOMPARE(track.discNumber, 1);
        QCOMPARE(track.trackNumber, i + 1);
        QVERIFY(track.localCatalogue && !track.localCatalogue->slot.isEmpty());
        QVERIFY(!track.localCatalogue->sourceLinks.isEmpty() && !track.localCatalogue->playLinks.isEmpty());
    }
    QCOMPARE(catalogueTrace.enumerations.load(), 1);
    QCOMPARE(catalogueTrace.mediaRows.load(), 2);
}

// The menu action, browse and writer share the selected Core generation.
// Staged rows stay hidden through a rejected batch, cancellation and reopening.
void LocalFileExplorerTest::selectedMpdImport()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto path = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto coreFile = QDir(stores.profile().data).filePath(
        u"generations/%1/core.sqlite"_s.arg(QString::fromStdString(generation.text())));
    mpdRejectionFile = QFile::encodeName(coreFile);
    QCOMPARE(sqlite3_auto_extension(mpdRejection), SQLITE_OK);
    const QScopeGuard clearRejection([] { sqlite3_cancel_auto_extension(mpdRejection); });
    const auto localRoot = media.filePath(u"Local"_s);
    const auto localFile = QDir(localRoot).filePath(u"unrelated.wav"_s);
    const auto mpdRoot = media.filePath(u"Server"_s);
    QVERIFY(taggedAudio(localFile, nullptr, "Unrelated local title"));
    const auto albumTitles = [&](const QString &artist) -> QStringList {
        auto core = domain::CoreStore::open(path->corePath());
        if (!core) return {};
        auto tracks = core->mpdTracksForArtist(artist, {});
        if (!tracks) return {};
        QStringList titles;
        for (const auto &track : *tracks) titles.push_back(track.title);
        return titles;
    };
    const auto rating = [&](const Track &track) {
        auto core = domain::CoreStore::open(path->corePath());
        if (!core || !track.localCatalogue) return -2;
        const auto installation = core->installation();
        if (!installation) return -2;
        const std::array subjects{track.localCatalogue->recording.toStdString()};
        const auto views = core->personalViews(installation->listener, subjects);
        return views && views->front().active.score ? int(*views->front().active.score) : -1;
    };
    const auto stagedRows = [&](const QString &artist) {
        sqlite3 *db = nullptr;
        const auto opened = sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr);
        const QScopeGuard close([&] { sqlite3_close(db); });
        if (opened != SQLITE_OK) return -1;
        sqlite3_stmt *query = nullptr;
        if (sqlite3_prepare_v2(db, R"(SELECT count(*) FROM mpd_import_tracks t WHERE t.album_artist_name=?
            AND NOT EXISTS(SELECT 1 FROM mpd_catalogues c WHERE c.batch=t.batch))", -1, &query, nullptr) != SQLITE_OK)
            return -1;
        const QScopeGuard finalize([&] { sqlite3_finalize(query); });
        const auto text = artist.toUtf8();
        sqlite3_bind_text(query, 1, text.constData(), static_cast<int>(text.size()), SQLITE_TRANSIENT);
        return sqlite3_step(query) == SQLITE_ROW ? sqlite3_column_int(query, 0) : -1;
    };
    const QStringList oldTitles{u"Previous 1"_s};
    Track local;
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(localRoot)));
            QVERIFY(core.database()->upsertTrack(decoy(localFile)));
            const auto source = core.database()->upsertMediaSource(u"mpd"_s, u"local"_s, u"/legacy-decoy"_s, {});
            QVERIFY(source > 0);
            MpdTrack shadow;
            shadow.uri = u"shadow.flac"_s;
            shadow.title = u"Legacy MPD decoy"_s;
            shadow.albumArtistName = u"Shadow artist"_s;
            QVERIFY(core.database()->upsertMpdTrack(source, shadow));
        });
        QVERIFY(desktop.drain());
        desktop.showWindow();
        auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
        auto *tabs = sidebar ? sidebar->findChild<QTabBar *>() : nullptr;
        auto *table = desktop.window()->findChild<TrackTable *>();
        auto *action = mpdImportAction(desktop.window());
        QVERIFY(sidebar && tabs && table && action);
        QVERIFY(awaitScan(desktop, localRoot));
        QTRY_COMPARE(table->rowCount(), 1);
        local = panelTrack(table, 0);
        QVERIFY(local.localFile && local.localCatalogue);
        QVERIFY(!tabs->isTabEnabled(1));

        QSignalSpy finished(desktop.client(), &CoreClient::importMpdFinished);
        QSignalSpy progress(desktop.client(), &CoreClient::importMpdProgress);
        MpdLoopbackFixture initial;
        QVERIFY(initial.listen());
        configureMpd(desktop, initial, mpdRoot);
        action->trigger();
        QTRY_VERIFY(initial.requested());
        initial.send(MpdLoopbackFixture::listing(u"Previous artist"_s, 1, u"Previous"_s) + "OK\n");
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.front().at(0).toInt(), 1);
        QCOMPARE(finished.front().at(1).toString(), QString());
        QTRY_VERIFY(tabs->isTabEnabled(1));
        tabs->setCurrentIndex(1);
        QTRY_COMPARE(sidebar->currentArtistName(), u"Previous artist"_s);
        QTRY_COMPARE(panelTrack(table, 0).title, u"Previous 1"_s);
        QCOMPARE(panelTrack(table, 0).path, QDir(mpdRoot).filePath(u"Previous/1.flac"_s));
        QVERIFY(!panelTrack(table, 0).localFile);
        QVERIFY(!panelTrack(table, 0).localCatalogue);

        MpdLoopbackFixture rejected;
        QVERIFY(rejected.listen());
        configureMpd(desktop, rejected, mpdRoot);
        progress.clear();
        action->trigger();
        QTRY_VERIFY(rejected.requested());
        rejected.send(MpdLoopbackFixture::listing(u"Rejected artist"_s, 520, u"Rejected"_s));
        QTRY_VERIFY_WITH_TIMEOUT(!progress.isEmpty(), 3000);
        QCOMPARE(progress.front().at(0).toInt(), 512);
        QCOMPARE(stagedRows(u"Rejected artist"_s), 512);
        QCOMPARE(albumTitles(u"Previous artist"_s), oldTitles);
        QVERIFY(albumTitles(u"Rejected artist"_s).isEmpty());
        QCOMPARE(panelTrack(table, 0).title, u"Previous 1"_s);

        tabs->setCurrentIndex(0);
        QTRY_COMPARE(panelTrack(table, 0).title, u"Unrelated local title"_s);
        QElapsedTimer edit;
        edit.start();
        table->trackRatingChanged(local, 63);
        QTRY_COMPARE_WITH_TIMEOUT(rating(local), 63, 1500);
        const auto editMs = edit.elapsed();
        QVERIFY(finished.size() == 1);
        QVERIFY(editMs < 1000);
        qInfo() << "Selected Core rating committed during staged import, ms" << editMs;

        QTimer dismiss;
        connect(&dismiss, &QTimer::timeout, desktop.window(), [] {
            if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) dialog->accept();
        });
        dismiss.start(10);
        rejected.send("file: reject.flac\nTitle: Rejected insert\nOK\n");
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(finished.back().at(1).toString().contains(u"fixture rejected MPD batch"_s));
        QVERIFY(!finished.back().at(2).toBool());
        QCOMPARE(stagedRows(u"Rejected artist"_s), 512);
        QCOMPARE(albumTitles(u"Previous artist"_s), oldTitles);
        QVERIFY(albumTitles(u"Rejected artist"_s).isEmpty());

        MpdLoopbackFixture cancelled;
        QVERIFY(cancelled.listen());
        configureMpd(desktop, cancelled, mpdRoot);
        progress.clear();
        action->trigger();
        QTRY_VERIFY(cancelled.requested());
        cancelled.send(MpdLoopbackFixture::listing(u"Cancelled artist"_s, 520, u"Cancelled"_s));
        QTRY_VERIFY_WITH_TIMEOUT(!progress.isEmpty(), 3000);
        desktop.client()->post([](AppCore &core) { core.importService()->cancelMpd(); });
        QTRY_COMPARE(finished.size(), 3);
        QCOMPARE(finished.back().at(0).toInt(), 0);
        QCOMPARE(finished.back().at(1).toString(), QString());
        QVERIFY(finished.back().at(2).toBool());
        QCOMPARE(albumTitles(u"Previous artist"_s), oldTitles);
        QVERIFY(albumTitles(u"Cancelled artist"_s).isEmpty());
        QCOMPARE(stagedRows(u"Cancelled artist"_s), 512);
        QVERIFY(desktop.shutdown());
    }
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*path, domain::DomainOpen::ExistingPair, [&](auto value) { ready = std::move(value); });
        QTRY_VERIFY(ready.has_value());
        QVERIFY(*ready);
        MpdTrack other;
        other.uri = u"unrelated.flac"_s;
        other.title = u"Other source track"_s;
        other.albumArtistName = u"Other source"_s;
        const auto write = [&](MpdCatalogue::Step step) {
            std::optional<domain::CoreResult<bool>> result;
            const auto admitted = owner.submitMpdImport(this, std::move(step), {},
                [&](auto value) { result = std::move(value); });
            return admitted && QTest::qWaitFor([&] { return result.has_value(); }, 5000) && *result;
        };
        QVERIFY(write(MpdCatalogue::Stage{u"other-fixture-batch"_s, {other}}));
        QVERIFY(write(MpdCatalogue::Publish{u"other-fixture-batch"_s, u"other"_s, media.path(), {}}));
        bool closed = false;
        owner.close([&] { closed = true; });
        QTRY_VERIFY(closed);
    }
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
        auto *tabs = sidebar ? sidebar->findChild<QTabBar *>() : nullptr;
        auto *table = desktop.window()->findChild<TrackTable *>();
        auto *action = mpdImportAction(desktop.window());
        QVERIFY(sidebar && tabs && table && action);
        QCOMPARE(albumTitles(u"Previous artist"_s), oldTitles);
        QVERIFY(albumTitles(u"Cancelled artist"_s).isEmpty());
        QVERIFY(albumTitles(u"Rejected artist"_s).isEmpty());
        QCOMPARE(stagedRows(u"Cancelled artist"_s), 512);
        QTRY_VERIFY(panelTrack(table, 0).localFile && panelTrack(table, 0).localCatalogue);
        QCOMPARE(panelTrack(table, 0).localFile->id, local.localFile->id);
        QCOMPARE(panelTrack(table, 0).localCatalogue->recording, local.localCatalogue->recording);
        QCOMPARE(rating(local), 63);

        MpdLoopbackFixture retry;
        QVERIFY(retry.listen());
        configureMpd(desktop, retry, mpdRoot);
        QSignalSpy finished(desktop.client(), &CoreClient::importMpdFinished);
        QSignalSpy progress(desktop.client(), &CoreClient::importMpdProgress);
        action->trigger();
        QTRY_VERIFY(retry.requested());
        const int configured = qEnvironmentVariableIntValue("MUZAITEN_MPD_PROBE_ROWS");
        const int count = configured > 512 ? configured : 1200;
        const auto listing = MpdLoopbackFixture::listing(u"Replacement artist"_s, count, u"Replacement"_s);
        QElapsedTimer elapsed;
        elapsed.start();
        retry.send(listing);
        QTRY_VERIFY_WITH_TIMEOUT(!progress.isEmpty(), 3000);
        QCOMPARE(albumTitles(u"Previous artist"_s), oldTitles);
        retry.send("OK\n");
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);
        QCOMPARE(finished.front().at(0).toInt(), count);
        QCOMPARE(finished.front().at(1).toString(), QString());
        struct rusage usage {};
        getrusage(RUSAGE_SELF, &usage);
        qInfo() << "Selected Core MPD" << count << "rows, import ms" << elapsed.elapsed()
                << "WAL bytes" << QFileInfo(coreFile + u"-wal"_s).size() << "peak RSS KiB" << usage.ru_maxrss;

        QTRY_VERIFY(tabs->isTabEnabled(1));
        tabs->setCurrentIndex(1);
        QVERIFY(QTest::qWaitFor([&] { return sidebar->selectArtist(u"Replacement artist"_s); }, 3000));
        sidebar->activateCurrentArtist();
        QTRY_COMPARE(panelTrack(table, 0).title, u"Replacement 1"_s);
        QCOMPARE(panelTrack(table, 0).path, QDir(mpdRoot).filePath(u"Replacement/1.flac"_s));
        QCOMPARE(panelTrack(table, 0).durationMs, 12345);
        QCOMPARE(panelTrack(table, 0).trackNumber, 1);
        QCOMPARE(panelTrack(table, 0).discNumber, 2);
        QCOMPARE(panelTrack(table, 0).date, u"2024-11-02"_s);
        QCOMPARE(panelTrack(table, 0).musicBrainz.recordingId, u"00000000-0000-4000-8000-000000000004"_s);
        QCOMPARE(panelTrack(table, 0).musicBrainz.trackId, u"00000000-0000-4000-8000-000000000005"_s);
        QVERIFY(!panelTrack(table, 0).localFile);
        QVERIFY(!panelTrack(table, 0).localCatalogue);
        QCOMPARE(panelTrack(table, 0).effectiveRating0To100, Rating::unset);
        QVERIFY(albumTitles(u"Previous artist"_s).isEmpty());
        QCOMPARE(stagedRows(u"Cancelled artist"_s), 0);
        QVERIFY(albumTitles(u"Shadow artist"_s).isEmpty());
        QCOMPARE(albumTitles(u"Other source"_s), QStringList{u"Other source track"_s});

        MpdLoopbackFixture failed;
        QVERIFY(failed.listen());
        configureMpd(desktop, failed, mpdRoot);
        action->trigger();
        QTRY_VERIFY(failed.requested());
        failed.send("ACK [5@0] {listallinfo} fixture listing denied\n");
        QTRY_COMPARE(finished.size(), 2);
        QTRY_VERIFY(qobject_cast<QMessageBox *>(QApplication::activeModalWidget()));
        QVERIFY(desktop.shutdown());
    }
    const auto store = domain::CoreStore::open(path->corePath());
    QVERIFY(store);
    const auto reopened = store->mpdTracksForArtist(u"Replacement artist"_s, {});
    QVERIFY(reopened && !reopened->isEmpty());
    QCOMPARE(reopened->front().albumTitle, u"Imported album"_s);
    QCOMPARE(reopened->front().artistName, u"Performer"_s);
    QCOMPARE(reopened->front().musicBrainz.artistId, u"00000000-0000-4000-8000-000000000001"_s);
    QCOMPARE(reopened->front().musicBrainz.albumArtistId, u"00000000-0000-4000-8000-000000000002"_s);
    QCOMPARE(reopened->front().musicBrainz.releaseId, u"00000000-0000-4000-8000-000000000003"_s);
    QCOMPARE(rating(local), 63);
}

void LocalFileExplorerTest::selectedSearch()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    auto path = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto selected = std::make_shared<const domain::CorePath>(*path);
    const auto cache = Search::scopedCachePath(selected.get());
    const auto legacyCache = Search::scopedCachePath(nullptr);
    const auto sentinel = [](const QString &name) {
        QFile file(name);
        return file.open(QIODevice::WriteOnly) && file.write("sentinel") == 8;
    };
    QVERIFY(sentinel(legacyCache));
    const auto other = domain::CorePath::checked(stores.profile(), domain::GenerationId::mint());
    QVERIFY(other);
    const auto otherCache = Search::scopedCachePath(&*other);
    QVERIFY(cache != otherCache && sentinel(otherCache));
    const auto root = media.filePath(u"Search"_s);
    const auto file = root + u"/finale.wav"_s;
    QVERIFY(taggedAudio(file, nullptr, "Core Finale", "1/1", "1/1"));
    const auto score = [&](const Track &track) {
        const auto core = domain::CoreStore::open(*selected);
        if (!core || !track.localCatalogue) return -2;
        const auto installation = core->installation();
        if (!installation) return -2;
        const std::array subjects{track.localCatalogue->recording.toStdString()};
        const auto views = core->personalViews(installation->listener, subjects);
        if (!views) return -2;
        return views->front().active.score ? int(*views->front().active.score) : -1;
    };
    const auto record = [](QListView *list, int row = 0) {
        return list->model()->index(row, 0).data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>();
    };
    const auto showSearch = [](NavigationFixture &desktop) -> SearchView * {
        if (auto *view = desktop.window()->findChild<SearchView *>(); view && view->isVisible()) return view;
        desktop.window()->setFocus();
        if (!triggerShortcut(desktop.window(), u"4"_s)) return nullptr;
        return desktop.window()->findChild<SearchView *>();
    };
    const auto hit = [](SearchView *search) {
        for (const auto *label : search->findChildren<QLabel *>())
            if (label->toolTip().contains(u"Search cache: hit."_s)) return true;
        return false;
    };

    const auto decoyPath = stores.playlists().path();
    {
        PlaylistDatabase decoyDb(u"playlist-decoy"_s);
        QVERIFY(decoyDb.open(decoyPath));
        QVERIFY(decoyDb.createPlaylist(u"Legacy decoy playlist"_s) > 0);
    }
    QFile decoyFile(decoyPath);
    QVERIFY(decoyFile.open(QIODevice::ReadOnly));
    const auto decoyBytes = decoyFile.readAll();
    decoyFile.close();
    playlistStatements = 0;
    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] { sqlite3_cancel_auto_extension(instrument); });
    LocalFileIdentity identity;
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        desktop.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(root)));
            QVERIFY(core.database()->upsertTrack(decoy(file)));
            const auto source = core.database()->upsertMediaSource(u"mpd"_s, u"fixture"_s, root, {});
            QVERIFY(source > 0);
            MpdTrack track;
            track.uri = file;
            track.title = u"Legacy MPD Finale decoy"_s;
            QVERIFY(core.database()->upsertMpdTrack(source, track));
        });
        QVERIFY(desktop.drain());
        desktop.showWindow();
        QVERIFY(importMpdFixture(desktop, root, "file: " + file.toUtf8()
            + "\nTitle: MPD Finale\nAlbumArtist: MPD Artist\nAlbum: MPD release\n"));
        QVERIFY(awaitScan(desktop, root));
        auto *table = desktop.window()->findChild<TrackTable *>();
        QVERIFY(table);
        QTRY_COMPARE(table->rowCount(), 1);
        catalogueTrace.enumerations = 0;
        catalogueTrace.sql = 0;
        catalogueTrace.vm = 0;
        catalogueTrace.mediaRows = 0;
        catalogueTrace.bytes = 0;
        catalogueTrace.measure = true;
        const QScopeGuard finishCold([] { catalogueTrace.measure = false; });
        QElapsedTimer cold;
        cold.start();
        auto *search = showSearch(desktop);
        QVERIFY(search);
        auto *box = search->findChild<QLineEdit *>();
        auto *list = search->findChild<QListView *>();
        QVERIFY(box && list);
        box->setText(u"finale"_s);
        QTRY_COMPARE(list->model()->rowCount(), 2);
        QVERIFY(record(list, 0).source != record(list, 1).source);
        const auto mpdRow = record(list, record(list, 0).source == Search::TrackSource::Mpd ? 0 : 1);
        QCOMPARE(mpdRow.path, file);
        QVERIFY(!mpdRow.localFile && !mpdRow.localCatalogue);
        box->setText(u"title:core"_s);
        QTRY_COMPARE(list->model()->rowCount(), 1);
        const auto selectedRecord = record(list);
        QCOMPARE(selectedRecord.title, u"Core Finale"_s);
        QVERIFY(selectedRecord.localFile && selectedRecord.localCatalogue);
        identity = *selectedRecord.localFile;
        QTRY_VERIFY(Search::IndexCache::read(cache).ok);
        catalogueTrace.measure = false;
        struct rusage use {};
        getrusage(RUSAGE_SELF, &use);
        qInfo() << "Cold selected search: Core SQL" << catalogueTrace.sql.load()
                << "VM steps" << catalogueTrace.vm.load() << "placement enumerations" << catalogueTrace.enumerations.load()
                << "hydrated rows" << catalogueTrace.mediaRows.load() << "projected bytes" << catalogueTrace.bytes.load()
                << "cache bytes" << QFileInfo(cache).size() << "elapsed ms" << cold.elapsed() << "peak RSS KiB" << use.ru_maxrss;
        QVERIFY(saveShot(desktop.window(), u"08-selected-core-search"_s));
        table->trackRatingChanged(panelTrack(table, 0), 23);
        const auto track = Search::trackFromRecord(selectedRecord);
        QTRY_COMPARE(score(track), 23);
        QTRY_COMPARE(record(list).rating0To100, 23);
        bool choseRating = false;
        QTimer::singleShot(0, search, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions()) {
                if (action->text() != u"Rating"_s || !action->menu()) continue;
                for (auto *rating : action->menu()->actions()) {
                    if (rating->text() != u"★★★"_s) continue;
                    rating->trigger();
                    choseRating = true;
                    break;
                }
            }
            menu->close();
        });
        list->customContextMenuRequested(list->visualRect(list->model()->index(0, 0)).center());
        QVERIFY(choseRating);
        QTRY_COMPARE(score(track), 60);
        box->setText(u"rating:=60"_s);
        QTRY_COMPARE(record(list).rating0To100, 60);
        QTRY_VERIFY([&] {
            const auto cached = Search::IndexCache::read(cache);
            return cached.ok && std::ranges::any_of(cached.records, [](const auto &row) { return row.rating0To100 == 60; });
        }());
        const auto before = scanPathWitness(QFile::encodeName(cache).toStdString());
        QVERIFY(before);
        catalogueTrace.enumerations = 0;
        catalogueTrace.sql = 0;
        catalogueTrace.vm = 0;
        catalogueTrace.mediaRows = 0;
        catalogueTrace.measure = true;
        const QScopeGuard stop([] { catalogueTrace.measure = false; });
        QVERIFY(awaitScan(desktop, root));
        QTRY_VERIFY(hit(search));
        QTRY_COMPARE(record(list).rating0To100, 60);
        QCOMPARE(catalogueTrace.enumerations.load(), 0);
        QCOMPARE(scanPathWitness(QFile::encodeName(cache).toStdString()), before);
        qInfo() << "Warm search after unchanged scan: Core SQL" << catalogueTrace.sql.load()
                << "VM steps" << catalogueTrace.vm.load() << "placement enumerations" << catalogueTrace.enumerations.load()
                << "cache bytes" << QFileInfo(cache).size() << "cache rewrites 0";
        catalogueTrace.measure = false;

        QVERIFY(desktop.drain());
        QTest::keyClick(box, Qt::Key_Return, Qt::AltModifier);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().localFile, std::optional(identity));
        QTRY_COMPARE(desktop.client()->player()->currentTrack().localCatalogue, selectedRecord.localCatalogue);
        const auto count = desktop.client()->player()->queue().size();
        search->playNextRequested({Search::trackFromRecord(mpdRow), track});
        QTRY_COMPARE(desktop.client()->player()->queue().size(), count + 2);
        QCOMPARE(desktop.client()->player()->queue().at(count).title, u"MPD Finale"_s);
        QCOMPARE(desktop.client()->player()->queue().at(count + 1).localFile, std::optional(identity));

        search->propertiesRequested(track);
        QTRY_VERIFY(desktop.window()->findChild<TrackPropertiesDialog *>());
        desktop.window()->findChild<TrackPropertiesDialog *>()->close();
        search->findInLibraryRequested(track);
        QTRY_VERIFY(table->isVisible() && table->currentIndex().isValid());
        QCOMPARE(panelTrack(table, table->currentIndex().row()).localFile, std::optional(identity));
        QCOMPARE(showSearch(desktop), search);
        box->setText(u"legacy decoy"_s);
        QTRY_COMPARE(list->model()->rowCount(), 0);

        const auto readPlaylist = [&]() -> std::optional<domain::CorePlaylist> {
            auto core = domain::CoreStore::open(*selected);
            if (!core) return {};
            auto rows = core->playlists();
            if (!rows || rows->size() != 1) return {};
            return std::move(rows->front());
        };
        const auto choosePlaylist = [&](auto action, const QString &name) {
            bool accepted = false;
            QTimer timer;
            connect(&timer, &QTimer::timeout, desktop.window(), [&] {
                if (auto *picker = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                    picker->setTextValue(name);
                    picker->accept();
                    accepted = true;
                }
            });
            timer.start(10);
            action();
            return QTest::qWaitFor([&] { return accepted; }, 5000);
        };
        QVERIFY(choosePlaylist([&] { table->addToPlaylistRequested({track}); }, u"Private choice"_s));
        QTRY_VERIFY(readPlaylist() && readPlaylist()->itemCount == 1);
        QVERIFY(choosePlaylist([&] { search->addToPlaylistRequested({track}); }, u"Private choice"_s));
        QTRY_VERIFY(readPlaylist() && readPlaylist()->itemCount == 2);
        desktop.window()->showDemoFileExplorer(true, root, {});
        auto *explorer = libraryExplorer(desktop.window());
        QVERIFY(explorer);
        auto *tree = explorer->findChild<QTreeWidget *>();
        QTRY_COMPARE(labels(tree), QStringList{u"Core Finale"_s});
        QSignalSpy activated(explorer, &FileExplorerView::trackActivated);
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(activated.size(), 1);
        auto explorerTrack = activated.takeFirst().at(0).value<Track>();
        QVERIFY(choosePlaylist([&] { explorer->addToPlaylistRequested({explorerTrack}); }, u"Private choice"_s));
        QTRY_VERIFY(readPlaylist() && readPlaylist()->itemCount == 3);

        desktop.window()->setFocus();
        QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
        auto *playlistView = desktop.window()->findChild<PlaylistView *>();
        QVERIFY(playlistView);
        auto *playlistList = playlistView->findChild<QListWidget *>(u"PlaylistList"_s);
        auto *itemTable = playlistView->findChild<QTableView *>(u"PlaylistItemTable"_s);
        QVERIFY(playlistList && itemTable);
        QTRY_VERIFY(playlistList->item(0));
        QCOMPARE(playlistList->item(0)->text(), u"Private choice"_s);
        QTRY_COMPARE(itemTable->model()->rowCount(), 3);
        playlistView->addSongToCurrentPlaylist();
        QTRY_VERIFY(desktop.window()->findChild<PlaylistAddDialog *>());
        auto *dialog = desktop.window()->findChild<PlaylistAddDialog *>();
        QSignalSpy chosen(dialog, &PlaylistAddDialog::itemChosen);
        dialog->setQueryText(u"core finale"_s);
        auto *dialogList = dialog->findChild<QListView *>();
        auto *dialogBox = dialog->findChild<QLineEdit *>();
        QVERIFY(dialogList && dialogBox);
        QTRY_COMPARE(dialogList->model()->rowCount(), 1);
        QTest::keyClick(dialogBox, Qt::Key_Return);
        QTRY_COMPARE(chosen.size(), 1);
        QCOMPARE(chosen.takeFirst().at(0).value<Track>().localFile, std::optional(identity));
        QTRY_COMPARE(itemTable->model()->rowCount(), 4);
        dialog->close();

        const auto rowIdentity = [itemTable](int row) {
            return itemTable->model()->index(row, 0).data(TableViewState::IdentityRole).toString();
        };
        const auto first = rowIdentity(0);
        const auto second = rowIdentity(1);
        QVERIFY(first.startsWith(u"occurrence_"_s) && first != second);
        itemTable->selectRow(1);
        playlistView->moveCurrentItemUp();
        QTRY_COMPARE(rowIdentity(0), second);
        itemTable->selectRow(0);
        playlistView->removeSelectedItems();
        QTRY_COMPARE(itemTable->model()->rowCount(), 3);
        QCOMPARE(rowIdentity(0), first);
        itemTable->setFocus();
        QTest::keyClick(itemTable, Qt::Key_U);
        QTRY_COMPARE(itemTable->model()->rowCount(), 4);
        QCOMPARE(rowIdentity(0), second);

        QVERIFY(choosePlaylist([&] { playlistView->renameCurrentPlaylist(); }, u"Core renamed"_s));
        QTRY_COMPARE(playlistList->item(0)->text(), u"Core renamed"_s);
        QVERIFY(choosePlaylist([&] { playlistView->editCurrentPlaylistComment(); }, u"Playlist comment"_s));
        QTRY_VERIFY(readPlaylist() && muzaiten::musicdata::textMember(readPlaylist()->header, "description") == "Playlist comment");
        itemTable->selectRow(0);
        QVERIFY(choosePlaylist([&] { playlistView->editCurrentItemComment(); }, u"Occurrence comment"_s));
        const auto playlistId = std::string(muzaiten::musicdata::textMember(readPlaylist()->header, "playlist"));
        const auto savedItems = [&] {
            auto core = domain::CoreStore::open(*selected);
            return core ? core->playlistOccurrences(playlistId) : domain::CoreResult<std::vector<domain::CorePlaylistOccurrence>>{};
        };
        QTRY_VERIFY([&] {
            auto core = domain::CoreStore::open(*selected);
            if (!core) return false;
            bool matched = false;
            bool leaked = false;
            const auto visited = core->visitPlaylistEditorRows(playlistId, [&](const domain::PlaylistEditorRow &row) {
                if (row.place != 0) return;
                const auto body = muzaiten::musicdata::decodeRecord(row.body);
                const auto *details = muzaiten::musicdata::member(muzaiten::musicdata::member(body, "extensions"), "org.muzaiten");
                if (details && muzaiten::musicdata::member(*details, "comment")) leaked = true;
                matched = row.comment && *row.comment == "Occurrence comment";
            }, {});
            return visited && matched && !leaked;
        }());
        const auto editedRow = itemTable->currentIndex().row();
        QVERIFY(editedRow >= 0);
        const auto storedRows = savedItems();
        QVERIFY(storedRows && static_cast<std::size_t>(editedRow) < storedRows->size());
        const auto edited = rowIdentity(editedRow);
        emit playlistView->editItemRequested(playlistView->currentPlaylistId(), storedRows->at(editedRow).row, u"core finale"_s);
        QTRY_VERIFY([&] {
            auto *edit = desktop.window()->findChild<PlaylistAddDialog *>();
            return edit && edit->isVisible();
        }());
        auto *edit = desktop.window()->findChild<PlaylistAddDialog *>();
        auto *editList = edit->findChild<QListView *>();
        QTRY_COMPARE(editList->model()->rowCount(), 1);
        QTest::keyClick(edit->findChild<QLineEdit *>(), Qt::Key_Return);
        QTRY_VERIFY(!desktop.window()->findChild<PlaylistAddDialog *>());
        QTRY_COMPARE(rowIdentity(itemTable->currentIndex().row()), edited);

        const auto resetSerial = desktop.client()->snapshot().queue.resetSerial;
        playlistView->playCurrentPlaylist();
        QTRY_VERIFY(desktop.client()->snapshot().queue.resetSerial != resetSerial);
        QTRY_COMPARE(desktop.client()->snapshot().queue.sourcePlaylistCoreId, QString::fromStdString(playlistId));
        QCOMPARE(desktop.client()->player()->queue().size(), 4);
        for (const auto &row : desktop.client()->player()->queue()) {
            QVERIFY(row.localFile);
            QCOMPARE(row.localFile->id, identity.id);
            QCOMPARE(row.localFile->placementVersion, identity.placementVersion);
            QCOMPARE(row.localFile->observed, identity.observed);
        }
        // The remaining playlist editor checks need the original four rows.
        // Detach before exercising queue-only addition and play-next.
        desktop.client()->post([](AppCore &core) { core.queueSession()->markQueueAsSpontaneous(core.queueSession()->queueId()); });
        QTRY_VERIFY(desktop.client()->snapshot().queue.sourcePlaylistCoreId.isEmpty());
        playlistView->addCurrentPlaylistToQueue();
        QTRY_COMPARE(desktop.client()->player()->queue().size(), 8);
        playlistView->playNextCurrentPlaylist();
        QTRY_COMPARE(desktop.client()->player()->queue().size(), 12);
        desktop.client()->player()->stop();
        QVERIFY(desktop.drain());

        auto *stars = itemTable->findChild<StarRatingDelegate *>();
        if (!stars) stars = playlistView->findChild<StarRatingDelegate *>();
        QVERIFY(stars);
        stars->ratingEdited(itemTable->model()->index(0, 0), 42);
        QTRY_COMPARE(score(track), 42);
        const auto ratingColumn = itemTable->model()->columnCount() - 1;
        QTRY_COMPARE(itemTable->model()->index(0, ratingColumn).data(Qt::UserRole).toInt(), 42);

        QVERIFY(QFile::rename(file, file + u".held"_s));
        QVERIFY(awaitScan(desktop, root));
        QTRY_COMPARE(itemTable->model()->index(0, 0).data().toString(), u"×"_s);
        QCOMPARE(rowIdentity(0), second);
        itemTable->selectRow(0);
        playlistView->removeSelectedMissingItems();
        QTRY_COMPARE(itemTable->model()->rowCount(), 3);
        QTest::keyClick(itemTable, Qt::Key_U);
        QTRY_COMPARE(itemTable->model()->rowCount(), 4);
        QCOMPARE(rowIdentity(0), second);
        QVERIFY(QFile::rename(file + u".held"_s, file));
        QVERIFY(awaitScan(desktop, root));
        QTRY_COMPARE(itemTable->model()->index(0, 0).data().toString(), u"1"_s);
        QCOMPARE(rowIdentity(0), second);
        QSignalSpy rescanned(explorer, &FileExplorerView::trackActivated);
        desktop.window()->showDemoFileExplorer(true, root, {});
        QTRY_COMPARE(labels(tree), QStringList{u"Core Finale"_s});
        QVERIFY(activate(tree, 0));
        QTRY_COMPARE(rescanned.size(), 1);
        const auto staleTrack = rescanned.takeFirst().at(0).value<Track>();
        desktop.window()->setFocus();
        QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
        QVERIFY(QFile::rename(file, file + u".held"_s));
        QVERIFY(taggedAudio(file, nullptr, "Replacement", "1/1", "1/1"));
        QVERIFY(choosePlaylist([&] { search->addToPlaylistRequested({staleTrack}); }, u"Core renamed"_s));
        QTRY_VERIFY(desktop.window()->statusBar()->currentMessage().contains(u"files have changed"_s));
        QTRY_COMPARE(readPlaylist()->itemCount, 4);
        QVERIFY(QFile::remove(file));
        QVERIFY(QFile::rename(file + u".held"_s, file));
        QVERIFY(awaitScan(desktop, root));
        QTRY_COMPARE(itemTable->model()->rowCount(), 4);
        {
            auto core = domain::CoreStore::open(*selected);
            QVERIFY(core);
            const auto nativeRoot = QFile::encodeName(root).toStdString();
            const auto scanned = core->fileRoot(nativeRoot);
            QVERIFY(scanned && *scanned);
            const auto placement = core->filePlacement((**scanned).root, "finale.wav");
            const auto witness = scanPathWitness(QFile::encodeName(file).toStdString());
            QVERIFY(placement && *placement && witness);
            const auto &handle = (**placement).handle;
            identity = {QString::fromStdString(handle.file), handle.version, *witness};
        }

        QTimer confirm;
        connect(&confirm, &QTimer::timeout, playlistView, [] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
                if (auto *yes = box->button(QMessageBox::Yes)) yes->click();
        });
        confirm.start(10);
        playlistView->deleteCurrentPlaylist();
        confirm.stop();
        QTRY_VERIFY(!readPlaylist());
        QTRY_VERIFY(playlistList->findItems(u"Core renamed"_s, Qt::MatchExactly).isEmpty());
        const QStringList bulkNames{u"Bulk one"_s, u"Bulk two"_s, u"Bulk three"_s};
        for (const auto &name : bulkNames) {
            QVERIFY(choosePlaylist([&] { playlistView->createPlaylist(); }, name));
            QTRY_COMPARE(playlistList->findItems(name, Qt::MatchExactly).size(), 1);
        }
        playlistList->clearSelection();
        for (const auto &name : bulkNames) playlistList->findItems(name, Qt::MatchExactly).front()->setSelected(true);
        QTimer bulkConfirm;
        connect(&bulkConfirm, &QTimer::timeout, playlistView, [] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
                for (auto *button : box->findChildren<QPushButton *>())
                    if (button->text() == u"Delete"_s) { button->click(); break; }
        });
        bulkConfirm.start(10);
        playlistList->setFocus();
        QTest::keyClick(playlistList, Qt::Key_Delete);
        bulkConfirm.stop();
        for (const auto &name : bulkNames) QTRY_VERIFY(playlistList->findItems(name, Qt::MatchExactly).isEmpty());

        QCOMPARE(showSearch(desktop), search);

        // A new query and rebuild arrive while Core is hydrating the old
        // build. Only the current query reaches the result model.
        catalogueTrace.pausedFile = identity.id.toUtf8();
        catalogueTrace.pause = true;
        {
            const QScopeGuard release([] { catalogueTrace.pause = false; catalogueTrace.release.release(); });
            box->setText(u"deprecated query"_s);
            search->invalidateIndex(stores.library(false), true);
            QTRY_VERIFY(catalogueTrace.entered.available() == 1);
            catalogueTrace.entered.acquire();
            box->setText(u"title:core"_s);
            search->invalidateIndex(stores.library(false), true);
        }
        QTRY_COMPARE(record(list).localFile, std::optional(identity));

        QObject probe;
        std::optional<Async::Result<bool>> legacyUntouched;
        desktop.client()->queryValue(&probe, [file](AppCore &core) {
            return !core.database()->trackRatingSnapshot(file).hasUserRating;
        }, [&](auto result) { legacyUntouched = std::move(result); });
        QTRY_VERIFY(legacyUntouched && legacyUntouched->ok() && *legacyUntouched->value);
        QCOMPARE(playlistStatements.load(), 0);
        QVERIFY(decoyFile.open(QIODevice::ReadOnly));
        QCOMPARE(decoyFile.readAll(), decoyBytes);
        decoyFile.close();
        QVERIFY(desktop.shutdown());
    }
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        desktop.showWindow();
        auto *search = showSearch(desktop);
        QVERIFY(search);
        auto *box = search->findChild<QLineEdit *>();
        auto *list = search->findChild<QListView *>();
        QVERIFY(box && list);
        box->setText(u"title:core"_s);
        QTRY_VERIFY(hit(search));
        QTRY_COMPARE(record(list).localFile, std::optional(identity));
        const auto old = record(list);
        const auto replacement = media.filePath(u"replacement.wav"_s);
        QVERIFY(taggedAudio(replacement, nullptr, "Replacement title", "1/1", "1/1"));
        const auto count = desktop.client()->player()->queue().size();
        QCOMPARE(::rename(QFile::encodeName(replacement).constData(), QFile::encodeName(file).constData()), 0);
        search->addToQueueRequested({Search::trackFromRecord(old)});
        QTRY_VERIFY(desktop.window()->statusBar()->currentMessage().contains(u"have changed"_s));
        QCOMPARE(desktop.client()->player()->queue().size(), count);
        QVERIFY(awaitScan(desktop, root));
        box->setText(u"title:replacement"_s);
        QTRY_COMPARE(record(list).title, u"Replacement title"_s);
        QVERIFY(record(list).localFile != old.localFile);
        desktop.window()->statusBar()->clearMessage();
        search->addToQueueRequested({Search::trackFromRecord(old)});
        QTRY_VERIFY(desktop.window()->statusBar()->currentMessage().contains(u"have changed"_s));
        QCOMPARE(desktop.client()->player()->queue().size(), count);
        QTRY_VERIFY([&] {
            const auto cached = Search::IndexCache::read(cache);
            return cached.ok && std::ranges::any_of(cached.records, [](const auto &row) {
                return row.title == u"Replacement title"_s;
            });
        }());
        // A stale compatible on-disk Core cache must become queryable immediately
        // while the updated Core snapshot rebuilds off the query thread.
        {
            auto stale = Search::IndexCache::read(cache);
            QVERIFY(stale.ok && stale.signature.catalogueRevision > 0);
            stale.signature.catalogueRevision -= 1;
            QVERIFY(Search::IndexCache::write(cache, stale.signature, stale.records));

            while (catalogueTrace.entered.tryAcquire()) {}
            while (catalogueTrace.release.tryAcquire()) {}
            catalogueTrace.pausedFile = record(list).localFile->id.toUtf8();
            catalogueTrace.pause = true;
            const QScopeGuard releaseStale([] { catalogueTrace.pause = false; catalogueTrace.release.release(); });

            QThread staleLane;
            auto *staleWorker = new Search::SearchWorker(stores.library(false), nullptr, {}, selected);
            staleWorker->moveToThread(&staleLane);
            connect(&staleLane, &QThread::finished, staleWorker, &QObject::deleteLater);
            QSignalSpy loaded(staleWorker, &Search::SearchWorker::indexLoaded);
            QSignalSpy refreshing(staleWorker, &Search::SearchWorker::indexRefreshing);
            QSignalSpy refreshed(staleWorker, &Search::SearchWorker::indexRefreshed);
            QSignalSpy results(staleWorker, &Search::SearchWorker::resultsReady);
            staleLane.start();
            const QScopeGuard stopStale([&] {
                staleWorker->supersedeBuild();
                staleLane.requestInterruption();
                staleLane.quit();
                staleLane.wait();
            });

            QMetaObject::invokeMethod(staleWorker, "buildIndex", Qt::QueuedConnection);
            QTRY_COMPARE(loaded.size(), 1);
            QTRY_COMPARE(refreshing.size(), 1);
            QTRY_VERIFY(catalogueTrace.entered.available() == 1);
            catalogueTrace.entered.acquire();

            staleWorker->submitQuery(1, u"title:replacement"_s, false);
            QTRY_COMPARE(results.size(), 1);
            QCOMPARE(results.first().at(2).toInt(), 1);
            QCOMPARE(refreshed.size(), 0);

            catalogueTrace.pause = false;
            catalogueTrace.release.release();
            QTRY_COMPARE(refreshed.size(), 1);
        }
        QVERIFY(SearchCli::clearCache(nullptr, selected));
        QVERIFY(QFile::exists(legacyCache) && QFile::exists(otherCache));
        QVERIFY(sentinel(cache));
        QObject cli;
        using CliResult = std::pair<SearchCli::LoadResult, QVector<Search::SearchRecord>>;
        std::optional<Async::Result<CliResult>> cliResult;
        desktop.client()->queryValue(&cli, [library = stores.library(false), selected](AppCore &) {
            CliResult result;
            result.first = SearchCli::streamRecords(library, [&](const auto &row) { result.second.push_back(row); },
                false, selected);
            return result;
        }, [&](auto result) { cliResult = std::move(result); });
        QTRY_VERIFY(cliResult && cliResult->ok());
        const auto &[info, records] = *cliResult->value;
        QVERIFY2(info.ok, qPrintable(info.error));
        QCOMPARE(info.cacheReason, u"invalid-cache"_s);
        QCOMPARE(records.size(), 2);
        QVERIFY(std::ranges::any_of(records, [&](const auto &entry) {
            return entry.title == u"Replacement title"_s && entry.localFile == record(list).localFile;
        }));
        QTRY_VERIFY(Search::IndexCache::read(cache).ok);
        const auto published = scanPathWitness(QFile::encodeName(cache).toStdString());
        QVERIFY(published);
        QSemaphore writing;
        std::atomic_bool sawCancellation = false;
        QThread writerLane;
        auto *worker = new Search::SearchWorker(stores.library(false), nullptr,
            [&](const QString &destination, const auto &signature, const auto &rows, const auto &cancelled) {
                return Search::IndexCache::prepare(destination, signature, rows, [&] {
                    writing.release();
                    QElapsedTimer timeout;
                    timeout.start();
                    while (!cancelled() && timeout.elapsed() < 4000) QThread::msleep(2);
                    sawCancellation = cancelled();
                    return sawCancellation.load();
                });
            }, selected);
        worker->moveToThread(&writerLane);
        connect(&writerLane, &QThread::finished, worker, &QObject::deleteLater);
        writerLane.start();
        const QScopeGuard stopWriter([&] {
            writerLane.requestInterruption();
            writerLane.quit();
            writerLane.wait();
        });
        QMetaObject::invokeMethod(worker, "rebuildIndex", Qt::QueuedConnection);
        QTRY_VERIFY(writing.available() > 0);
        writerLane.quit();
        QVERIFY(writerLane.wait(5000));
        QVERIFY(sawCancellation.load());
        QCOMPARE(scanPathWitness(QFile::encodeName(cache).toStdString()), published);
        QVERIFY(desktop.shutdown());
    }
}

void LocalFileExplorerTest::corePlaylistParity()
{
    QFile reference(qEnvironmentVariable("MUZAITEN_PARITY_FIXTURE"));
    QVERIFY(reference.open(QIODevice::ReadOnly));
    const auto expected = QJsonDocument::fromJson(reference.readAll()).object().value(u"playlist"_s).toObject();
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto path = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto chorus = media.filePath(u"chorus.wav"_s);
    const auto interlude = media.filePath(u"interlude.wav"_s);
    QVERIFY(taggedAudio(chorus, nullptr, "Chorus", "1/2", "1/1"));
    QVERIFY(taggedAudio(media.filePath(u"chorus-copy.wav"_s), nullptr, "Chorus", "1/2", "1/1"));
    QVERIFY(taggedAudio(interlude, nullptr, "Interlude", "2/2", "1/1"));
    QString playlist;
    QStringList ids;
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        desktop.client()->post([root = media.path()](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, media.path()));

        const auto core = domain::CoreStore::open(*path);
        QVERIFY(core);
        const auto item = [&core](const QString &file, const QString &title) {
            PlaylistItem value;
            value.titleSnapshot = title;
            value.addedAt = 1704067200;
            const auto pick = core->ratingSelection(QFile::encodeName(file).toStdString());
            if (pick && *pick) {
                value.recordingId = QString::fromStdString((**pick).recording);
                value.boundSourceId = QString::fromStdString((**pick).file);
            }
            return value;
        };
        const auto first = item(chorus, u"Chorus"_s);
        const auto between = item(interlude, u"Interlude"_s);
        QVERIFY(!first.recordingId.isEmpty() && !between.recordingId.isEmpty());
        PlaylistItem missing;
        missing.titleSnapshot = u"Absent song"_s;
        missing.sourceText = u"absent.wav"_s;
        missing.status = PlaylistItemStatus::Missing;
        missing.addedAt = first.addedAt;
        const auto duplicate = LocalCatalogue::playlistInput(first);
        QObject context;
        bool created = false;
        QString error;
        desktop.client()->submitPlaylist(&context, {domain::CreatePlaylist{"Fixture playlist", {}, "manual", "private",
            false, false, {duplicate, duplicate, LocalCatalogue::playlistInput(between), LocalCatalogue::playlistInput(missing)}}},
            [&](QString id, QStringList rows, QString failure) {
                playlist = std::move(id);
                ids = std::move(rows);
                error = std::move(failure);
                created = true;
            });
        QTRY_VERIFY(created);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(ids.size(), 4);
        QCOMPARE(QSet<QString>(ids.begin(), ids.end()).size(), 4);
        bool reordered = false;
        desktop.client()->submitPlaylist(&context, {domain::ReorderPlaylistOccurrences{playlist.toStdString(),
            {ids[0].toStdString(), ids[2].toStdString(), ids[1].toStdString(), ids[3].toStdString()}}},
            [&](QString, QStringList, QString failure) { error = std::move(failure); reordered = true; });
        QTRY_VERIFY(reordered);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(desktop.shutdown());
    }
    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    QObject context;
    std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> read;
    desktop.reader()->corePlaylists(&context, 1, playlist, true, [&](auto result) { read = std::move(result); });
    QTRY_VERIFY(read);
    QVERIFY2(read->ok(), qPrintable(read->error.message));
    QCOMPARE(read->value->playlists.size(), 1);
    const auto &summary = read->value->playlists.front();
    QCOMPARE(summary.ordering, u"manual"_s);
    QJsonArray rows;
    const QStringList names{u"first-chorus"_s, u"second-chorus"_s, u"interlude"_s, u"absent"_s};
    for (const auto &item : read->value->items.value(summary.id)) {
        const auto index = ids.indexOf(item.occurrenceId);
        QVERIFY(index >= 0);
        if (item.status == PlaylistItemStatus::Missing) {
            QVERIFY(item.trackPath.isEmpty() && !item.localFile && item.recordingId.isEmpty());
        }
        rows.push_back(QJsonObject{{"occurrence", names.at(index)}, {"ordinal", item.ordinal},
            {"path", item.trackPath.isEmpty() ? item.sourceText : QDir(media.path()).relativeFilePath(item.trackPath)},
            {"title_snapshot", item.titleSnapshot}, {"added_at", item.addedAt},
            {"matched", item.status == PlaylistItemStatus::Matched}, {"missing", item.status == PlaylistItemStatus::Missing}});
    }
    QCOMPARE((QJsonObject{{"name", summary.name}, {"item_count", summary.itemCount}, {"rows", rows}}), expected);
    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::corePlaylistLazyLoading()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restoreEnv([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto corePath = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(corePath);
    const QString coreFile = QDir(stores.profile().data).filePath(
        u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);

    const auto alphaOnePath = media.filePath(u"alpha-one.wav"_s);
    const auto alphaTwoPath = media.filePath(u"alpha-two.wav"_s);
    const auto betaOnePath = media.filePath(u"beta-one.wav"_s);
    const auto betaTwoPath = media.filePath(u"beta-two.wav"_s);
    QVERIFY(taggedAudio(alphaOnePath, nullptr, "Alpha One", "1/2", "1/1"));
    QVERIFY(taggedAudio(alphaTwoPath, nullptr, "Alpha Two", "2/2", "1/1"));
    QVERIFY(taggedAudio(betaOnePath, nullptr, "Beta One", "1/2", "1/1"));
    QVERIFY(taggedAudio(betaTwoPath, nullptr, "Beta Two", "2/2", "1/1"));

    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] { sqlite3_cancel_auto_extension(instrument); });

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    desktop.client()->post([root = media.path()](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
    QVERIFY(desktop.drain());
    QVERIFY(awaitScan(desktop, media.path()));

    const auto makeItem = [&](const QString &filePath, const QString &title) {
        PlaylistItem value;
        value.titleSnapshot = title;
        value.addedAt = 1704067200;
        const auto core = domain::CoreStore::open(*corePath);
        if (core) {
            if (const auto pick = core->ratingSelection(QFile::encodeName(filePath).toStdString()); pick && *pick) {
                value.recordingId = QString::fromStdString((**pick).recording);
                value.boundSourceId = QString::fromStdString((**pick).file);
            }
        }
        return value;
    };
    const auto alphaOne = makeItem(alphaOnePath, u"Alpha One"_s);
    const auto alphaTwo = makeItem(alphaTwoPath, u"Alpha Two"_s);
    const auto betaOne = makeItem(betaOnePath, u"Beta One"_s);
    const auto betaTwo = makeItem(betaTwoPath, u"Beta Two"_s);
    QVERIFY(!alphaOne.recordingId.isEmpty() && !alphaTwo.recordingId.isEmpty()
            && !betaOne.recordingId.isEmpty() && !betaTwo.recordingId.isEmpty());

    const auto createCorePlaylist = [&](const char *name, const std::vector<PlaylistItem> &items,
                                        QString &playlistIdOut, QStringList &occIdsOut) {
        std::vector<domain::PlaylistOccurrenceInput> inputs;
        inputs.reserve(items.size());
        for (const auto &it : items) inputs.push_back(LocalCatalogue::playlistInput(it));
        QObject ctx;
        bool done = false;
        QString err;
        desktop.client()->submitPlaylist(&ctx, {domain::CreatePlaylist{name, {}, "manual", "private",
            false, false, std::move(inputs)}},
            [&](QString pid, QStringList rows, QString failure) {
                playlistIdOut = std::move(pid);
                occIdsOut = std::move(rows);
                err = std::move(failure);
                done = true;
            });
        QVERIFY(QTest::qWaitFor([&] { return done; }, 10000));
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QVERIFY(!playlistIdOut.isEmpty());
    };

    QString gammaId, betaId, alphaId;
    QStringList gammaOccs, betaOccs, alphaOccs;
    createCorePlaylist("Gamma", {alphaOne}, gammaId, gammaOccs);
    createCorePlaylist("Beta", {betaOne, betaTwo}, betaId, betaOccs);
    createCorePlaylist("Alpha", {alphaOne, alphaTwo}, alphaId, alphaOccs);
    QCOMPARE(gammaOccs.size(), 1);
    QCOMPARE(betaOccs.size(), 2);
    QCOMPARE(alphaOccs.size(), 2);

    qint64 gammaRid = 0;
    QByteArray savedGammaHeader;
    QByteArray savedGammaOccBody;
    const auto mutateCoreDb = [&](const std::function<bool(sqlite3 *)> &fn) {
        sqlite3 *db = nullptr;
        if (sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            return false;
        }
        const QScopeGuard close([&] { sqlite3_close(db); });
        sqlite3_busy_timeout(db, 5000);
        return fn(db);
    };
    QVERIFY(mutateCoreDb([&](sqlite3 *db) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT p.playlist_rid, p.header FROM identity i JOIN playlist p ON p.playlist_rid=i.rid WHERE i.public_id=?1",
                -1, &stmt, nullptr) != SQLITE_OK) return false;
        const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
        const QByteArray gid = gammaId.toUtf8();
        sqlite3_bind_text(stmt, 1, gid.constData(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_ROW) return false;
        gammaRid = sqlite3_column_int64(stmt, 0);
        savedGammaHeader = QByteArray(static_cast<const char *>(sqlite3_column_blob(stmt, 1)),
                                      sqlite3_column_bytes(stmt, 1));
        return gammaRid > 0 && !savedGammaHeader.isEmpty();
    }));
    QVERIFY(mutateCoreDb([&](sqlite3 *db) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT body FROM occurrence WHERE playlist_rid=?1 AND current=1 LIMIT 1",
                -1, &stmt, nullptr) != SQLITE_OK) return false;
        const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
        sqlite3_bind_int64(stmt, 1, gammaRid);
        if (sqlite3_step(stmt) != SQLITE_ROW) return false;
        savedGammaOccBody = QByteArray(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                                       sqlite3_column_bytes(stmt, 0));
        return !savedGammaOccBody.isEmpty();
    }));
    const auto setGammaOccurrenceBody = [&](const QByteArray &blob) {
        return mutateCoreDb([&](sqlite3 *db) {
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "UPDATE occurrence SET body=?1 WHERE playlist_rid=?2 AND current=1",
                    -1, &stmt, nullptr) != SQLITE_OK) return false;
            const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
            sqlite3_bind_blob(stmt, 1, blob.constData(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, gammaRid);
            return sqlite3_step(stmt) == SQLITE_DONE;
        });
    };
    const auto setGammaHeader = [&](const QByteArray &blob) {
        return mutateCoreDb([&](sqlite3 *db) {
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "UPDATE playlist SET header=?1 WHERE playlist_rid=?2",
                    -1, &stmt, nullptr) != SQLITE_OK) return false;
            const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
            sqlite3_bind_blob(stmt, 1, blob.constData(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, gammaRid);
            return sqlite3_step(stmt) == SQLITE_DONE;
        });
    };
    const QScopeGuard restoreCorrupt([&] {
        setGammaHeader(savedGammaHeader);
        setGammaOccurrenceBody(savedGammaOccBody);
    });

    // Corrupt Gamma's occurrence body before opening Playlists: header-only
    // selector loading must succeed for all 3 headers and load Alpha's items
    // without touching Gamma's occurrences.
    QVERIFY(setGammaOccurrenceBody(QByteArray("\xff", 1)));

    desktop.showWindow();
    desktop.window()->resize(960, 480);
    QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
    auto *playlistView = desktop.window()->findChild<PlaylistView *>();
    QVERIFY(playlistView);
    auto *playlistList = playlistView->findChild<QListWidget *>(u"PlaylistList"_s);
    auto *itemTable = playlistView->findChild<QTableView *>(u"PlaylistItemTable"_s);
    auto *header = playlistView->findChild<QLabel *>(u"PlaylistHeader"_s);
    QVERIFY(playlistList && itemTable && header);

    QTRY_COMPARE(playlistList->count(), 3);
    QCOMPARE(playlistList->item(0)->text(), u"Alpha"_s);
    QCOMPARE(playlistList->item(1)->text(), u"Beta"_s);
    QCOMPARE(playlistList->item(2)->text(), u"Gamma"_s);
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    QCOMPARE(itemTable->model()->index(0, 1).data().toString(), u"Alpha One"_s);
    QCOMPARE(itemTable->model()->index(1, 1).data().toString(), u"Alpha Two"_s);
    QTRY_VERIFY(header->isHidden());

    // A selector reload fetches headers only and then queries editor rows for
    // only the active playlist (1 query, not 3).
    playlistEditorRowQueries = 0;
    QSignalSpy reloadedSpy(playlistView, &PlaylistView::viewSettingsChanged);
    playlistView->reloadPlaylists();
    QTRY_VERIFY(reloadedSpy.count() >= 1 && playlistEditorRowQueries.load() >= 1);
    QCOMPARE(playlistEditorRowQueries.load(), 1);

    // Switching to Beta loads only Beta's items on demand.
    playlistEditorRowQueries = 0;
    playlistList->setCurrentRow(1);
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    QTRY_COMPARE(itemTable->model()->index(0, 1).data().toString(), u"Beta One"_s);
    QCOMPARE(itemTable->model()->index(1, 1).data().toString(), u"Beta Two"_s);
    QCOMPARE(playlistEditorRowQueries.load(), 1);

    // Edits invalidate stale items and reflect the updated order after reload.
    itemTable->selectRow(1);
    playlistView->moveCurrentItemUp();
    QTRY_COMPARE(itemTable->model()->index(0, 1).data().toString(), u"Beta Two"_s);
    QCOMPARE(itemTable->model()->index(1, 1).data().toString(), u"Beta One"_s);

    // selectCoreOccurrence switches playlists lazily and selects the target row
    // after items finish loading, both across playlists and on the current one.
    const auto rowIdentity = [itemTable](int row) {
        return itemTable->model()->index(row, 0).data(TableViewState::IdentityRole).toString();
    };
    playlistView->selectCoreOccurrence(alphaId, alphaOccs.at(1));
    QTRY_COMPARE(playlistView->corePlaylistId(playlistView->currentPlaylistId()), alphaId);
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    QTRY_COMPARE(rowIdentity(itemTable->currentIndex().row()), alphaOccs.at(1));

    playlistView->selectCoreOccurrence(alphaId, alphaOccs.at(0));
    QTRY_COMPARE(rowIdentity(itemTable->currentIndex().row()), alphaOccs.at(0));

    // selectForDemo waits for lazy Core items before focusing the matched track.
    playlistView->selectForDemo(u"Beta"_s, u"Beta One"_s);
    QTRY_COMPARE(playlistView->corePlaylistId(playlistView->currentPlaylistId()), betaId);
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    QTRY_COMPARE(itemTable->currentIndex().row(), 1);
    QCOMPARE(itemTable->model()->index(1, 1).data().toString(), u"Beta One"_s);

    // Multi-select Play and Add to queue stay enabled and load unloaded Core
    // playlists sequentially on demand (Alpha is not cached while Beta is active).
    const auto rowForPlaylist = [&](const QString &name) -> int {
        for (int row = 0; row < playlistList->count(); ++row) {
            if (playlistList->item(row)->text() == name) return row;
        }
        return -1;
    };
    const int alphaRow = rowForPlaylist(u"Alpha"_s);
    const int betaRow = rowForPlaylist(u"Beta"_s);
    const int gammaRow = rowForPlaylist(u"Gamma"_s);
    QVERIFY(alphaRow >= 0 && betaRow >= 0 && gammaRow >= 0);
    playlistList->clearSelection();
    playlistList->item(alphaRow)->setSelected(true);
    playlistList->item(betaRow)->setSelected(true);
    const int contextRow = std::min(alphaRow, betaRow);
    const auto triggerMultiMenuAction = [&](const QString &actionText) {
        bool sawPlay = false, sawQueue = false, sawPlayNext = false, triggered = false;
        QTimer::singleShot(0, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (QAction *action : menu->actions()) {
                if (action->text() == u"Play"_s) sawPlay = action->isEnabled();
                if (action->text() == u"Add to queue"_s) sawQueue = action->isEnabled();
                if (action->text() == u"Play next"_s) sawPlayNext = action->isEnabled();
                if (action->text() == actionText && action->isEnabled()) {
                    triggered = true;
                    action->trigger();
                }
            }
            menu->close();
        });
        const QRect rect = playlistList->visualItemRect(playlistList->item(contextRow));
        QMetaObject::invokeMethod(playlistList, "customContextMenuRequested",
                                  Qt::DirectConnection, Q_ARG(QPoint, rect.center()));
        return sawPlay && sawQueue && sawPlayNext && triggered;
    };

    const QStringList expectedMultiTitles = alphaRow < betaRow
        ? QStringList{u"Alpha One"_s, u"Alpha Two"_s, u"Beta Two"_s, u"Beta One"_s}
        : QStringList{u"Beta Two"_s, u"Beta One"_s, u"Alpha One"_s, u"Alpha Two"_s};

    QSignalSpy corePlaySpy(playlistView, &PlaylistView::corePlayRequested);
    QVERIFY(triggerMultiMenuAction(u"Play"_s));
    QTRY_COMPARE(corePlaySpy.count(), 1);
    const auto playedTracks = qvariant_cast<QVector<Track>>(corePlaySpy.first().at(0));
    QCOMPARE(playedTracks.size(), 4);
    for (int i = 0; i < expectedMultiTitles.size(); ++i)
        QCOMPARE(playedTracks.at(i).title, expectedMultiTitles.at(i));
    QCOMPARE(corePlaySpy.first().at(2).toLongLong(), 0);

    QSignalSpy coreQueueSpy(playlistView, &PlaylistView::coreQueueRequested);
    QVERIFY(triggerMultiMenuAction(u"Add to queue"_s));
    QTRY_COMPARE(coreQueueSpy.count(), 1);
    const auto queuedTracks = qvariant_cast<QVector<Track>>(coreQueueSpy.first().at(0));
    QCOMPARE(queuedTracks.size(), 4);
    for (int i = 0; i < expectedMultiTitles.size(); ++i)
        QCOMPARE(queuedTracks.at(i).title, expectedMultiTitles.at(i));
    QCOMPARE(coreQueueSpy.first().at(1).toBool(), false);
    QCOMPARE(coreQueueSpy.first().at(2).toBool(), false);

    // Selecting Gamma triggers a reloadItems failure: error must appear visibly
    // in m_header and playlistNotice, then clear on the next successful load.
    QSignalSpy notices(playlistView, &PlaylistView::playlistNotice);
    playlistList->setCurrentRow(rowForPlaylist(u"Gamma"_s));
    QTRY_VERIFY(!notices.isEmpty());
    const QString itemError = notices.last().first().toString();
    QVERIFY(!itemError.isEmpty());
    QVERIFY(!header->isHidden());
    QVERIFY(header->isVisible());
    QCOMPARE(header->text(), itemError);
    QCOMPARE(itemTable->model()->rowCount(), 0);

    playlistList->setCurrentRow(rowForPlaylist(u"Alpha"_s));
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    QTRY_VERIFY(header->isHidden());

    // Simulated reloadPlaylists failure surfaces visibly in m_header and
    // playlistNotice, then clears once the store recovers and reloads.
    QVERIFY(setGammaHeader(QByteArray("\xff", 1)));
    notices.clear();
    playlistView->reloadPlaylists();
    QTRY_VERIFY(!notices.isEmpty());
    const QString selectorError = notices.last().first().toString();
    QVERIFY(!selectorError.isEmpty());
    QVERIFY(!header->isHidden());
    QVERIFY(header->isVisible());
    QCOMPARE(header->text(), selectorError);

    QVERIFY(setGammaHeader(savedGammaHeader));
    QVERIFY(setGammaOccurrenceBody(savedGammaOccBody));
    playlistView->reloadPlaylists();
    QTRY_VERIFY(header->isHidden());
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    playlistList->setCurrentRow(rowForPlaylist(u"Gamma"_s));
    QTRY_COMPARE(itemTable->model()->rowCount(), 1);

    // An older deferred uncached Play (single or multi-select) must never replace
    // a newer cached Play queue, while append/play-next remain independent.
    const QScopeGuard releasePlaylistPause([] {
        setPlaylistEditorPause(false);
        playlistEditorReadRelease.release(16);
    });
    const auto resetPlaylistPauseSemaphores = [] {
        while (playlistEditorReadEntered.tryAcquire()) {}
        while (playlistEditorReadRelease.tryAcquire()) {}
    };

    const int curAlphaRow = rowForPlaylist(u"Alpha"_s);
    const int curBetaRow = rowForPlaylist(u"Beta"_s);
    QVERIFY(curAlphaRow >= 0 && curBetaRow >= 0);

    // Warm Beta in PlaylistView's cache while Alpha remains uncached.
    playlistList->setCurrentRow(curBetaRow);
    QTRY_COMPARE(itemTable->model()->rowCount(), 2);
    QTRY_COMPARE(itemTable->model()->index(0, 1).data().toString(), u"Beta Two"_s);

    // 1. Single uncached Play on Alpha paused in flight, then warm cached Play on Beta.
    corePlaySpy.clear();
    resetPlaylistPauseSemaphores();
    setPlaylistEditorPause(true, alphaId.toUtf8());
    playlistList->setCurrentRow(curAlphaRow);
    playlistView->playCurrentPlaylist();
    QVERIFY(playlistEditorReadEntered.tryAcquire(2, 5000));

    // Switch back to still-cached Beta and play immediately.
    playlistList->setCurrentRow(curBetaRow);
    playlistView->playCurrentPlaylist();
    QTRY_COMPARE(corePlaySpy.count(), 1);
    QTRY_COMPARE(desktop.client()->snapshot().queue.sourcePlaylistCoreId, betaId);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), 2);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.front().title, u"Beta Two"_s);

    // Release paused Alpha reads; late callback must be dropped.
    setPlaylistEditorPause(false);
    playlistEditorReadRelease.release(8);
    QTest::qWait(100);
    QVERIFY(desktop.drain());
    QCOMPARE(corePlaySpy.count(), 1);
    QCOMPARE(desktop.client()->snapshot().queue.sourcePlaylistCoreId, betaId);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), 2);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.front().title, u"Beta Two"_s);

    // 2. Deferred multi-selection Play (Alpha + Beta) superseded by cached Play on Beta.
    corePlaySpy.clear();
    resetPlaylistPauseSemaphores();
    playlistList->setCurrentRow(curBetaRow);
    QTRY_COMPARE(itemTable->model()->index(0, 1).data().toString(), u"Beta Two"_s);
    playlistList->clearSelection();
    playlistList->item(curAlphaRow)->setSelected(true);
    playlistList->item(curBetaRow)->setSelected(true);
    setPlaylistEditorPause(true, alphaId.toUtf8());
    QVERIFY(triggerMultiMenuAction(u"Play"_s));
    QVERIFY(playlistEditorReadEntered.tryAcquire(1, 5000));

    playlistList->clearSelection();
    playlistList->setCurrentRow(curBetaRow);
    playlistView->playCurrentPlaylist();
    QTRY_COMPARE(corePlaySpy.count(), 1);
    QTRY_COMPARE(desktop.client()->snapshot().queue.sourcePlaylistCoreId, betaId);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), 2);

    setPlaylistEditorPause(false);
    playlistEditorReadRelease.release(8);
    QTest::qWait(100);
    QVERIFY(desktop.drain());
    QCOMPARE(corePlaySpy.count(), 1);
    QCOMPARE(desktop.client()->snapshot().queue.sourcePlaylistCoreId, betaId);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), 2);

    // 3. Append (Add to queue) stays independent of a concurrent Play intent.
    corePlaySpy.clear();
    coreQueueSpy.clear();
    resetPlaylistPauseSemaphores();
    playlistList->setCurrentRow(curBetaRow);
    QTRY_COMPARE(itemTable->model()->index(0, 1).data().toString(), u"Beta Two"_s);
    playlistList->clearSelection();
    playlistList->item(curAlphaRow)->setSelected(true);
    playlistList->item(curBetaRow)->setSelected(true);
    setPlaylistEditorPause(true, alphaId.toUtf8());
    QVERIFY(triggerMultiMenuAction(u"Add to queue"_s));
    QVERIFY(playlistEditorReadEntered.tryAcquire(1, 5000));

    playlistList->clearSelection();
    playlistList->setCurrentRow(curBetaRow);
    playlistView->playCurrentPlaylist();
    QTRY_COMPARE(corePlaySpy.count(), 1);

    setPlaylistEditorPause(false);
    playlistEditorReadRelease.release(8);
    QTRY_COMPARE(coreQueueSpy.count(), 1);
    QCOMPARE(qvariant_cast<QVector<Track>>(coreQueueSpy.first().at(0)).size(), 4);

    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::playlistPickerActivation_data()
{
    QTest::addColumn<QString>("gesture");
    QTest::newRow("click-return") << u"click"_s;
    QTest::newRow("click-refresh-return") << u"refresh"_s;
    QTest::newRow("down-keypad-enter") << u"keyboard"_s;
    QTest::newRow("double-click") << u"double-click"_s;
}

void LocalFileExplorerTest::playlistPickerActivation()
{
    QFETCH(QString, gesture);
    QTemporaryDir state;
    QVERIFY(state.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto file = StoreGeneration::select().library();
    Database library(u"playlist-picker-fixture"_s);
    QVERIFY(library.open(file.path()));
    for (const auto &name : {u"Alpha"_s, u"Beta"_s}) {
        Track track;
        track.parentDir = state.path();
        track.filename = name + u".wav"_s;
        track.path = state.filePath(track.filename);
        track.title = u"Picker "_s + name;
        QVERIFY(library.upsertTrack(track));
    }

    PlaylistAddDialog dialog(file, u"Picker fixture"_s);
    QSignalSpy chosen(&dialog, &PlaylistAddDialog::itemChosen);
    dialog.setEditMode(true);
    dialog.setQueryText(u"Picker"_s);
    dialog.show();
    auto *list = dialog.findChild<QListView *>();
    auto *box = dialog.findChild<QLineEdit *>();
    QVERIFY(list && box);
    QTRY_COMPARE(list->model()->rowCount(), 2);
    QCOMPARE(list->currentIndex().row(), 0);
    const auto second = list->model()->index(1, 0);
    const auto expected = second.data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>().path;
    QVERIFY(!expected.isEmpty());
    const auto position = list->visualRect(second).center();

    // Every gesture confirms the visible second row. A single click must
    // replace the default row as the target before Return is pressed.
    if (gesture == u"keyboard"_s) {
        QTest::keyClick(box, Qt::Key_Down);
        QCOMPARE(list->currentIndex().row(), 1);
        QTest::keyClick(box, Qt::Key_Enter, Qt::KeypadModifier);
    } else {
        QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, position);
        QCOMPARE(list->currentIndex().row(), 1);
        QCOMPARE(dialog.focusWidget(), box);
        QVERIFY(chosen.isEmpty());
        if (gesture == u"refresh"_s) {
            QSignalSpy refreshed(list->model(), &QAbstractItemModel::modelReset);
            dialog.setRankConfig({});
            QTRY_VERIFY(!refreshed.isEmpty());
            QCOMPARE(list->currentIndex().data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>().path,
                expected);
        }
        if (gesture == u"double-click"_s)
            QTest::mouseDClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, position);
        else
            QTest::keyClick(dialog.focusWidget(), Qt::Key_Return);
    }
    QTRY_COMPARE(chosen.size(), 1);
    QCOMPARE(chosen.front().front().value<Track>().path, expected);
    QCOMPARE(dialog.result(), QDialog::Accepted);
}

void LocalFileExplorerTest::playlistOriginalCandidates()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto current = media.filePath(u"zulu.wav"_s);
    const auto missing = media.filePath(u"missing.wav"_s);
    const auto stale = media.filePath(u"beta.wav"_s);
    const auto fresh = media.filePath(u"fresh.wav"_s);
    QVERIFY(taggedAudio(current, nullptr, "Picker Zulu", "1/3", "1/1"));
    QVERIFY(taggedAudio(stale, nullptr, "Original Beta", "2/3", "1/1"));
    QVERIFY(taggedAudio(fresh, nullptr, "Picker Fresh Discovery", "3/3", "1/1"));
    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    desktop.client()->post([root = media.path()](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
    QVERIFY(desktop.drain());
    QVERIFY(awaitScan(desktop, media.path()));
    const auto queueBefore = desktop.client()->snapshot().queue;
    {
        PlaylistAddDialog dialog(stores.library(), u"Candidate fixture"_s, nullptr,
            desktop.client()->environment().localCatalogue);
        QSignalSpy chosen(&dialog, &PlaylistAddDialog::itemChosen);
        dialog.setEditMode(true);
        dialog.setOriginalCandidatePaths({QUrl::fromLocalFile(current).toString(QUrl::FullyEncoded), missing, stale});
        dialog.show();
        auto *list = dialog.findChild<QListView *>();
        auto *box = dialog.findChild<QLineEdit *>();
        QVERIFY(list && box);
        const auto record = [list](int row) {
            return list->model()->index(row, 0).data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>();
        };
        const auto click = [list](int row) {
            QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier,
                list->visualRect(list->model()->index(row, 0)).center());
        };

        // The import's order is visible without a text query. A missing or
        // changed file cannot emit an approved match.
        QVERIFY(box->text().isEmpty());
        QTRY_COMPARE(list->model()->rowCount(), 3);
        QTRY_VERIFY(record(0).localFile && record(2).localFile);
        QCOMPARE(record(0).path, current);
        QCOMPARE(record(1).path, missing);
        QCOMPARE(record(2).path, stale);
        QCOMPARE(record(1).title, u"Original candidate unavailable"_s);
        QVERIFY(!record(1).localFile);
        QVERIFY(saveShot(&dialog, u"11-original-playlist-candidates"_s));
        click(1);
        QTest::keyClick(box, Qt::Key_Return);
        QVERIFY(dialog.isVisible() && chosen.isEmpty());

        QVERIFY(QFile::rename(stale, stale + u".retired"_s));
        click(2);
        QTest::keyClick(box, Qt::Key_Return);
        QTRY_COMPARE(record(2).title, u"Original candidate unavailable"_s);
        QVERIFY(!record(2).localFile);
        QVERIFY(dialog.isVisible() && chosen.isEmpty());
        QVERIFY(std::ranges::any_of(dialog.findChildren<QLabel *>(), [](const QLabel *label) {
            return label->text() == u"The selected Core catalogue file has changed"_s;
        }));

        box->setText(u"Fresh Discovery"_s);
        QTRY_COMPARE(list->model()->rowCount(), 4);
        QCOMPARE(record(0).path, current);
        QCOMPARE(record(3).path, fresh);
        QVERIFY(record(3).localFile);
        QCOMPARE(list->currentIndex().row(), 2);
        box->clear();
        QTRY_COMPARE(list->model()->rowCount(), 3);
        click(0);
        QTest::keyClick(box, Qt::Key_Enter, Qt::KeypadModifier);
        QTRY_COMPARE(chosen.size(), 1);
        const auto approved = chosen.front().front().value<Track>();
        QCOMPARE(approved.path, current);
        QVERIFY(approved.localFile && approved.localCatalogue);
        QVERIFY(!approved.localCatalogue->recording.isEmpty());
        QCOMPARE(dialog.result(), QDialog::Accepted);
        QVERIFY(chosen.front().at(1).toString().isEmpty());
    }

    // Drive the desktop's Edit match action. A click on the second search
    // result followed by Return binds that file to the existing occurrence.
    PlaylistItem unresolved;
    unresolved.status = PlaylistItemStatus::Pending;
    unresolved.titleSnapshot = u"Unresolved title"_s;
    unresolved.sourceText = u"Imported fixture title"_s;
    unresolved.query = u"Zulu"_s;
    unresolved.comment = u"Occurrence note"_s;
    QObject request;
    QString playlistId, occurrenceId, error;
    bool created = false;
    desktop.client()->submitPlaylist(&request, {domain::CreatePlaylist{"Fixture playlist", {}, "manual", "private",
        false, false, {LocalCatalogue::playlistInput(unresolved)}}},
        [&](QString id, QStringList rows, QString failure) {
            playlistId = std::move(id);
            occurrenceId = rows.value(0);
            error = std::move(failure);
            created = true;
        });
    QTRY_VERIFY(created);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!playlistId.isEmpty() && !occurrenceId.isEmpty());
    desktop.showWindow();
    QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
    auto *playlist = desktop.window()->findChild<PlaylistView *>();
    QVERIFY(playlist);
    auto *table = playlist->findChild<QTableView *>(u"PlaylistItemTable"_s);
    QVERIFY(table);
    QTRY_COMPARE(table->model()->rowCount(), 1);
    table->setCurrentIndex(table->model()->index(0, 0));
    table->selectRow(0);
    table->setFocus();
    QTest::keyClick(table, Qt::Key_E);
    QTRY_VERIFY(desktop.window()->findChild<PlaylistAddDialog *>());
    auto *dialog = desktop.window()->findChild<PlaylistAddDialog *>();
    auto *list = dialog->findChild<QListView *>();
    auto *box = dialog->findChild<QLineEdit *>();
    QVERIFY(list && box);
    QCOMPARE(box->text(), unresolved.query);
    const auto newQuery = u"Picker"_s;
    box->setText(newQuery);
    QTRY_COMPARE(list->model()->rowCount(), 2);
    const auto index = list->model()->index(1, 0);
    const auto approved = index.data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>();
    QVERIFY(approved.localFile && approved.localCatalogue);
    QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, list->visualRect(index).center());
    QCOMPARE(list->currentIndex().row(), 1);
    QTest::keyClick(box, Qt::Key_Return);
    QTRY_VERIFY(!desktop.window()->findChild<PlaylistAddDialog *>());
    QTRY_VERIFY([&] {
        const auto core = domain::CoreStore::open(*desktop.client()->environment().localCatalogue);
        if (!core) return false;
        int count = 0;
        bool ok = false;
        const auto visited = core->visitPlaylistEditorRows(playlistId.toStdString(), [&](const domain::PlaylistEditorRow &row) {
            ++count;
            const auto body = md::decodeRecord(row.body);
            const auto *ext = md::member(body, "extensions");
            const auto metaEv = row.editorMetadata.empty() ? md::Value{} : md::decodeRecord(row.editorMetadata);
            const auto *metaVal = md::member(metaEv, "value");
            ok = row.place == 0 && md::textMember(body, "id") == occurrenceId.toStdString()
                && md::textMember(body, "bound_to") == approved.localFile->id.toStdString()
                && md::textMember(body, "recording") == approved.localCatalogue->recording.toStdString()
                && md::textMember(body, "text") == unresolved.sourceText.toStdString()
                && ext == nullptr
                && md::textMember(metaEv, "class") == "private"
                && metaVal && md::textMember(*metaVal, "query") == newQuery.toStdString()
                && row.comment && *row.comment == unresolved.comment.toStdString();
        }, {});
        return visited && count == 1 && ok;
    }());
    QCOMPARE(desktop.client()->snapshot().queue.resetSerial, queueBefore.resetSerial);
    QCOMPARE(desktop.client()->snapshot().queue.currentIndex, queueBefore.currentIndex);
    QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), queueBefore.tracks.size());
    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::coreQueueParity()
{
    // The native threaded desktop must project the same current and named
    // queues as the parity fixture after restart. Legacy queue keys stay absent.
    QFile reference(qEnvironmentVariable("MUZAITEN_PARITY_FIXTURE"));
    QVERIFY(reference.open(QIODevice::ReadOnly));
    const auto expected = QJsonDocument::fromJson(reference.readAll()).object().value(u"queue"_s).toObject();
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const QString chorusPath = media.filePath(u"chorus.wav"_s);
    const QString copyPath = media.filePath(u"chorus-copy.wav"_s);
    const QString interludePath = media.filePath(u"interlude.wav"_s);
    for (const auto &file : {chorusPath, copyPath, interludePath}) QVERIFY(taggedAudio(file, nullptr));
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        AppCore::LocalFileAdmissionResult admitted;
        bool admittedDone = false;
        desktop.client()->admitLocalFiles(desktop.client(), {chorusPath, copyPath, interludePath},
            [&](AppCore::LocalFileAdmissionResult result) {
                admitted = std::move(result);
                admittedDone = true;
            });
        QTRY_VERIFY(admittedDone);
        QVERIFY2(admitted.error.isEmpty(), qPrintable(admitted.error));
        QCOMPARE(admitted.items.size(), 3);
        for (const auto &item : admitted.items) {
            QVERIFY2(item.track.has_value(), qPrintable(item.error));
        }
        const Track chorus = *admitted.items.at(0).track;
        const Track copy = *admitted.items.at(1).track;
        const Track interlude = *admitted.items.at(2).track;
        desktop.client()->post([=](AppCore &core) {
            core.player()->resetQueue({chorus, interlude, chorus, copy}, 2, 4);
            core.queueSession()->saveCurrentQueueAs(u"Fixture saved queue"_s);
            core.queueSession()->setQueueIdentity(u"fixture-current"_s);
            core.player()->resetQueue({copy, chorus, interlude, chorus}, 1, 3);
            core.queueSession()->saveQueueState();
        });
        QTRY_COMPARE(desktop.client()->queueSnapshots().value(u"saved"_s).toArray().size(), 1);
        QVERIFY(desktop.shutdown());
    }

    NavigationFixture reopened(factory, RuntimeHost::Mode::Threaded);
    QVERIFY(reopened.start({}, 10000, &generation));
    const auto &queue = reopened.client()->snapshot().queue;
    const auto saved = reopened.client()->queueSnapshots().value(u"saved"_s).toArray().at(0).toObject();
    QJsonArray livePaths, savedPaths;
    QSet<QString> occurrenceIds;
    for (const auto &row : queue.tracks) {
        livePaths.push_back(QFileInfo(row.path).fileName());
        QVERIFY(!row.queueOccurrenceId.isEmpty() && !occurrenceIds.contains(row.queueOccurrenceId));
        occurrenceIds.insert(row.queueOccurrenceId);
    }
    for (const auto &entry : saved.value(u"tracks"_s).toArray()) {
        const auto row = QueueSession::snapshotTrackFromJson(entry.toObject());
        savedPaths.push_back(QFileInfo(row.path).fileName());
        QVERIFY(!row.queueOccurrenceId.isEmpty() && !occurrenceIds.contains(row.queueOccurrenceId));
        occurrenceIds.insert(row.queueOccurrenceId);
    }
    const auto path = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto core = domain::CoreStore::open(*path);
    QVERIFY(core);
    const auto savedId = saved.value(u"id"_s).toString().toStdString();
    const auto lookup = core->queueDocument(savedId);
    const auto current = core->currentQueue();
    QVERIFY(lookup && *lookup && current && *current);
    const QJsonObject actual{
        {"current", QJsonObject{{"id", queue.id}, {"paths", livePaths}, {"index", queue.currentIndex},
            {"play_next", queue.playNextInsertIndex}}},
        {"saved", QJsonArray{QJsonObject{{"name", saved.value(u"name"_s)}, {"paths", savedPaths},
            {"index", saved.value(u"index"_s)}, {"play_next", saved.value(u"playNextInsertIndex"_s)},
            {"has_distinct_id", savedId != (*current)->id}, {"lookup_matches", (*lookup)->id == savedId}}}}};
    QCOMPARE(actual, expected);
    reopened.client()->player()->removeRows({0, 1, 2, 3});
    QTRY_VERIFY(reopened.client()->snapshot().queue.tracks.isEmpty());
    QVERIFY(reopened.shutdown());
    const auto afterClear = domain::CoreStore::open(*path);
    QVERIFY(afterClear);
    const auto empty = afterClear->currentQueue();
    QVERIFY(empty && *empty && (*empty)->occurrences.empty());
    QCOMPARE((*empty)->metadata.currentIndex, -1);
    QCOMPARE((*empty)->metadata.playNextIndex, -1);
    QVERIFY(afterClear->queueDocument(savedId).value_or(std::nullopt));
    SettingsStore legacy(stores.settings(false).path());
    for (const auto &key : {u"queue.state"_s, u"queue.cursor"_s, u"queue.snapshots"_s})
        QCOMPARE(legacy.setting(key, u"absent"_s), u"absent"_s);
}

void LocalFileExplorerTest::sharingPrivacyOccurrenceExtensions()
{
    namespace md = muzaiten::musicdata;
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restoreEnv([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state;
    QTemporaryDir media;
    QTemporaryDir exports;
    QVERIFY(state.isValid() && media.isValid() && exports.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto profile = StoreGeneration::select().profile();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(profile, generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));

    const auto root = media.filePath(u"SecretPrivateLibrary"_s);
    QVERIFY(QDir().mkpath(root));
    const auto first = root + u"/alpha-private.wav"_s;
    const auto second = root + u"/beta-private.wav"_s;
    QVERIFY(taggedAudio(first, nullptr, "Alpha Song", "1/2", "1/1"));
    QVERIFY(taggedAudio(second, nullptr, "Beta Song", "2/2", "1/1"));

    const auto corePath = domain::CorePath::checked(profile, generation);
    QVERIFY(corePath.has_value());
    const auto factory = [] { return new RuntimeTest::InertPlayback; };

    QString playlistId, occId, recA, fileA, recB, fileB;
    const auto extConn = QString::fromStdString(md::TypeId::mint("connection").format());
    const auto extListing = QString::fromStdString(md::TypeId::mint("listing").format());
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        desktop.client()->post([root](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, root));
        QTRY_VERIFY([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            auto lookup = [&](const QString &filePath, QString &recOut, QString &fileOut) {
                const auto ok = core->visitCapturedLocalFile(QFile::encodeName(filePath).toStdString(), std::nullopt,
                    [&](const domain::LocalDirectoryFile &f) {
                        if (!f.recording.empty()) {
                            recOut = QString::fromUtf8(f.recording.data(), static_cast<qsizetype>(f.recording.size()));
                            fileOut = QString::fromUtf8(f.id.data(), static_cast<qsizetype>(f.id.size()));
                        }
                    });
                return ok && !recOut.isEmpty() && !fileOut.isEmpty();
            };
            return lookup(first, recA, fileA) && lookup(second, recB, fileB);
        }());

        // 1. Create playlist item with comment, query, external_id via LocalCatalogue::playlistInput.
        PlaylistItem created;
        created.recordingId = recA;
        created.boundSourceId = fileA;
        created.titleSnapshot = u"Alpha Song"_s;
        created.artistSnapshot = u"Alpha Artist"_s;
        created.albumSnapshot = u"Alpha Album"_s;
        created.durationMs = 250;
        created.status = PlaylistItemStatus::Matched;
        created.comment = u"Personal editor note"_s;
        created.query = u"private search query"_s;
        created.externalId = u"ext-42"_s;
        created.sourceText = u"Raw import text"_s;
        QObject ctx;
        QString err;
        desktop.client()->submitPlaylist(&ctx, {domain::CreatePlaylist{
            .name = "Privacy List", .description = "Public description",
            .occurrences = {LocalCatalogue::playlistInput(created)}}},
            [&](QString pid, QStringList ids, QString failure) {
                playlistId = std::move(pid);
                occId = ids.value(0);
                err = std::move(failure);
            });
        QTRY_VERIFY(!playlistId.isEmpty() || !err.isEmpty());
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QVERIFY(!occId.isEmpty());

        // Verify clean occurrence.extensions and proper sidecar storage.
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            bool verified = false;
            QVERIFY(core->visitPlaylistEditorRows(playlistId.toStdString(), [&](const domain::PlaylistEditorRow &r) {
                const auto body = md::decodeRecord(r.body);
                QCOMPARE(md::member(body, "extensions"), nullptr);
                QVERIFY(r.comment && *r.comment == "Personal editor note");
                QVERIFY(!r.editorMetadata.empty());
                const auto ev = md::decodeRecord(r.editorMetadata);
                QCOMPARE(md::textMember(ev, "class"), std::string_view("private"));
                const auto *val = md::member(ev, "value");
                QVERIFY(val != nullptr);
                QCOMPARE(md::textMember(*val, "query"), std::string_view("private search query"));
                QCOMPARE(md::textMember(*val, "external_id"), std::string_view("ext-42"));
                verified = true;
            }, {}).has_value());
            QVERIFY(verified);
        }

        // 2. Simulate a pre-fix legacy occurrence body carrying leaked path, comment, query, queue hints,
        //    foreign match-bound residue, and stale source.
        QByteArray pollutedBody;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            const auto rows = core->playlistOccurrences(playlistId.toStdString());
            QVERIFY(rows && rows->size() == 1);
            auto body = md::decodeRecord(md::encodeRecord(rows->front().body));
            auto legacySrc = md::object();
            md::setMember(legacySrc, "row", md::Value{std::uint64_t{11}});
            md::setMember(legacySrc, "ordinal", md::Value{std::uint64_t{0}});
            md::setMember(legacySrc, "status", md::stringValue("matched"));
            md::setMember(legacySrc, "path", md::stringValue("/secret/legacy/dir/song.flac"));
            md::setMember(legacySrc, "comment", md::stringValue("stale legacy comment"));
            auto legacyOcc = md::object();
            md::setMember(legacyOcc, "path", md::stringValue("/secret/legacy/dir/song.flac"));
            auto qExt = md::object();
            md::setMember(qExt, "parentDir", md::stringValue("/secret/parent"));
            md::setMember(qExt, "local_hint", md::stringValue("/secret/hint.flac"));
            md::setMember(qExt, "media_uri", md::stringValue("muzaiten-ext:ext/item"));
            auto muzExt = md::object();
            md::setMember(muzExt, "comment", md::stringValue("stale ext comment"));
            md::setMember(muzExt, "query", md::stringValue("stale ext query"));
            md::setMember(muzExt, "external_id", md::stringValue("stale-ext"));
            md::setMember(muzExt, "queue", std::move(qExt));
            auto foreign = md::object();
            md::setMember(foreign, "raw", md::stringValue("foreign-match-residue"));
            auto exts = md::object();
            md::setMember(exts, "org.muzaiten.legacy-source.v1", std::move(legacySrc));
            md::setMember(exts, "org.muzaiten.legacy-occurrence", std::move(legacyOcc));
            md::setMember(exts, "org.muzaiten", std::move(muzExt));
            md::setMember(exts, "foreign.matcher.v1", std::move(foreign));
            md::setMember(body, "extensions", std::move(exts));
            auto src = md::object();
            md::setMember(src, "remark", md::stringValue("stale source remark"));
            md::setMember(body, "source", std::move(src));
            const auto enc = md::encodeRecord(body);
            pollutedBody = QByteArray(reinterpret_cast<const char *>(enc.data()), static_cast<qsizetype>(enc.size()));
        }

        // Comment edit (replaceMatch=false) must scrub private/personal extension keys while keeping non-private coords.
        PlaylistItem commentEdit = created;
        commentEdit.occurrenceId = occId;
        commentEdit.coreBody = pollutedBody;
        commentEdit.comment = u"Updated personal note"_s;
        bool updated = false;
        desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylistOccurrence{
            playlistId.toStdString(), occId.toStdString(), LocalCatalogue::playlistInput(commentEdit, false, false)}},
            [&](QString, QStringList, QString failure) { err = std::move(failure); updated = true; });
        QTRY_VERIFY(updated);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            const auto rows = core->playlistOccurrences(playlistId.toStdString());
            QVERIFY(rows && rows->size() == 1);
            const auto raw = md::encodeRecord(rows->front().body);
            const QByteArray bytes(reinterpret_cast<const char *>(raw.data()), static_cast<qsizetype>(raw.size()));
            for (const char *forbidden : {"/secret/", "stale legacy comment", "stale ext comment",
                                          "stale ext query", "parentDir", "local_hint", "media_uri",
                                          "org.muzaiten.legacy-occurrence"}) {
                QVERIFY2(!bytes.contains(forbidden), forbidden);
            }
            const auto *legacy = md::member(md::member(rows->front().body, "extensions"), "org.muzaiten.legacy-source.v1");
            QVERIFY(legacy != nullptr);
            QVERIFY(md::member(*legacy, "row") != nullptr);
            QCOMPARE(md::member(*legacy, "path"), nullptr);
            QCOMPARE(md::member(*legacy, "comment"), nullptr);

            // Comment edit must preserve sidecar-only query, external_id, and added_at.
            bool sidecarPreserved = false;
            QVERIFY(core->visitPlaylistEditorRows(playlistId.toStdString(), [&](const domain::PlaylistEditorRow &r) {
                QVERIFY(r.comment && *r.comment == "Updated personal note");
                QVERIFY(!r.editorMetadata.empty());
                const auto ev = md::decodeRecord(r.editorMetadata);
                const auto *val = md::member(ev, "value");
                QVERIFY(val != nullptr);
                QCOMPARE(md::textMember(*val, "query"), std::string_view("private search query"));
                QCOMPARE(md::textMember(*val, "external_id"), std::string_view("ext-42"));
                QVERIFY(md::member(*val, "added_at") != nullptr);
                sidecarPreserved = true;
            }, {}).has_value());
            QVERIFY(sidecarPreserved);
        }

        // Match replacement (replaceMatch=true) must strip ALL stale match-bound extension residue and source.
        PlaylistItem matchEdit = commentEdit;
        matchEdit.recordingId = recB;
        matchEdit.boundSourceId = fileB;
        matchEdit.titleSnapshot = u"Beta Song"_s;
        matchEdit.artistSnapshot = u"Beta Artist"_s;
        matchEdit.albumSnapshot = u"Beta Album"_s;
        matchEdit.query = u"replaced private query"_s;
        matchEdit.coreBody = pollutedBody;
        updated = false;
        desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylistOccurrence{
            playlistId.toStdString(), occId.toStdString(), LocalCatalogue::playlistInput(matchEdit, true, true)}},
            [&](QString, QStringList, QString failure) { err = std::move(failure); updated = true; });
        QTRY_VERIFY(updated);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            bool ok = false;
            QVERIFY(core->visitPlaylistEditorRows(playlistId.toStdString(), [&](const domain::PlaylistEditorRow &r) {
                const auto body = md::decodeRecord(r.body);
                QCOMPARE(md::member(body, "extensions"), nullptr);
                QCOMPARE(md::member(body, "source"), nullptr);
                QCOMPARE(md::textMember(body, "recording"), recB.toStdString());
                QVERIFY(r.comment && *r.comment == "Updated personal note");
                const auto ev = md::decodeRecord(r.editorMetadata);
                const auto *val = md::member(ev, "value");
                QVERIFY(val != nullptr);
                QCOMPARE(md::textMember(*val, "query"), std::string_view("replaced private query"));
                QCOMPARE(md::textMember(*val, "external_id"), std::string_view("ext-42"));
                QVERIFY(md::member(*val, "added_at") != nullptr);
                const auto *cleared = md::get<bool>(md::member(*val, "candidates_cleared"));
                QVERIFY(cleared && *cleared);
                ok = true;
            }, {}).has_value());
            QVERIFY(ok);
        }

        // Regression: rematch -> comment edit -> reload on a legacy-matched occurrence
        // must keep the rematched query, explicit query clear, and cleared candidates.
        {
            PlaylistItem unresolved;
            unresolved.titleSnapshot = u"Legacy Unresolved"_s;
            unresolved.artistSnapshot = u"Legacy Artist"_s;
            unresolved.albumSnapshot = u"Legacy Album"_s;
            unresolved.status = PlaylistItemStatus::Pending;
            auto initialInput = LocalCatalogue::playlistInput(unresolved);
            initialInput.privateMetadata.reset();

            QString legacyListId, legacyOccId;
            desktop.client()->submitPlaylist(&ctx, {domain::CreatePlaylist{
                .name = "Rematch Comment Sequence", .description = {},
                .occurrences = {std::move(initialInput)}}},
                [&](QString pid, QStringList ids, QString failure) {
                    legacyListId = std::move(pid);
                    legacyOccId = ids.value(0);
                    err = std::move(failure);
                });
            QTRY_VERIFY(!legacyListId.isEmpty() || !err.isEmpty());
            QVERIFY2(err.isEmpty(), qPrintable(err));
            QVERIFY(!legacyOccId.isEmpty());

            // Attach a legacy private match evidence row carrying old query, external_id, added_at, and candidates.
            const auto install = domain::CoreStore::open(*corePath).and_then([](const auto &s) { return s.installation(); });
            QVERIFY(install);
            const QString evId = mintId("evidence");
            auto matchJson = QJsonDocument(QJsonObject{
                {"id", evId},
                {"subject", legacyOccId},
                {"kind", u"org.muzaiten.legacy-playlist-match/1"_s},
                {"class", "private"},
                {"origin", QString::fromStdString(install->writerOrigin)},
                {"at", 500},
                {"method", "legacy-playlist-import"},
                {"attribution", QJsonObject{}},
                {"value", QJsonObject{
                    {"source_text", "Legacy Artist - Legacy Unresolved"},
                    {"query", "legacy old query"},
                    {"external_id", "legacy-ext-9"},
                    {"added_at", 777},
                    {"modified_at", 777},
                    {"candidates", QJsonArray{first, second}},
                }},
            }).toJson(QJsonDocument::Compact);
            matchJson.append('\n');
            const auto matchBytes = md::buildTwinRecord(matchJson.toStdString());
            const QString coreFile = QDir(profile.data).filePath(
                u"generations/%1/core.sqlite"_s.arg(QString::fromStdString(generation.text())));
            {
                sqlite3 *db = nullptr;
                QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db,
                    SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
                const QScopeGuard closeDb([&] { sqlite3_close(db); });
                sqlite3_busy_timeout(db, 5000);
                QCOMPARE(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
                const auto lookupRid = [&](const std::string &pub) -> qint64 {
                    sqlite3_stmt *stmt = nullptr;
                    if (sqlite3_prepare_v2(db, "SELECT rid FROM identity WHERE public_id=?1", -1, &stmt, nullptr) != SQLITE_OK) return -1;
                    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
                    sqlite3_bind_text(stmt, 1, pub.c_str(), static_cast<int>(pub.size()), SQLITE_TRANSIENT);
                    return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
                };
                const qint64 occRid = lookupRid(legacyOccId.toStdString());
                const qint64 originRid = lookupRid(install->writerOrigin);
                QVERIFY(occRid > 0 && originRid > 0);

                sqlite3_stmt *insId = nullptr;
                QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,'evidence')",
                    -1, &insId, nullptr), SQLITE_OK);
                const QScopeGuard finId([&] { sqlite3_finalize(insId); });
                const QByteArray evUtf8 = evId.toUtf8();
                sqlite3_bind_text(insId, 1, evUtf8.constData(), static_cast<int>(evUtf8.size()), SQLITE_TRANSIENT);
                QCOMPARE(sqlite3_step(insId), SQLITE_DONE);
                const qint64 evRid = sqlite3_last_insert_rowid(db);

                sqlite3_stmt *insRec = nullptr;
                QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO record(rid,kind,body) VALUES(?1,'evidence',?2)",
                    -1, &insRec, nullptr), SQLITE_OK);
                const QScopeGuard finRec([&] { sqlite3_finalize(insRec); });
                sqlite3_bind_int64(insRec, 1, evRid);
                sqlite3_bind_blob(insRec, 2, matchBytes.data(), static_cast<int>(matchBytes.size()), SQLITE_TRANSIENT);
                QCOMPARE(sqlite3_step(insRec), SQLITE_DONE);

                sqlite3_stmt *insEv = nullptr;
                QCOMPARE(sqlite3_prepare_v2(db,
                    "INSERT INTO evidence(rid,subject_rid,kind,origin_rid) VALUES(?1,?2,'org.muzaiten.legacy-playlist-match/1',?3)",
                    -1, &insEv, nullptr), SQLITE_OK);
                const QScopeGuard finEv([&] { sqlite3_finalize(insEv); });
                sqlite3_bind_int64(insEv, 1, evRid);
                sqlite3_bind_int64(insEv, 2, occRid);
                sqlite3_bind_int64(insEv, 3, originRid);
                QCOMPARE(sqlite3_step(insEv), SQLITE_DONE);

                QCOMPARE(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
            }

            const auto loadSequenceItem = [&]() -> std::optional<PlaylistItem> {
                std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snap;
                desktop.reader()->corePlaylists(&ctx, 1, legacyListId, /*includeItems=*/true,
                    [&](auto res) { snap = std::move(res); });
                if (!QTest::qWaitFor([&] { return snap.has_value(); }, 10000) || !snap->ok()) return std::nullopt;
                if (snap->value->playlists.isEmpty()) return std::nullopt;
                const auto items = snap->value->items.value(snap->value->playlists.front().id);
                if (items.size() != 1) return std::nullopt;
                return items.front();
            };

            const auto beforeRematch = loadSequenceItem();
            QVERIFY(beforeRematch.has_value());
            QCOMPARE(beforeRematch->query, u"legacy old query"_s);
            QCOMPARE(beforeRematch->externalId, u"legacy-ext-9"_s);
            QCOMPARE(beforeRematch->addedAt, qint64{777});
            QCOMPARE(beforeRematch->candidatePaths, (QStringList{first, second}));
            QCOMPARE(beforeRematch->status, PlaylistItemStatus::MultiMatch);

            // Step 1: Rematch with a new query (clears legacy candidates).
            PlaylistItem rematched = *beforeRematch;
            rematched.recordingId = recB;
            rematched.boundSourceId = fileB;
            rematched.titleSnapshot = u"Beta Song"_s;
            rematched.artistSnapshot = u"Beta Artist"_s;
            rematched.albumSnapshot = u"Beta Album"_s;
            rematched.status = PlaylistItemStatus::Matched;
            rematched.query = u"rematched private query"_s;
            updated = false;
            desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylistOccurrence{
                legacyListId.toStdString(), legacyOccId.toStdString(),
                LocalCatalogue::playlistInput(rematched, /*replaceMatch=*/true, /*queryChanged=*/true)}},
                [&](QString, QStringList, QString failure) { err = std::move(failure); updated = true; });
            QTRY_VERIFY(updated);
            QVERIFY2(err.isEmpty(), qPrintable(err));

            const auto afterRematch = loadSequenceItem();
            QVERIFY(afterRematch.has_value());
            QCOMPARE(afterRematch->query, u"rematched private query"_s);
            QVERIFY(afterRematch->candidatePaths.isEmpty());
            QCOMPARE(afterRematch->status, PlaylistItemStatus::Matched);

            // Step 2: Desktop comment edit using default LocalCatalogue::playlistInput(item).
            PlaylistItem commented = *afterRematch;
            commented.comment = u"Post-rematch note"_s;
            updated = false;
            desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylistOccurrence{
                legacyListId.toStdString(), legacyOccId.toStdString(),
                LocalCatalogue::playlistInput(commented)}},
                [&](QString, QStringList, QString failure) { err = std::move(failure); updated = true; });
            QTRY_VERIFY(updated);
            QVERIFY2(err.isEmpty(), qPrintable(err));

            // Step 3: Reload through LibraryReader — rematched query & cleared candidates must survive.
            const auto afterComment = loadSequenceItem();
            QVERIFY(afterComment.has_value());
            QCOMPARE(afterComment->comment, u"Post-rematch note"_s);
            QCOMPARE(afterComment->query, u"rematched private query"_s);
            QVERIFY(afterComment->candidatePaths.isEmpty());
            QCOMPARE(afterComment->externalId, u"legacy-ext-9"_s);
            QCOMPARE(afterComment->addedAt, qint64{777});
            QCOMPARE(afterComment->status, PlaylistItemStatus::Matched);

            // Step 4: Explicit query clear on rematch followed by another comment edit + reload.
            PlaylistItem clearedQuery = *afterComment;
            clearedQuery.recordingId = recA;
            clearedQuery.boundSourceId = fileA;
            clearedQuery.query.clear();
            updated = false;
            desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylistOccurrence{
                legacyListId.toStdString(), legacyOccId.toStdString(),
                LocalCatalogue::playlistInput(clearedQuery, /*replaceMatch=*/true, /*queryChanged=*/true)}},
                [&](QString, QStringList, QString failure) { err = std::move(failure); updated = true; });
            QTRY_VERIFY(updated);
            QVERIFY2(err.isEmpty(), qPrintable(err));

            const auto afterClear = loadSequenceItem();
            QVERIFY(afterClear.has_value());
            QVERIFY(afterClear->query.isEmpty());
            QVERIFY(afterClear->candidatePaths.isEmpty());

            PlaylistItem commentAfterClear = *afterClear;
            commentAfterClear.comment = u"Post-clear note"_s;
            updated = false;
            desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylistOccurrence{
                legacyListId.toStdString(), legacyOccId.toStdString(),
                LocalCatalogue::playlistInput(commentAfterClear)}},
                [&](QString, QStringList, QString failure) { err = std::move(failure); updated = true; });
            QTRY_VERIFY(updated);
            QVERIFY2(err.isEmpty(), qPrintable(err));

            const auto reloadedAfterClear = loadSequenceItem();
            QVERIFY(reloadedAfterClear.has_value());
            QCOMPARE(reloadedAfterClear->comment, u"Post-clear note"_s);
            QVERIFY(reloadedAfterClear->query.isEmpty());
            QVERIFY(reloadedAfterClear->candidatePaths.isEmpty());
            QCOMPARE(reloadedAfterClear->externalId, u"legacy-ext-9"_s);
            QCOMPARE(reloadedAfterClear->addedAt, qint64{777});
        }

        // 3. Playlist-backed queue mirror append + standalone queue save must keep private hints out of extensions.
        Track localTrack;
        localTrack.path = first;
        localTrack.parentDir = root;
        localTrack.filename = u"alpha-private.wav"_s;
        localTrack.title = u"Alpha Song"_s;
        localTrack.artistName = u"Alpha Artist"_s;
        localTrack.albumTitle = u"Alpha Album"_s;
        localTrack.durationMs = 250;
        localTrack.localCatalogue = LocalCatalogueIdentity{recA, recA, {}, {}, {}};
        localTrack.localFile = LocalFileIdentity{fileA, 1, {}};

        Track extTrack;
        extTrack.path = u"muzaiten-ext:test.provider/track-99"_s;
        extTrack.title = u"Remote Song"_s;
        extTrack.artistName = u"Remote Artist"_s;
        extTrack.albumTitle = u"Remote Album"_s;
        extTrack.durationMs = 300;
        extTrack.extensionConnectionId = extConn;
        extTrack.extensionListingId = extListing;
        extTrack.extensionArtworkRef = u"secret-art-ref"_s;
        extTrack.extensionArtworkSha256 = QString(64, u'a');
        extTrack.sourceAttribution = u"secret-provider-attribution"_s;

        desktop.client()->post([playlistId, localTrack, extTrack](AppCore &runtime) {
            runtime.queueSession()->setPlaylistSyncMode(PlaylistSyncMode::LiveMirror);
            runtime.queueSession()->setQueueIdentity(u"mirror-q"_s, u"playlist"_s, 1, u"Privacy List"_s, playlistId);
            runtime.player()->appendTracks({localTrack, extTrack});
        });
        QTRY_VERIFY([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto rows = core->playlistOccurrences(playlistId.toStdString());
            return rows && rows->size() == 3;
        }());
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            const auto rows = core->playlistOccurrences(playlistId.toStdString());
            QVERIFY(rows && rows->size() == 3);
            for (const auto &row : *rows) {
                QCOMPARE(md::member(row.body, "extensions"), nullptr);
                const auto raw = md::encodeRecord(row.body);
                const QByteArray bytes(reinterpret_cast<const char *>(raw.data()), static_cast<qsizetype>(raw.size()));
                for (const char *forbidden : {"SecretPrivateLibrary", "parentDir", "local_hint",
                                              "media_uri", "muzaiten-ext:", "secret-art-ref",
                                              "secret-provider-attribution", "extension_connection", "extension_listing"}) {
                    QVERIFY2(!bytes.contains(forbidden), forbidden);
                }
            }
        }

        // Now save current queue & named queue and verify private hints live in ops_queue_occurrence_hint, not extensions.
        desktop.client()->post([](AppCore &runtime) {
            runtime.queueSession()->markQueueAsSpontaneous();
            runtime.queueSession()->saveQueueState();
            runtime.queueSession()->saveCurrentQueueAs(u"Privacy Saved Queue"_s);
        });
        QTRY_VERIFY([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto cur = core->currentQueue();
            const auto saved = core->savedQueues();
            return cur && *cur && (*cur)->occurrences.size() == 2 && saved && !saved->empty();
        }());
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            const auto cur = core->currentQueue();
            QVERIFY(cur && *cur && (*cur)->occurrences.size() == 2);
            for (const auto &row : (*cur)->occurrences) {
                const auto raw = md::encodeRecord(row.body);
                const QByteArray bytes(reinterpret_cast<const char *>(raw.data()), static_cast<qsizetype>(raw.size()));
                for (const char *forbidden : {"SecretPrivateLibrary", "parentDir", "local_hint",
                                              "media_uri", "muzaiten-ext:", "secret-art-ref",
                                              "secret-provider-attribution", "extension_connection", "extension_listing"}) {
                    QVERIFY2(!bytes.contains(forbidden), forbidden);
                }
            }
            const auto &extHints = (*cur)->occurrences.at(1).privateHints;
            QCOMPARE(md::textMember(extHints, "media_uri"), std::string_view("muzaiten-ext:test.provider/track-99"));
            QCOMPARE(md::textMember(extHints, "extension_connection"), extConn.toStdString());
            QCOMPARE(md::textMember(extHints, "artwork_ref"), std::string_view("secret-art-ref"));
            const auto &localHints = (*cur)->occurrences.at(0).privateHints;
            QCOMPARE(md::textMember(localHints, "local_hint"), QFile::encodeName(first).toStdString());
        }

        QVERIFY(desktop.shutdown());
    }

    // 4. Export private MZT and project under unclassified-only and personal+unclassified via muzaiten & mdm-conform.
    const auto binDir = QFileInfo(QCoreApplication::applicationFilePath()).dir().filePath(u".."_s);
    const auto ctl = QDir::cleanPath(binDir + u"/muzaiten"_s);
    const auto conform = QDir::cleanPath(binDir + u"/mdm-conform"_s);
    QVERIFY(QFileInfo::exists(ctl) && QFileInfo::exists(conform));
    const auto runTool = [](const QString &program, const QStringList &args) -> QByteArray {
        QProcess proc;
        proc.start(program, args);
        if (!proc.waitForFinished(30000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            qWarning() << program << args << "failed:" << proc.exitCode() << proc.readAllStandardOutput() << proc.readAllStandardError();
            return {};
        }
        return proc.readAllStandardOutput();
    };

    const auto privMzt = exports.filePath(u"privacy-list.mzt"_s);
    QVERIFY(!runTool(ctl, {u"--json"_s, u"export"_s, u"playlist"_s, playlistId, privMzt}).isEmpty());
    QVERIFY(!runTool(conform, {privMzt}).isEmpty());

    for (const bool withPersonal : {false, true}) {
        const QString suffix = withPersonal ? u"personal-unclassified"_s : u"unclassified"_s;
        const auto outMzt = exports.filePath(u"shared-"_s + suffix + u".mzt"_s);
        QStringList args{u"--json"_s, u"export"_s, u"playlist"_s, playlistId, outMzt, u"--sharing"_s,
            u"--include"_s, u"unclassified"_s};
        if (withPersonal) args << u"--include"_s << u"personal"_s;
        QVERIFY(!runTool(ctl, args).isEmpty());
        QVERIFY(!runTool(conform, {outMzt}).isEmpty());
        const auto dump = runTool(conform, {u"dump"_s, outMzt, u"--profile"_s, u"muzaiten"_s});
        QVERIFY(!dump.isEmpty());
        for (const char *forbidden : {"SecretPrivateLibrary", "alpha-private.wav", "beta-private.wav",
                                      "replaced private query", "private search query", "ext-42",
                                      "muzaiten-ext:", "secret-art-ref", "secret-provider-attribution",
                                      "foreign-match-residue", "stale source remark", "parentDir", "local_hint"}) {
            QVERIFY2(!dump.contains(forbidden), forbidden);
        }
        QVERIFY(!dump.contains(extConn.toUtf8()));
        QVERIFY(!dump.contains(extListing.toUtf8()));
        if (withPersonal) {
            QVERIFY(dump.contains("Updated personal note"));
            QVERIFY(dump.contains("\"comment/1\""));
        } else {
            QVERIFY(!dump.contains("Updated personal note"));
        }
    }

    // 5. Checkpoint advance + restore preserves queue private hints and comment/1 annotations.
    const auto ckptDir = exports.filePath(u"ckpt"_s);
    const auto restoreParent = exports.filePath(u"restore-parent"_s);
    QVERIFY(QDir().mkpath(ckptDir) && QDir().mkpath(restoreParent));
    QFile::setPermissions(ckptDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    QFile::setPermissions(restoreParent, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    const auto ckptJson = QJsonDocument::fromJson(runTool(ctl, {u"checkpoint"_s, u"advance"_s, ckptDir})).object();
    QVERIFY(!ckptJson.isEmpty());
    const auto seg = ckptJson.value(u"segments"_s).toArray().last().toObject();
    const auto restoredDir = restoreParent + u"/restored"_s;
    QVERIFY(!runTool(ctl, {u"checkpoint"_s, u"restore"_s, ckptDir,
        ckptJson.value(u"installation"_s).toString(), ckptJson.value(u"core_origin"_s).toString(),
        ckptJson.value(u"history_origin"_s).toString(), seg.value(u"generation"_s).toString(),
        seg.value(u"sha256"_s).toString(), restoredDir, u"restore-hints"_s, u"--own-library"_s}).isEmpty());
    {
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(restoredDir));
        qputenv("MUZAITEN_STORE_GENERATION", "selected");
        const auto restoredSel = StoreGeneration::select().selectedCore();
        QVERIFY(restoredSel != nullptr);
        const auto core = domain::CoreStore::open(*restoredSel);
        QVERIFY(core.has_value());
        const auto cur = core->currentQueue();
        QVERIFY(cur && *cur && (*cur)->occurrences.size() == 2);
        QCOMPARE(md::textMember((*cur)->occurrences.at(1).privateHints, "media_uri"),
                 std::string_view("muzaiten-ext:test.provider/track-99"));
        bool commentRestored = false;
        QVERIFY(core->visitPlaylistEditorRows(playlistId.toStdString(), [&](const domain::PlaylistEditorRow &r) {
            if (r.place == 0 && r.comment && *r.comment == "Updated personal note") commentRestored = true;
        }, {}).has_value());
        QVERIFY(commentRestored);
    }

    // 6. Retiring a playlist with occurrence-subject comment/1 + playlist-item/1 must keep
    //    export library (MLB) and checkpoint advance+restore MLB-CLOSURE valid.
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        QObject ctx;
        bool retired = false;
        QString err;
        desktop.client()->submitPlaylist(&ctx, {domain::UpdatePlaylist{playlistId.toStdString(), {}, {}, true}},
            [&](QString, QStringList, QString failure) { err = std::move(failure); retired = true; });
        QTRY_VERIFY(retired);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QVERIFY(desktop.shutdown());
    }
    const auto retiredLib = exports.filePath(u"retired-library.mlb"_s);
    QVERIFY(!runTool(ctl, {u"--json"_s, u"export"_s, u"library"_s, retiredLib}).isEmpty());
    QVERIFY(!runTool(conform, {retiredLib}).isEmpty());
    const auto freshCkpt = exports.filePath(u"ckpt-retired"_s);
    QVERIFY(QDir().mkpath(freshCkpt));
    QFile::setPermissions(freshCkpt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    const auto retiredCkpt = QJsonDocument::fromJson(runTool(ctl, {u"checkpoint"_s, u"advance"_s, freshCkpt})).object();
    QVERIFY(!retiredCkpt.isEmpty());
    const auto rSeg = retiredCkpt.value(u"segments"_s).toArray().last().toObject();
    const auto restoredRetired = restoreParent + u"/restored-retired"_s;
    QVERIFY(!runTool(ctl, {u"checkpoint"_s, u"restore"_s, freshCkpt,
        retiredCkpt.value(u"installation"_s).toString(), retiredCkpt.value(u"core_origin"_s).toString(),
        retiredCkpt.value(u"history_origin"_s).toString(), rSeg.value(u"generation"_s).toString(),
        rSeg.value(u"sha256"_s).toString(), restoredRetired, u"restore-retired"_s, u"--own-library"_s}).isEmpty());
}

namespace {
template<class T, class Command>
bool submitRadioFixture(domain::DomainCoordinator &owner, Command command)
{
    std::optional<domain::CoreResult<T>> result;
    QObject context;
    const auto sent = owner.submit(&context, std::move(command), [&](auto value) { result = std::move(value); });
    if (!sent || !QTest::qWaitFor([&] { return result.has_value(); }, 10000)) return false;
    if (!*result) qWarning("%s", result->error().detail.c_str());
    return result->has_value();
}

domain::CoreCommand radioFixtureCommand(auto body)
{
    return {QUuid::createUuid().toString().toStdString(), std::move(body), {}};
}

std::string pathRecording(const domain::HistoryPath &pair, const QString &path)
{
    const auto core = domain::CoreStore::open(pair.corePath());
    return core ? core->observedRecordingForPath(QFile::encodeName(path).toStdString()).value_or("") : "";
}

template<class Work>
auto radioQuery(NavigationFixture &desktop, Work work)
{
    using T = std::invoke_result_t<Work, AppCore &>;
    QObject context;
    std::optional<Async::Result<T>> result;
    desktop.client()->queryValue(&context, std::move(work), [&](auto value) { result = std::move(value); });
    if (!QTest::qWaitFor([&] { return result.has_value(); }, 10000) || !result->ok())
        throw std::runtime_error("Selected radio caller did not return a value");
    return std::move(*result->value);
}

bool seedRadioFixture(const domain::HistoryPath &pair, const std::function<bool(domain::DomainCoordinator &)> &seed)
{
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](auto result) { ready = std::move(result); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000) || !*ready) return false;
    const bool seeded = seed(owner);
    bool closed = false;
    owner.close([&] { closed = true; });
    return QTest::qWaitFor([&] { return closed; }, 10000) && seeded;
}

bool runtimeRadioFixture(domain::DomainCoordinator &owner, const char *kind, const QJsonObject &body)
{
    return submitRadioFixture<void>(owner, domain::HistoryRuntimeRecord{
        md::TypeId::mint("evidence").format(), kind, QJsonDocument(body).toJson(QJsonDocument::Compact)});
}
}

void LocalFileExplorerTest::coreFlagsParity()
{
    QFile reference(qEnvironmentVariable("MUZAITEN_PARITY_FIXTURE"));
    QVERIFY(reference.open(QIODevice::ReadOnly));
    const auto expected = QJsonDocument::fromJson(reference.readAll()).object().value("flags").toObject();

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair && initializePair(stores.profile(), generation));
    const QDir music(media.path());
    const auto a = music.filePath(u"chorus.wav"_s);
    const auto b = music.filePath(u"chorus-copy.wav"_s);
    QVERIFY(taggedAudio(a, nullptr, "Chorus"));
    QVERIFY(taggedAudio(b, nullptr, "Chorus"));
    QVERIFY(taggedAudio(music.filePath(u"interlude.wav"_s), nullptr, "Interlude"));
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        QVERIFY(awaitScan(desktop, media.path()));
        QVERIFY(desktop.shutdown());
    }
    const auto aRecording = pathRecording(*pair, a);
    const auto bRecording = pathRecording(*pair, b);
    QVERIFY(!aRecording.empty() && !bRecording.empty() && aRecording != bRecording);
    using domain::RadioAnnotation;
    QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
        return submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(
            domain::EditRadioAnnotations{RadioAnnotation::NeverRadio, 1, {{aRecording, true}}}))
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(
                domain::EditRadioAnnotations{RadioAnnotation::NoLearn, 1, {{bRecording, true}}}));
    }));
    const auto from = QString::fromStdString(std::min(aRecording, bRecording));
    const auto to = QString::fromStdString(std::max(aRecording, bRecording));
    QVERIFY(seedEditions(stores.profile(), generation, media.path(), {}, FixtureArtistAlias{mintId("link"), from, to, {}}));
    {
        auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core);
        const auto alias = core->canonical(domain::AliasRelation::SameAs, aRecording);
        QVERIFY(alias && alias->members.size() == 2);
        // The ordinary alias-expanded view exposes the flagged copy's
        // revision through the unflagged copy, so it is a faulty flag reader.
        const auto installation = core->installation();
        QVERIFY(installation);
        const auto expanded = core->groupedAnnotations(installation->listener, aRecording, "org.muzaiten.no-learn/1");
        QVERIFY(expanded && !expanded->heads.empty());
    }

    legacyHistoryFile = QFile::encodeName(stores.history(false).path());
    legacyHistoryStatements = 0;
    legacyRadioStatements = 0;
    legacyRadioShapeColumns = 0;
    traceLegacyRadio = true;
    sqlite3_auto_extension(instrument);
    const QScopeGuard tracing([] {
        sqlite3_cancel_auto_extension(instrument);
        traceLegacyRadio = false;
        legacyHistoryFile.clear();
    });
    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    const auto flags = [&] {
        return radioQuery(desktop, [music](AppCore &core) {
            QJsonObject files;
            for (const auto *file : {"chorus.wav", "chorus-copy.wav", "interlude.wav", "absent.wav"}) {
                const auto path = music.filePath(QString::fromLatin1(file));
                files.insert(QString::fromLatin1(file), QJsonObject{
                    {"never_radio", core.trackFlag(path, u"never_radio"_s)},
                    {"no_learn", core.trackFlag(path, u"no_learn"_s)}});
            }
            return files;
        });
    };
    const auto revision = [&] {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto current = core ? core->localCatalogueRevision()
                                  : domain::CoreResult<domain::LocalCatalogueRevision>(std::unexpected(core.error()));
        return current ? current->revision : -1;
    };
    const auto beforeRevision = revision();
    QVERIFY(beforeRevision >= 0);
    const auto before = flags();

    // Hold the annotation read itself. A runtime barrier must complete while
    // it is held, and a second copy's flags must still follow its own recording.
    desktop.showWindow();
    desktop.window()->showDemoQueue({});
    auto *screen = desktop.window()->findChild<QueueScreen *>();
    QVERIFY(screen);
    auto *queue = screen->findChild<QTableView *>();
    QVERIFY(queue);
    auto release = qScopeGuard([] { pauseQueueAnnotationRead = false; queueAnnotationRelease.release(); });
    pauseQueueAnnotationRead = true;
    Track queued;
    queued.path = a;
    queued.title = u"Chorus"_s;
    queued.localCatalogue.emplace().recording = QString::fromStdString(aRecording);
    desktop.client()->player()->resetQueue({queued});
    QVERIFY(QTest::qWaitFor([] { return queueAnnotationEntered.tryAcquire(); }, 5000));
    QVERIFY2(desktop.drain(2000), "The runtime did not respond while the queue annotation read was held");
    queueAnnotationRelease.release();
    release.dismiss();

    const auto menuFlag = [](QAbstractItemView *view, int row, const QString &label) {
        QRect rect;
        for (int column = 0; column < view->model()->columnCount() && !rect.isValid(); ++column)
            rect = view->visualRect(view->model()->index(row, column));
        if (!rect.isValid()) return false;
        const auto checked = std::make_shared<bool>(false);
        QTimer::singleShot(0, view, [checked, label] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions())
                if (action->text() == label) *checked = action->isChecked();
            menu->close();
        });
        view->customContextMenuRequested(rect.center());
        return *checked;
    };
    QTRY_VERIFY(menuFlag(queue, 0, u"Never play on radio"_s));

    QVERIFY(triggerShortcut(desktop.window(), u"4"_s));
    auto *search = desktop.window()->findChild<SearchView *>();
    QVERIFY(search);
    auto *box = search->findChild<QLineEdit *>();
    auto *results = search->findChild<QListView *>();
    QVERIFY(box && results);
    box->setText(u"title:chorus"_s);
    QTRY_COMPARE(results->model()->rowCount(), 2);
    const auto first = results->model()->index(0, 0).data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>();
    const int copy = first.path == b ? 0 : 1;
    QTRY_VERIFY(menuFlag(results, copy, u"Don't learn from this"_s));
    QVERIFY(!menuFlag(results, copy, u"Never play on radio"_s));

    const auto updated = radioQuery(desktop, [b](AppCore &core) { return core.setTrackFlagForSong(b, u"never_radio"_s, false); });
    QCOMPARE((QJsonObject{{"per_file_after_reopen", before}, {"song_write_succeeded", updated},
        {"after_song_write", flags()}}), expected);
    QCOMPARE(revision(), beforeRevision + 1);
    QVERIFY(desktop.shutdown());
    QVERIFY(!QFileInfo::exists(stores.history(false).path()));
    QCOMPARE(legacyHistoryStatements.load(), 0);
    QCOMPARE(legacyRadioStatements.load(), legacyRadioShapeColumns.load());
}

void LocalFileExplorerTest::portableTrackAnnotationsRequireAcceptedFile()
{
    QTemporaryDir state;
    QVERIFY(state.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair && initializePair(stores.profile(), generation));
    std::optional<domain::CoreInstallation> installation;
    {
        const auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core);
        const auto stored = core->installation();
        QVERIFY(stored);
        installation = *stored;
    }
    const auto origin = QString::fromStdString(installation->writerOrigin);
    const auto listener = QString::fromStdString(installation->listener);
    const auto foreign = mintId("origin");
    const auto accepted = state.filePath(u"accepted.wav"_s);
    const auto untrusted = state.filePath(u"untrusted.wav"_s);
    const auto acceptedFile = mintId("file");
    const auto untrustedFile = mintId("file");
    const auto recording = mintId("recording");
    const auto encode = [](const QJsonObject &body) {
        return md::buildTwinRecord((QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n').toStdString());
    };
    QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
        domain::AdmitCatalogue batch;
        batch.origin = installation->writerOrigin;
        const auto append = [&](auto kind, const QJsonObject &body) { batch.records.push_back({kind, encode(body)}); };
        using enum md::RecordKind;
        append(Recording, {{"id", recording}, {"title", "Portable copy"}});
        for (const auto &[file, path] : {std::pair{acceptedFile, accepted}, std::pair{untrustedFile, untrusted}}) {
            append(File, {{"id", file}, {"locator", QString::fromLatin1(QUrl::fromLocalFile(path).toEncoded())},
                {"size", 1}, {"mtime", 0}});
            append(Evidence, {{"id", mintId("evidence")}, {"subject", recording}, {"origin", origin},
                {"kind", "org.muzaiten.library-row/1"}, {"at", 0}, {"class", "private"},
                {"method", "native-bridge"}, {"attribution", QJsonObject{}},
                {"value", QJsonObject{{"table", "library.tracks"},
                    {"columns", QJsonObject{{"path", path}, {"metadata_scanned", 1}, {"missing", 0}}}}}});
        }
        const auto binding = [&](const QString &file, const QString &writer) {
            return QJsonObject{{"id", mintId("link")}, {"from", file}, {"to", recording}, {"relation", "file-of"},
                {"state", "accepted"}, {"at", 0}, {"origin", writer}, {"supersedes", QJsonArray{}}};
        };
        append(Link, binding(acceptedFile, origin));
        domain::AdmitCatalogue peer;
        peer.origin = foreign.toStdString();
        peer.records.push_back({Link, encode(binding(untrustedFile, foreign))});
        peer.records.push_back({Annotation, encode({{"id", mintId("annotation")}, {"listener", listener},
            {"subject", recording}, {"kind", "org.muzaiten.no-learn/1"}, {"origin", foreign},
            {"at", 0}, {"state", "set"}, {"value", true}, {"class", "personal"}, {"supersedes", QJsonArray{}}})});
        return submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(std::move(batch)))
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(std::move(peer)))
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(
                domain::EditRadioAnnotations{domain::RadioAnnotation::NeverRadio, 1, {{recording.toStdString(), true}}}));
    }));

    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    const auto occurrence = encode({{"bound_to", acceptedFile}, {"recording", recording}});
    Track queued;
    queued.path = accepted;
    queued.queueOccurrenceBody = QByteArray(reinterpret_cast<const char *>(occurrence.data()),
        static_cast<qsizetype>(occurrence.size()));
    Track rejected;
    rejected.path = untrusted;
    rejected.localFile.emplace().id = untrustedFile;
    Track wrongLocator;
    wrongLocator.path = state.filePath(u"elsewhere.wav"_s);
    wrongLocator.localFile.emplace().id = acceptedFile;
    QObject context;
    std::optional<Async::Result<LibraryReader::TrackFlagBatch>> read;
    desktop.reader()->trackFlags(&context, 1, {queued, rejected, wrongLocator},
        [&](auto result) { read = std::move(result); });
    QTRY_VERIFY(read.has_value());
    QVERIFY2(read->ok(), qPrintable(read->error.message));
    QCOMPARE(read->value->size(), 3);
    QVERIFY(read->value->value(accepted).neverRadio);
    QVERIFY(!read->value->value(accepted).noLearn);
    QVERIFY(!read->value->value(untrusted).neverRadio);
    QVERIFY(!read->value->value(wrongLocator.path).neverRadio);
    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::remoteMetadataRedaction()
{
    MprisService service(nullptr, false);
    Track track;
    track.path = u"https://user:credential@example.invalid/media?lease=private-token"_s;
    track.parentDir = track.filename = track.path;
    service.setTrack(track);
    QVERIFY(!service.metadata().contains(u"xesam:url"_s));
    QVERIFY(!service.metadata().contains(u"xesam:title"_s));
    QVERIFY(!service.currentTrackJson().contains(u"credential"_s));
    QVERIFY(!service.currentTrackJson().contains(u"private-token"_s));

    QTemporaryDir state;
    QVERIFY(state.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start());
    const auto ipc = radioQuery(desktop, [track](AppCore &core) {
        core.player()->resetQueue({track});
        core.player()->presentTrack(core.player()->queue().front());
        return QJsonObject{{u"queue"_s, core.handleIpcCommand(u"queue"_s, {})},
                           {u"status"_s, core.handleIpcCommand(u"status"_s, {})}};
    });
    QCOMPARE(ipc.value(u"queue"_s).toObject().value(u"tracks"_s).toArray().size(), 1);
    QVERIFY(ipc.value(u"status"_s).toObject().value(u"file"_s).isObject());
    const auto payload = QJsonDocument(ipc).toJson();
    QVERIFY(!payload.contains("credential") && !payload.contains("private-token"));
    QVERIFY(desktop.shutdown());

    track.path = u"muzaiten-ext:fixture/https%3A%2F%2Fexample.invalid%2Fprivate-token"_s;
    service.setTrack(track);
    QVERIFY(!service.metadata().contains(u"xesam:url"_s));
    QVERIFY(!service.currentTrackJson().contains(u"private-token"_s));

    track.path = u"muzaiten-ext:fixture/opaque-item"_s;
    service.setTrack(track);
    QCOMPARE(service.metadata().value(u"xesam:url"_s).toString(), track.path);
    QVERIFY(!service.currentTrackJson().contains(u"private-token"_s));
}

// Actual player and row actions retain the selected Core subject. Presentation,
// preference edits and reopening preserve the exact rating and its media bytes.
void LocalFileExplorerTest::personalRatingControls()
{
    using domain::PersonalState;
    using domain::Preference;
    QTemporaryDir state, media, legacy;
    QVERIFY(state.isValid() && media.isValid() && legacy.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] { qputenv("MUZAITEN_STATE_ROOT", priorRoot); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    EditionFixture edition;
    const auto a = media.filePath(u"01-opening.wav"_s);
    const auto b = media.filePath(u"02-second-medium.wav"_s);
    edition.firstCopies = {a};
    edition.second = b;
    constexpr auto mbid = "f22ea1d5-1d91-4eda-a5c5-ba0573f2d9c4";
    QVERIFY(taggedAudio(a, mbid, "Same opening", "1/1", "1/2"));
    QVERIFY(taggedAudio(b, mbid, "Second medium", "1/1", "2/2"));
    QVERIFY(seedEditions(stores.profile(), generation, media.path(), {edition}));
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        desktop.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(media.path())));
            QVERIFY(core.database()->upsertTrack(decoy(a)));
            QVERIFY(core.database()->setUserTrackRating(a, 20));
        });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, media.path()));
        QVERIFY(desktop.shutdown());
    }

    const auto first = edition.recording1.toStdString();
    const auto second = edition.recording2.toStdString();
    const auto held = [&](const std::string &subject) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto install = core->installation();
        const std::array subjects{subject};
        auto view = core->personalViews(install->listener, subjects);
        return std::move(view->front());
    };
    const auto installation = [&] {
        return *domain::CoreStore::open(pair->corePath())->installation();
    }();
    const auto importedOrigin = mintId("origin");
    const auto add = [&](domain::DomainCoordinator &owner, const std::string &subject, auto value) {
        return submitRadioFixture<domain::CoreCommandOutcome>(owner, domain::CoreCommand{md::TypeId::mint("edit").format(),
            domain::EditAnnotation{installation.listener, subject, 200, value}, {}});
    };
    QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
        return add(owner, first, domain::RatingEdit{85})
            && add(owner, first, domain::PreferenceEdit{Preference::Dislike});
    }));
    const auto startingRevision = held(first).active.revision;
    const auto initialDislike = held(first).preference.group.current;
    QFile original(a);
    QVERIFY(original.open(QIODevice::ReadOnly));
    const auto bytes = original.readAll();
    original.close();
    const auto mediaBytes = [&] {
        QFile file(a);
        if (!file.open(QIODevice::ReadOnly)) return QByteArray();
        return file.readAll();
    };

    const auto show = [&](NavigationFixture &desktop) {
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        desktop.window()->resize(1160, 760);
        desktop.window()->activateWindow();
        auto *table = desktop.window()->findChild<TrackTable *>();
        auto *grid = desktop.window()->findChild<AlbumGrid *>();
        QVERIFY(table && grid);
        QTRY_COMPARE(grid->rowCount(), 1);
        grid->setCurrentRow(0);
        grid->activateCurrentAlbum();
        QTRY_COMPARE(table->rowCount(), 2);
        QCOMPARE(panelTrack(table, 0).localCatalogue->recording, edition.recording1);
        QCOMPARE(panelTrack(table, 1).localCatalogue->recording, edition.recording2);
        const QVector tracks{panelTrack(table, 0), panelTrack(table, 1)};
        desktop.client()->post([tracks](AppCore &core) {
            core.player()->resetQueue(tracks);
            core.player()->playAt(0, false, true);
        });
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, a);
    };
    const auto ratingStrip = [](NavigationFixture &desktop) {
        return desktop.window()->findChild<QWidget *>(u"playerRating"_s);
    };
    const auto personalButton = [](NavigationFixture &desktop, const QString &name) {
        return desktop.window()->findChild<QToolButton *>(name);
    };
    const auto triggerMenu = [](QAbstractItemView *view, QModelIndex row, const QString &submenu,
        const QString &action, std::function<void()> beforeTrigger = {}) {
        bool triggered = false;
        QTimer wait;
        wait.setInterval(10);
        QObject::connect(&wait, &QTimer::timeout, view, [&] {
            auto *popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!popup) return;
            const auto sections = popup->actions();
            for (auto *entry : sections) {
                if (entry->text() != submenu || !entry->menu()) continue;
                for (auto *target : entry->menu()->actions()) {
                    if (target->text() != action) continue;
                    wait.stop();
                    if (beforeTrigger) beforeTrigger();
                    target->trigger();
                    triggered = true;
                    popup->close();
                    return;
                }
            }
        });
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, view, [] {
            if (auto *popup = QApplication::activePopupWidget()) popup->close();
        });
        timeout.start(4000);
        wait.start();
        view->customContextMenuRequested(view->visualRect(row).center());
        return triggered;
    };

    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        show(desktop);
        auto *heart = personalButton(desktop, u"playerPreference"_s);
        auto *clear = personalButton(desktop, u"playerClearDislike"_s);
        auto *strip = ratingStrip(desktop);
        QVERIFY(heart && clear && strip);
        QTRY_VERIFY(heart->isVisible());
        desktop.window()->repaint();
        desktop.releaseWindow();
        desktop.showWindow();
        heart = personalButton(desktop, u"playerPreference"_s);
        clear = personalButton(desktop, u"playerClearDislike"_s);
        strip = ratingStrip(desktop);
        QTRY_VERIFY(heart->isVisible());
        auto flushed = std::make_shared<std::atomic_bool>(false);
        desktop.client()->post([flushed](AppCore &core) {
            core.m_catalogueOwner->flush(&core, [flushed](bool ok) { flushed->store(ok); });
        });
        QTRY_VERIFY(flushed->load());
        QCOMPARE(held(first).preference.group.current, initialDislike);
        QVERIFY(held(first).preference.value == Preference::Dislike);
        QTRY_VERIFY(clear->isVisible());
        QCOMPARE(clear->accessibleName(), u"Clear dislike"_s);
        QCOMPARE(heart->accessibleName(), u"Like"_s);
        QVERIFY2(strip->toolTip().contains(u"85/100"_s), qPrintable(strip->toolTip()));
        auto *table = desktop.window()->findChild<TrackTable *>();
        QTRY_COMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"85/100"_s);
        auto *queue = desktop.window()->findChild<QueueTable *>();
        QVERIFY(queue);
        auto *rows = queue->findChild<QTableView *>();
        QVERIFY(rows);
        QTRY_COMPARE(rows->model()->index(0, 3).data().toString(), u"4.5 ★"_s);
        QCOMPARE(rows->model()->index(0, 3).data(Qt::ToolTipRole).toString(), u"85/100"_s);
        QVERIFY(saveShot(desktop.window(), u"01-exact-score-and-held-dislike"_s));

        auto *details = personalButton(desktop, u"playerPersonalDetails"_s);
        QVERIFY(details && details->isVisible());
        QTest::mouseClick(details, Qt::LeftButton);
        auto *inspector = desktop.window()->findChild<QDialog *>(u"personalAnnotationDetails"_s);
        QVERIFY(inspector && inspector->isVisible());
        QVERIFY(std::ranges::any_of(inspector->findChildren<QLabel *>(), [](auto *label) {
            return label->text().contains(u"85/100"_s);
        }));
        QVERIFY(saveShot(inspector, u"02-exact-rating-inspector"_s));
        inspector->reject();
        QTest::mouseClick(heart, Qt::LeftButton);
        QTRY_VERIFY(held(first).preference.value == Preference::Like);
        QCOMPARE(held(first).active.revision, startingRevision);
        QCOMPARE(mediaBytes(), bytes);
        QVERIFY(desktop.shutdown());
    }

    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        show(desktop);
        auto *heart = personalButton(desktop, u"playerPreference"_s);
        QTRY_COMPARE(heart->accessibleName(), u"Clear like"_s);
        auto *table = desktop.window()->findChild<TrackTable *>();
        QVERIFY(triggerMenu(table, table->model()->index(0, 0), u"Rating && preference"_s, u"Dislike"_s,
            [&] {
                desktop.client()->player()->playAt(1, false, true);
                QTRY_COMPARE(desktop.client()->player()->currentTrack().path, b);
                table->setCurrentRow(1);
            }));
        QTRY_VERIFY(held(first).preference.value == Preference::Dislike);
        QCOMPARE(held(second).preference.state, PersonalState::Unobserved);
        QCOMPARE(held(first).active.revision, startingRevision);
        QCOMPARE(mediaBytes(), bytes);
        QVERIFY(desktop.shutdown());
    }

    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        show(desktop);
        auto *clear = personalButton(desktop, u"playerClearDislike"_s);
        QTRY_VERIFY(clear->isVisible());
        QTest::mouseClick(clear, Qt::LeftButton);
        QTRY_COMPARE(held(first).preference.state, PersonalState::Cleared);
        QCOMPARE(held(first).active.revision, startingRevision);
        QCOMPARE(mediaBytes(), bytes);
        QVERIFY(desktop.shutdown());
    }

    QCOMPARE(held(first).preference.state, PersonalState::Cleared);
    const auto alternate = mintId("annotation");
    const auto withheld = mintId("annotation");
    const auto competingPreference = mintId("annotation");
    QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
        domain::AdmitCatalogue batch;
        batch.origin = importedOrigin.toStdString();
        const auto append = [&](QJsonObject body) {
            const auto bytes = QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n';
            batch.records.push_back({md::RecordKind::Annotation, md::buildTwinRecord(bytes.toStdString())});
        };
        const auto listener = QString::fromStdString(installation.listener);
        append({{"id", alternate}, {"origin", importedOrigin}, {"subject", edition.recording1}, {"listener", listener},
            {"kind", "rating/1"}, {"at", 100}, {"state", "set"}, {"value", 40}, {"supersedes", QJsonArray{}}});
        append({{"id", competingPreference}, {"origin", importedOrigin}, {"subject", edition.recording1}, {"listener", listener},
            {"kind", "preference/1"}, {"at", 100}, {"state", "set"}, {"value", "like"}, {"supersedes", QJsonArray{}}});
        append({{"id", withheld}, {"origin", importedOrigin}, {"subject", edition.recording2}, {"listener", listener},
            {"kind", "preference/1"}, {"at", 100}, {"state", "set"}, {"value", QJsonObject{{"$withheld", "personal"}}},
            {"supersedes", QJsonArray{}}});
        return submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(std::move(batch)))
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(
                domain::SetOriginTrust{importedOrigin.toStdString(), domain::UserTrust::Grant}));
    }));
    QVERIFY(held(first).ratings.conflict());
    QVERIFY(held(first).preference.group.conflict());
    QCOMPARE(held(second).preference.state, PersonalState::Withheld);

    std::optional<std::string> resolution;
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        show(desktop);
        auto *details = personalButton(desktop, u"playerPersonalDetails"_s);
        QTRY_VERIFY(details->isVisible() && details->text() == u"Rating conflict"_s);
        const auto strip = ratingStrip(desktop);
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, QPoint(30, 11));
        QVERIFY(desktop.drain());
        QVERIFY(held(first).ratings.conflict());
        QTRY_VERIFY(details->isVisible() && details->text() == u"Rating conflict"_s);
        QTest::mouseClick(details, Qt::LeftButton);
        QTRY_VERIFY(desktop.window()->findChild<QDialog *>(u"personalAnnotationDetails"_s));
        auto *inspector = desktop.window()->findChild<QDialog *>(u"personalAnnotationDetails"_s);
        QTRY_VERIFY(inspector->isVisible());
        const auto tables = inspector->findChildren<QTreeWidget *>();
        QCOMPARE(tables.size(), 2);
        auto *heads = tables.front();
        QCOMPARE(heads->topLevelItemCount(), 2);
        QCOMPARE(tables.back()->topLevelItemCount(), 2);
        QTreeWidgetItem *chosen = nullptr;
        QStringList origins;
        for (int row = 0; row < heads->topLevelItemCount(); ++row) {
            auto *item = heads->topLevelItem(row);
            origins << item->text(1);
            if (item->text(2) == alternate) chosen = item;
        }
        QVERIFY(origins.contains(importedOrigin) && origins.contains(QString::fromStdString(installation.writerOrigin)));
        QVERIFY(chosen);
        heads->setCurrentItem(chosen);
        QVERIFY(saveShot(inspector, u"03-rating-conflict-heads"_s));
        desktop.client()->player()->playAt(1, false, true);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, b);
        QTRY_VERIFY(details->isVisible() && details->text() == u"Withheld"_s);
        for (auto *button : inspector->findChildren<QPushButton *>()) {
            if (button->text() == u"Resolve rating with selected value") {
                QTest::mouseClick(button, Qt::LeftButton);
                break;
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(!held(first).ratings.conflict(), 5000);
        QCOMPARE(held(first).active.score, std::optional<unsigned>(40));
        QCOMPARE(held(second).active.state, PersonalState::Unobserved);
        QCOMPARE(held(second).preference.state, PersonalState::Withheld);
        resolution = held(first).ratings.heads.front().edit;
        QVERIFY(resolution);
        {
            const auto core = domain::CoreStore::open(pair->corePath());
            const auto intents = core->ratingIntents(*resolution);
            QVERIFY(intents && !intents->empty());
        }
        QVERIFY(held(first).preference.group.conflict());
        desktop.client()->player()->playAt(0, false, true);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, a);
        QTRY_VERIFY(details->isVisible() && details->text() == u"Preference conflict"_s);
        QTest::mouseClick(details, Qt::LeftButton);
        auto *preferenceInspector = desktop.window()->findChild<QDialog *>(u"personalAnnotationDetails"_s);
        QVERIFY(preferenceInspector && preferenceInspector->isVisible());
        for (auto *button : preferenceInspector->findChildren<QPushButton *>()) {
            if (button->text() == u"Resolve by clearing preference") {
                QTest::mouseClick(button, Qt::LeftButton);
                break;
            }
        }
        QTRY_COMPARE(held(first).preference.state, PersonalState::Cleared);
        QCOMPARE(held(first).ratings.heads.front().edit, resolution);
        auto *grid = desktop.window()->findChild<AlbumGrid *>();
        QVERIFY(triggerMenu(grid, grid->model()->index(0, 0), u"Release rating"_s, u"70/100"_s));
        QTRY_COMPARE(held(edition.release.toStdString()).active.score, std::optional<unsigned>(70));
        QCOMPARE(held(first).active.score, std::optional<unsigned>(40));
        QVERIFY(desktop.shutdown());
    }
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        show(desktop);
        auto *strip = ratingStrip(desktop);
        QTRY_VERIFY(strip->toolTip().contains(u"40/100"_s));
        QCOMPARE(held(first).ratings.heads.front().edit, resolution);
        QCOMPARE(held(first).preference.state, PersonalState::Cleared);
        QCOMPARE(held(edition.release.toStdString()).active.score, std::optional<unsigned>(70));
        QCOMPARE(radioQuery(desktop, [a](AppCore &core) { return core.database()->trackRatingSnapshot(a).userRating0To100; }), 20);
        desktop.client()->player()->playAt(1, false, true);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, b);
        auto *details = personalButton(desktop, u"playerPersonalDetails"_s);
        QTRY_VERIFY(details->isVisible() && details->text() == u"Withheld"_s);
        QVERIFY(retagAudio(b, "Changed after selection"));
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, QPoint(49, 11));
        QTRY_VERIFY(desktop.window()->statusBar()->currentMessage().contains(u"selected file changed"_s, Qt::CaseInsensitive));
        QCOMPARE(held(second).active.state, PersonalState::Unobserved);
        QVERIFY(desktop.shutdown());
    }

    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(legacy.path()));
    NavigationFixture ordinary(factory, RuntimeHost::Mode::Threaded);
    QVERIFY(ordinary.start());
    ordinary.client()->post([a](AppCore &core) {
        auto track = decoy(a);
        QVERIFY(core.database()->upsertTrack(track));
        core.player()->resetQueue({track});
        core.player()->playAt(0, false, true);
    });
    ordinary.showWindow();
    QTRY_COMPARE(ordinary.client()->player()->currentTrack().path, a);
    QVERIFY(!personalButton(ordinary, u"playerPreference"_s)->isVisible());
    QTest::mouseClick(ratingStrip(ordinary), Qt::LeftButton, Qt::NoModifier, QPoint(49, 11));
    QTRY_COMPARE(radioQuery(ordinary, [a](AppCore &core) { return core.database()->trackRatingSnapshot(a).userRating0To100; }), 50);
    QVERIFY(ordinary.shutdown());
}

void LocalFileExplorerTest::playerBarPersonalEditsSurviveFrontierAdvances()
{
    using domain::PersonalState;
    using domain::Preference;
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] { qputenv("MUZAITEN_STATE_ROOT", priorRoot); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    EditionFixture edition;
    const auto a = media.filePath(u"01-opening.wav"_s);
    const auto b = media.filePath(u"02-second.wav"_s);
    edition.firstCopies = {a};
    edition.second = b;
    constexpr auto mbid = "42084d2c-a2fd-415d-a316-cf568eb5d399";
    QVERIFY(taggedAudio(a, mbid, "Frontier first", "1/1", "1/2"));
    QVERIFY(taggedAudio(b, mbid, "Frontier second", "1/1", "2/2"));
    QVERIFY(seedEditions(stores.profile(), generation, media.path(), {edition}));
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        QVERIFY(awaitScan(desktop, media.path()));
        QVERIFY(desktop.shutdown());
    }

    const auto first = edition.recording1.toStdString();
    const auto held = [&](const std::string &subject) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto install = core->installation();
        const std::array subjects{subject};
        auto view = core->personalViews(install->listener, subjects);
        return std::move(view->front());
    };
    const auto currentFrontier = [&] {
        return domain::CoreStore::open(pair->corePath())->installation()->frontier;
    };
    const auto installation = *domain::CoreStore::open(pair->corePath())->installation();

    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    desktop.showWindow();
    desktop.window()->resize(1160, 760);
    desktop.window()->activateWindow();
    auto *table = desktop.window()->findChild<TrackTable *>();
    auto *grid = desktop.window()->findChild<AlbumGrid *>();
    QVERIFY(table && grid);
    QTRY_COMPARE(grid->rowCount(), 1);
    grid->setCurrentRow(0);
    grid->activateCurrentAlbum();
    QTRY_COMPARE(table->rowCount(), 2);
    const QVector tracks{panelTrack(table, 0), panelTrack(table, 1)};
    int catalogueSignals = 0;
    QObject::connect(desktop.client(), &CoreClient::localCatalogueChanged, desktop.window(), [&] {
        ++catalogueSignals;
    });
    const auto frontierBeforePlayback = currentFrontier();
    const auto signalsBeforePlayback = catalogueSignals;
    {
        const auto initialQueue = domain::CoreStore::open(pair->corePath())->currentQueue();
        QVERIFY(initialQueue && !*initialQueue);
    }
    desktop.client()->post([tracks](AppCore &core) {
        core.player()->resetQueue(tracks);
        core.player()->playAt(0, false, true);
    });
    QTRY_COMPARE(desktop.client()->player()->currentTrack().path, a);
    auto *heart = desktop.window()->findChild<QToolButton *>(u"playerPreference"_s);
    auto *clear = desktop.window()->findChild<QToolButton *>(u"playerClearDislike"_s);
    auto *strip = desktop.window()->findChild<QWidget *>(u"playerRating"_s);
    auto *details = desktop.window()->findChild<QToolButton *>(u"playerPersonalDetails"_s);
    QVERIFY(heart && clear && strip && details);
    QTRY_VERIFY(heart->isVisible() && details->isVisible());

    const auto submitCore = [&](domain::CoreCommand command) -> bool {
        auto done = std::make_shared<std::atomic_bool>(false);
        auto ok = std::make_shared<std::atomic_bool>(false);
        desktop.client()->post([command = std::move(command), done, ok](AppCore &core) mutable {
            const auto sent = core.m_catalogueOwner->submit(&core, std::move(command),
                [done, ok](domain::CoreResult<domain::CoreCommandOutcome> result) {
                    ok->store(result.has_value());
                    done->store(true);
                });
            if (!sent) done->store(true);
        });
        return QTest::qWaitFor([&] { return done->load(); }, 5000) && ok->load();
    };
    const auto submitGenre = [&](domain::GenreSettingsEdit edit) -> bool {
        auto done = std::make_shared<std::atomic_bool>(false);
        auto ok = std::make_shared<std::atomic_bool>(false);
        desktop.client()->post([edit = std::move(edit), done, ok](AppCore &core) mutable {
            core.editGenreSettings(std::move(edit), &core, [done, ok](domain::CoreResult<QString> result) {
                ok->store(result.has_value());
                done->store(true);
            });
        });
        return QTest::qWaitFor([&] { return done->load(); }, 5000) && ok->load();
    };
    const auto queueInput = [&](const std::string &recording) {
        auto body = md::object();
        auto display = md::object();
        md::setMember(display, "title", md::stringValue("Frontier first"));
        md::setMember(display, "artist", md::stringValue("Fixture Artist"));
        md::setMember(display, "album", md::stringValue("Fixture Album"));
        md::setMember(display, "duration_ms", md::Value{std::uint64_t{800}});
        md::setMember(body, "display", std::move(display));
        md::setMember(body, "status", md::stringValue("resolved"));
        md::setMember(body, "recording", md::stringValue(recording));
        return domain::QueueOccurrenceInput{{}, {md::encodeRecord(body)}};
    };

    // Wait for QueueSession's automatic queue save to persist the played queue and advance Core's
    // frontier from the pre-playback baseline without emitting localCatalogueChanged, then apply a
    // separate post-presentation cursor advance before clicking Like in PlayerBar.
    QTRY_VERIFY_WITH_TIMEOUT([&] {
        if (currentFrontier() <= frontierBeforePlayback) return false;
        const auto queue = domain::CoreStore::open(pair->corePath())->currentQueue();
        return queue && *queue && (*queue)->occurrences.size() == 2
            && (*queue)->metadata.currentIndex == 0;
    }(), 5000);
    const auto currentQueue = domain::CoreStore::open(pair->corePath())->currentQueue();
    QVERIFY(currentQueue && *currentQueue);
    const auto currentQueueKey = (*currentQueue)->metadata.key;
    const auto frontierBeforeCursor = currentFrontier();
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::QueueCommand{domain::UpdateQueueCursor{currentQueueKey, 0, 1}}, {}}));
    QVERIFY(currentFrontier() > frontierBeforeCursor);
    QCOMPARE(catalogueSignals, signalsBeforePlayback);
    QTest::mouseClick(heart, Qt::LeftButton);
    QTRY_VERIFY_WITH_TIMEOUT(held(first).preference.value == Preference::Like, 5000);
    QTRY_COMPARE(heart->accessibleName(), u"Clear like"_s);

    // Advance Core's frontier via playlist and genre-settings writes, then trigger Dislike from PlayerBar.
    const auto frontierBeforeDislike = currentFrontier();
    const auto signalsBeforeDislike = catalogueSignals;
    std::string playlistId;
    {
        auto done = std::make_shared<std::atomic_bool>(false);
        auto created = std::make_shared<std::string>();
        desktop.client()->post([done, created](AppCore &core) {
            const auto sent = core.m_catalogueOwner->submit(&core,
                domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::PlaylistCommand{domain::CreatePlaylist{"Frontier check", {}}}, {}},
                [done, created](domain::CoreResult<domain::CoreCommandOutcome> result) {
                    if (result && result->playlistId) *created = *result->playlistId;
                    done->store(true);
                });
            if (!sent) done->store(true);
        });
        QTRY_VERIFY_WITH_TIMEOUT(done->load(), 5000);
        playlistId = *created;
    }
    QVERIFY(!playlistId.empty());
    QVERIFY(submitGenre(domain::EditGenreAlias{u"alt rock"_s, u"rock"_s}));
    QVERIFY(submitGenre(domain::EditIgnoredRadioGenre{u"spoken"_s, true, false}));
    QVERIFY(currentFrontier() >= frontierBeforeDislike + 3);
    QCOMPARE(catalogueSignals, signalsBeforeDislike);
    {
        bool triggeredDislike = false;
        QTimer pick;
        pick.setInterval(10);
        QObject::connect(&pick, &QTimer::timeout, heart, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions()) {
                if (action->text() != u"Dislike"_s) continue;
                pick.stop();
                action->trigger();
                triggeredDislike = true;
                menu->close();
                return;
            }
        });
        QTimer::singleShot(3000, heart, [] {
            if (auto *menu = QApplication::activePopupWidget()) menu->close();
        });
        pick.start();
        heart->showMenu();
        QVERIFY(triggeredDislike);
    }
    QTRY_VERIFY_WITH_TIMEOUT(held(first).preference.value == Preference::Dislike, 5000);
    QTRY_VERIFY(clear->isVisible());

    // Advance Core's frontier via UpdateQueueCursor, playlist rename, and genre alias removal, then click Clear.
    const auto frontierBeforeClear = currentFrontier();
    const auto signalsBeforeClear = catalogueSignals;
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::QueueCommand{domain::UpdateQueueCursor{currentQueueKey, 0, 1}}, {}}));
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::PlaylistCommand{domain::UpdatePlaylist{playlistId, "Frontier renamed", {}}}, {}}));
    QVERIFY(submitGenre(domain::EditGenreAlias{u"alt rock"_s, std::nullopt}));
    QVERIFY(currentFrontier() >= frontierBeforeClear + 3);
    QCOMPARE(catalogueSignals, signalsBeforeClear);
    QTest::mouseClick(clear, Qt::LeftButton);
    QTRY_COMPARE(held(first).preference.state, PersonalState::Cleared);
    QTRY_VERIFY(!clear->isVisible());

    // Advance Core's frontier via ReplaceCurrentQueue, playlist edit, and genre edit, then click Stars.
    const auto frontierBeforeStars = currentFrontier();
    const auto signalsBeforeStars = catalogueSignals;
    domain::QueueMetadata replaceMeta;
    replaceMeta.key = currentQueueKey;
    replaceMeta.currentIndex = 0;
    replaceMeta.playNextIndex = 1;
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::QueueCommand{domain::ReplaceCurrentQueue{
            std::move(replaceMeta),
            {queueInput(first), queueInput(edition.recording2.toStdString())}}}, {}}));
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::PlaylistCommand{domain::UpdatePlaylist{playlistId, "Frontier third", {}}}, {}}));
    QVERIFY(submitGenre(domain::EditIgnoredRadioGenre{u"spoken"_s, false, false}));
    QVERIFY(currentFrontier() >= frontierBeforeStars + 3);
    QCOMPARE(catalogueSignals, signalsBeforeStars);
    QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, QPoint(49, 11));
    QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(50));
    QTRY_VERIFY(strip->toolTip().contains(u"50/100"_s));

    // Negative control 1: competing rating write invalidates an already-open conflict dialog's snapshot.
    const auto importedOrigin = mintId("origin");
    const auto competingHead = mintId("annotation");
    {
        domain::AdmitCatalogue batch;
        batch.origin = importedOrigin.toStdString();
        const QJsonObject body{{"id", competingHead}, {"origin", importedOrigin}, {"subject", edition.recording1},
            {"listener", QString::fromStdString(installation.listener)}, {"kind", "rating/1"}, {"at", 300},
            {"state", "set"}, {"value", 20}, {"supersedes", QJsonArray{}}};
        batch.records.push_back({md::RecordKind::Annotation,
            md::buildTwinRecord((QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n').toStdString())});
        QVERIFY(submitCore({md::TypeId::mint("edit").format(), std::move(batch), {}}));
        QVERIFY(submitCore({md::TypeId::mint("edit").format(),
            domain::SetOriginTrust{importedOrigin.toStdString(), domain::UserTrust::Grant}, {}}));
    }
    QTRY_VERIFY(details->isVisible() && details->text() == u"Rating conflict"_s);
    QTest::mouseClick(details, Qt::LeftButton);
    QTRY_VERIFY(desktop.window()->findChild<QDialog *>(u"personalAnnotationDetails"_s));
    auto *inspector = desktop.window()->findChild<QDialog *>(u"personalAnnotationDetails"_s);
    QTRY_VERIFY(inspector->isVisible());
    // Commit a competing rating while the inspector still holds the two-head conflict snapshot.
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, first, 400, domain::RatingEdit{95}}, {}}));
    QCOMPARE(held(first).active.score, std::optional<unsigned>(95));
    desktop.window()->statusBar()->clearMessage();
    bool clickedClearRating = false;
    for (auto *button : inspector->findChildren<QPushButton *>()) {
        if (button->text() == u"Resolve by clearing rating"_s) {
            QTest::mouseClick(button, Qt::LeftButton);
            clickedClearRating = true;
            break;
        }
    }
    QVERIFY(clickedClearRating);
    QTRY_VERIFY_WITH_TIMEOUT(
        desktop.window()->statusBar()->currentMessage().contains(u"Personal annotations changed before the edit"_s),
        5000);
    QCOMPARE(held(first).active.score, std::optional<unsigned>(95));

    // Negative control 2: competing preference and rating writes fail with StaleRevision via RatingSyncService.
    std::vector<std::string> stalePrefHeads, staleRatingHeads;
    {
        const auto view = held(first);
        for (const auto &head : view.preference.group.heads) stalePrefHeads.push_back(head.id);
        for (const auto &head : view.ratings.heads) staleRatingHeads.push_back(head.id);
    }
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, first, 401, domain::PreferenceEdit{Preference::Like}}, {}}));
    {
        auto error = std::make_shared<QString>();
        auto done = std::make_shared<std::atomic_bool>(false);
        desktop.client()->post([subject = edition.recording1, stalePrefHeads, error, done](AppCore &core) {
            core.ratingSyncService()->editPersonalAnnotation(subject, u"dislike"_s, -1, stalePrefHeads,
                [error, done](QString, QString why) {
                    *error = std::move(why);
                    done->store(true);
                });
        });
        QTRY_VERIFY_WITH_TIMEOUT(done->load(), 5000);
        QVERIFY2(error->contains(u"Personal annotations changed before the edit"_s), qPrintable(*error));
        QVERIFY(held(first).preference.value == Preference::Like);
    }
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, first, 402, domain::RatingEdit{30}}, {}}));
    {
        auto error = std::make_shared<QString>();
        auto done = std::make_shared<std::atomic_bool>(false);
        const auto playing = desktop.client()->player()->currentTrack();
        desktop.client()->post([playing, staleRatingHeads, error, done](AppCore &core) {
            core.ratingSyncService()->applyIsolatedRating(playing, 80, [error, done](RatingEditAck ack) {
                *error = std::move(ack.error);
                done->store(true);
            }, u"player_bar"_s, {}, staleRatingHeads);
        });
        QTRY_VERIFY_WITH_TIMEOUT(done->load(), 5000);
        QVERIFY2(error->contains(u"Personal annotations changed before the edit"_s), qPrintable(*error));
        QCOMPARE(held(first).active.score, std::optional<unsigned>(30));
    }

    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::portableImportDesktop_data()
{
    QTest::addColumn<QString>("entry");
    QTest::newRow("selector-menu") << u"menu"_s;
    QTest::newRow("empty-item-menu") << u"item-menu"_s;
    QTest::newRow("selector-key") << u"key"_s;
    QTest::newRow("drop") << u"drop"_s;
    QTest::newRow("foreign-refusal") << u"refuse"_s;
    if (!qEnvironmentVariableIsEmpty("MUZAITEN_TEST_PEER_MZT"))
        QTest::newRow("mahaf-drop") << u"peer"_s;
}

void LocalFileExplorerTest::portableImportDesktop()
{
    QFETCH(QString, entry);
    using namespace muzaiten::musicdata;
    QTemporaryDir state, input;
    QVERIFY(state.isValid() && input.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const bool peer = entry == u"peer";
    const auto file = input.filePath(u"import.mzt"_s);
    const auto queueFile = input.filePath(u"queue-fixture.wav"_s);
    QVERIFY(taggedAudio(queueFile, nullptr));
    const auto playlist = peer ? "playlist_00000000000000000000000001" : TypeId::mint("playlist").format();
    const auto recording = peer ? "recording_00000000000000000000000001" : TypeId::mint("recording").format();
    const std::array ids{peer ? "occurrence_00000000000000000000000001" : TypeId::mint("occurrence").format(),
        peer ? "occurrence_00000000000000000000000002" : TypeId::mint("occurrence").format()};

    TransformOptions settings;
    TransformContext transform(settings);
    TransformRecords records(&transform.memory);
    auto header = object();
    setMember(header, "format", stringValue("mzt"));
    setMember(header, "version", Value{std::uint64_t{1}});
    setMember(header, "draft", Value{std::uint64_t{4}});
    setMember(header, "profile", stringValue("private"));
    setMember(header, "kind", stringValue("playlist"));
    setMember(header, "playlist", stringValue(playlist));
    setMember(header, "name", stringValue("Portable selection"));
    setMember(header, "revision", stringValue(TypeId::mint("revision").format()));
    auto song = object();
    setMember(song, "id", stringValue(recording));
    setMember(song, "title", stringValue("Imported recording"));
    records.emplace_back(RecordKind::Recording, encodeNamed(RecordKind::Recording, song), &transform.memory);
    for (const auto &id : ids) {
        auto occurrence = object();
        auto display = object();
        setMember(display, "title", stringValue("Imported recording"));
        setMember(occurrence, "id", stringValue(id));
        setMember(occurrence, "recording", stringValue(recording));
        setMember(occurrence, "status", stringValue("resolved"));
        setMember(occurrence, "display", std::move(display));
        records.emplace_back(RecordKind::Occurrence, encodeNamed(RecordKind::Occurrence, occurrence), &transform.memory);
    }
    if (peer) {
        QVERIFY(QFile::copy(qEnvironmentVariable("MUZAITEN_TEST_PEER_MZT"), file));
    } else {
        writeCheckedDocument(Carrier::Mzt, header, records, QFile::encodeName(file).constData(), transform, true);
    }
    const auto historyFile = input.filePath(u"history.mhm"_s);
    const auto listener = TypeId::mint("listener").format(), history = TypeId::mint("history").format();
    const auto origin = TypeId::mint("origin").format();
    std::array listens{TypeId::mint("listen").format(), TypeId::mint("listen").format()};
    std::ranges::sort(listens);
    auto historyHeader = object(), scope = object(), coverage = object();
    Value::Array listeners, lineages;
    listeners.push_back(stringValue(listener));
    lineages.push_back(stringValue(history));
    setMember(scope, "listeners", Value{std::move(listeners)});
    setMember(scope, "histories", Value{std::move(lineages)});
    setMember(coverage, "causal_history", stringValue("complete"));
    setMember(coverage, "current_state", stringValue("complete"));
    setMember(historyHeader, "format", stringValue("mhm"));
    setMember(historyHeader, "version", Value{std::uint64_t{1}});
    setMember(historyHeader, "draft", Value{std::uint64_t{4}});
    setMember(historyHeader, "profile", stringValue("private"));
    setMember(historyHeader, "generation", stringValue(TypeId::mint("generation").format()));
    setMember(historyHeader, "inventory", decodeRecord(encodeRecord(scope)));
    setMember(historyHeader, "selection", std::move(scope));
    setMember(historyHeader, "coverage", std::move(coverage));
    records.clear();
    records.emplace_back(RecordKind::Recording, encodeNamed(RecordKind::Recording, song), &transform.memory);
    auto lineage = object();
    setMember(lineage, "id", stringValue(history));
    setMember(lineage, "listener", stringValue(listener));
    setMember(lineage, "kind", stringValue("native"));
    records.emplace_back(RecordKind::History, encodeNamed(RecordKind::History, lineage), &transform.memory);
    for (const auto &id : listens) {
        auto listen = object(), time = object();
        setMember(time, "anchor", stringValue("unknown"));
        setMember(time, "precision", stringValue("second"));
        setMember(time, "utc", Value{std::uint64_t{2000}});
        setMember(listen, "id", stringValue(id));
        setMember(listen, "history", stringValue(history));
        setMember(listen, "origin", stringValue(origin));
        setMember(listen, "recording", stringValue(recording));
        setMember(listen, "witness", stringValue("manual"));
        setMember(listen, "at", std::move(time));
        records.emplace_back(RecordKind::Listen, encodeNamed(RecordKind::Listen, listen), &transform.memory);
    }
    TransformContext historyTransform(settings);
    writeCheckedDocument(Carrier::Mhm, historyHeader, records, QFile::encodeName(historyFile).constData(), historyTransform, true);
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QString sibling, creationError;
        desktop.client()->submitPlaylist(this, {domain::CreatePlaylist{.name = "Existing playlist"}},
            [&](QString id, QStringList, QString error) { sibling = id; creationError = error; });
        QTRY_VERIFY(!sibling.isEmpty() || !creationError.isEmpty());
        QVERIFY2(creationError.isEmpty(), qPrintable(creationError));
        AppCore::LocalFileAdmissionResult admitted;
        bool admittedDone = false;
        desktop.client()->admitLocalFiles(desktop.client(), {queueFile},
            [&](AppCore::LocalFileAdmissionResult result) {
                admitted = std::move(result);
                admittedDone = true;
            });
        QTRY_VERIFY(admittedDone);
        QVERIFY2(admitted.error.isEmpty(), qPrintable(admitted.error));
        QCOMPARE(admitted.items.size(), 1);
        QVERIFY2(admitted.items.front().track.has_value(), qPrintable(admitted.items.front().error));
        const Track admittedTrack = *admitted.items.front().track;
        desktop.client()->post([admittedTrack](AppCore &core) {
            core.player()->resetQueue({admittedTrack}, -1, -1);
        });
        QTRY_COMPARE(desktop.client()->player()->queue().size(), 1);
        QTRY_VERIFY(!desktop.client()->player()->queue().front().queueOccurrenceId.isEmpty());
        const Track queued = desktop.client()->player()->queue().front();
        desktop.showWindow();
        QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
        auto *view = desktop.window()->findChild<PlaylistView *>();
        QVERIFY(view);
        auto *list = view->findChild<QListWidget *>(u"PlaylistList"_s);
        auto *table = view->findChild<QTableView *>(u"PlaylistItemTable"_s);
        QVERIFY(list && table);
        QTRY_COMPARE(list->item(0) ? list->item(0)->text() : QString{}, u"Existing playlist"_s);
        list->setCurrentRow(0);
        QTRY_COMPARE(view->corePlaylistId(view->currentPlaylistId()), sibling);
        QTRY_COMPARE(table->model()->rowCount(), 0);
        QSignalSpy notices(view, &PlaylistView::playlistNotice);
        QSignalSpy legacyImports(view, &PlaylistView::playlistFilesDropped);
        auto *hint = view->findChild<QLabel *>(u"PlaylistDropHint"_s);
        QVERIFY(hint);
        const QPoint target(8, 8);
        const auto drag = [&](const QList<QUrl> &urls, bool accept, const QString &guidance = {}) {
            QMimeData mime;
            mime.setUrls(urls);
            QDragEnterEvent enter(QPointF(target), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(view, &enter);
            QCOMPARE(enter.isAccepted(), accept);
            QCOMPARE(hint->isVisible(), accept);
            if (!guidance.isEmpty())
                QVERIFY(desktop.window()->statusBar()->currentMessage().contains(guidance));
            if (!accept) return;
            if (entry == u"refuse")
                QVERIFY(!desktop.window()->statusBar()->currentMessage().contains(u"one portable file"_s));
            QDragMoveEvent move(QPointF(target), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(view, &move);
            QVERIFY(move.isAccepted());
            QDropEvent drop(target, Qt::CopyAction | Qt::MoveAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(view, &drop);
            QVERIFY(drop.isAccepted());
            QCOMPARE(drop.dropAction(), Qt::CopyAction);
            QVERIFY(!hint->isVisible());
        };
        if (entry == u"refuse") {
            const QUrl foreign = QUrl::fromLocalFile(input.filePath(u"foreign.m3u8"_s));
            QFile m3u(foreign.toLocalFile());
            QVERIFY(m3u.open(QIODevice::WriteOnly));
            QVERIFY(m3u.write("#EXTM3U\n#EXTINF:42,Fixture - A song\n/song.wav\n") > 0);
            m3u.close();
            drag({foreign}, false, u"Mahaf"_s);
            drag({QUrl(u"https://example.invalid/playlist"_s)}, false, u"Mahaf"_s);
            drag({QUrl::fromLocalFile(file), foreign}, false, u"Mahaf"_s);
            drag({QUrl::fromLocalFile(file), QUrl::fromLocalFile(historyFile)}, false, u"one portable file"_s);
            drag({QUrl::fromLocalFile(queued.path)}, false);
            const auto invalid = input.filePath(u"renamed.mzt"_s);
            QVERIFY(QFile::copy(m3u.fileName(), invalid));
            notices.clear();
            drag({QUrl::fromLocalFile(invalid)}, true);
            QTRY_VERIFY(!notices.isEmpty());
            QVERIFY(notices.last().first().toString().startsWith(u"FRAME-MAGIC"_s));
            QVERIFY(notices.last().first().toString().contains(u"Mahaf"_s));
            QVERIFY(legacyImports.isEmpty());
            QVERIFY(!radioQuery(desktop, [file = foreign.toLocalFile()](AppCore &core) {
                core.importService()->importDroppedFiles({file});
                return core.importService()->dropRunning();
            }));
            QCOMPARE(view->corePlaylistId(view->currentPlaylistId()), sibling);
            QCOMPARE(table->model()->rowCount(), 0);
            QCOMPARE(desktop.client()->player()->queue().size(), 1);
            QCOMPARE(desktop.client()->player()->queue().front().path, queued.path);
            QCOMPARE(desktop.client()->player()->queue().front().queueOccurrenceId, queued.queueOccurrenceId);
            QVERIFY(desktop.shutdown());
            const auto path = domain::HistoryPath::checked(stores.profile(), generation);
            QVERIFY(path);
            const auto core = domain::CoreStore::open(path->corePath());
            QVERIFY(core);
            const auto siblings = core->playlists();
            QVERIFY(siblings);
            QCOMPARE(siblings->size(), 1);
            return;
        }

        bool choseInput = false;
        QTimer select;
        select.setInterval(10);
        connect(&select, &QTimer::timeout, this, [&] {
            auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            select.stop();
            connect(dialog, &QDialog::accepted, this, [&] { choseInput = true; });
            dialog->setDirectory(QFileInfo(file).absolutePath());
            dialog->selectFile(QFileInfo(file).fileName());
            if (auto *filename = dialog->findChild<QLineEdit *>(u"fileNameEdit"_s))
                filename->setText(file);
            QMetaObject::invokeMethod(dialog, "accept");
        });
        if (entry == u"drop" || peer) {
            drag({QUrl::fromLocalFile(file)}, true);
        } else {
            select.start();
            QTimer::singleShot(2000, &select, [&] {
                select.stop();
                if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) dialog->reject();
            });
            if (entry == u"key") {
                QTest::keyClick(list, Qt::Key_I);
            } else {
                QStringList importActions;
                QTimer::singleShot(0, this, [&] {
                    auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                    if (!menu) return;
                    QAction *portable = nullptr;
                    for (auto *action : menu->actions()) {
                        if (action->text().startsWith(u"Import "_s)) importActions.append(action->text());
                        if (action->text() == u"Import portable data…"_s) portable = action;
                    }
                    menu->close();
                    if (portable) portable->trigger();
                });
                if (entry == u"menu") list->customContextMenuRequested(list->visualItemRect(list->item(0)).center());
                else table->customContextMenuRequested(target);
                QCOMPARE(importActions, QStringList{u"Import portable data…"_s});
            }
            QVERIFY(choseInput);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!notices.isEmpty(), 5000);
        QVERIFY2(notices.last().first().toString().startsWith(u"Imported 1 playlists"_s),
                 qPrintable(notices.last().first().toString()));
        QVERIFY(legacyImports.isEmpty());
        const auto importedName = peer ? u"Synthetic repeat"_s : u"Portable selection"_s;
        QTRY_COMPARE(list->findItems(importedName, Qt::MatchExactly).size(), 1);
        QCOMPARE(list->findItems(u"Existing playlist"_s, Qt::MatchExactly).size(), 1);
        list->setCurrentItem(list->findItems(importedName, Qt::MatchExactly).front());
        QTRY_COMPARE(table->model()->rowCount(), peer ? 4 : 2);
        QCOMPARE(desktop.client()->player()->queue().size(), 1);
        QCOMPARE(desktop.client()->player()->queue().front().path, queued.path);
        QCOMPARE(desktop.client()->player()->queue().front().queueOccurrenceId, queued.queueOccurrenceId);
        // Paired import requires frontend read snapshots to release the Core journal.
        desktop.releaseWindow();
        QSignalSpy readerStopped(desktop.reader(), &LibraryReader::stopped);
        desktop.reader()->stop();
        QTRY_COMPARE(readerStopped.size(), 1);
        QVERIFY(desktop.drain());
        std::optional<QJsonObject> imported;
        desktop.client()->importPortable(desktop.client(), {QFile::encodeName(historyFile).constData(), {}},
            [&](const QJsonObject &result) { imported = result; });
        QTRY_VERIFY(imported.has_value());
        QVERIFY2(!imported->contains(u"error"_s), qPrintable(imported->value(u"error"_s).toString()));
        const auto &environment = desktop.client()->environment();
        const LibraryReader::Paths paths{environment.libraryPath, environment.playlistPath,
            environment.historyPath, environment.featuresPath, environment.selectedHistory,
            environment.scrobbleDelivery};
        LibraryReader verificationReader(paths, environment.localCatalogue, this);
        std::optional<Async::Result<QList<ListenHistoryStore::HistoryRow>>> shown;
        verificationReader.read(this, 2, [](LibraryReader::Stores &stores) { return stores.historyRows(10); },
            [&](auto result) { shown = std::move(result); });
        QTRY_VERIFY(shown && shown->ok());
        QCOMPARE(shown->value->size(), 2);
        for (int i = 0; i < 2; ++i) {
            const auto &entry = shown->value->at(i);
            QCOMPARE(entry.listenId, QString::fromStdString(listens[1 - i]));
            QCOMPARE(entry.listenedAtSecs, 2);
            QVERIFY(!entry.locallyRecorded && entry.deliveries.isEmpty());
        }
        QSignalSpy verificationStopped(&verificationReader, &LibraryReader::stopped);
        verificationReader.stop();
        QTRY_COMPARE(verificationStopped.size(), 1);
        QVERIFY(desktop.shutdown());
    }
    const auto path = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto core = domain::CoreStore::open(path->corePath());
    QVERIFY(core);
    const auto holds = core->playlistOccurrences(playlist);
    QVERIFY(holds);
    QCOMPARE(holds->size(), peer ? 4U : ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        QCOMPARE(std::string(textMember(holds->at(i).body, "id")), ids[i]);
        QCOMPARE(std::string(textMember(holds->at(i).body, "recording")), recording);
    }
}

void LocalFileExplorerTest::legacyPlaylistIngress()
{
    QTemporaryDir state, input;
    QVERIFY(state.isValid() && input.isValid());
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    QVERIFY(qEnvironmentVariableIsEmpty("MUZAITEN_STORE_GENERATION"));
    const auto stores = StoreGeneration::select();
    QVERIFY(!stores.selectedHistory());
    {
        PlaylistDatabase legacy(u"legacy-playlist-ingress"_s);
        QVERIFY(legacy.open(stores.playlists().path()));
        QVERIFY(legacy.createPlaylist(u"Existing playlist"_s) > 0);
    }

    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start(), qPrintable(desktop.startupError()));
    desktop.showWindow();
    QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
    auto *view = desktop.window()->findChild<PlaylistView *>();
    QVERIFY(view);
    auto *list = view->findChild<QListWidget *>(u"PlaylistList"_s);
    QVERIFY(list);
    QTRY_COMPARE(list->item(0) ? list->item(0)->text() : QString{}, u"Existing playlist"_s);
    list->setCurrentRow(0);
    QTRY_VERIFY(view->currentPlaylistId() > 0);
    QStringList importActions;
    QTimer::singleShot(0, this, [&] {
        auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        if (!menu) return;
        for (const auto *action : menu->actions())
            if (action->text().startsWith(u"Import "_s)) importActions.append(action->text());
        menu->close();
    });
    list->customContextMenuRequested(list->visualItemRect(list->item(0)).center());
    QCOMPARE(importActions, (QStringList{u"Import into this playlist…"_s, u"Import playlist…"_s}));

    auto sawImporter = false;
    QTimer closeDialog;
    closeDialog.setInterval(10);
    connect(&closeDialog, &QTimer::timeout, this, [&] {
        if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            sawImporter = qobject_cast<PlaylistImportDialog *>(dialog) != nullptr;
            dialog->reject();
        }
    });
    closeDialog.start();
    QTest::keyClick(list, Qt::Key_I);
    QTRY_VERIFY(sawImporter);
    closeDialog.stop();

    QFile source(input.filePath(u"Legacy drop.m3u"_s));
    QVERIFY(source.open(QIODevice::WriteOnly));
    QVERIFY(source.write("#EXTM3U\n#EXTINF:42,Fixture - A song\n/song.wav\n") > 0);
    source.close();
    QFile empty(input.filePath(u"Empty playlist.m3u"_s));
    QVERIFY(empty.open(QIODevice::WriteOnly));
    empty.close();
    QMimeData mime;
    mime.setUrls({QUrl::fromLocalFile(source.fileName()), QUrl::fromLocalFile(empty.fileName())});
    const QPoint target(8, 8);
    QDragEnterEvent enter(QPointF(target), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(view, &enter);
    QVERIFY(enter.isAccepted());
    QSignalSpy finished(desktop.client(), &CoreClient::importDropFinished);
    QDropEvent drop(target, Qt::CopyAction | Qt::MoveAction, &mime, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(view, &drop);
    QVERIFY(drop.isAccepted());
    QTRY_COMPARE(finished.size(), 1);
    QVERIFY(!finished.front().front().toBool());
    QVERIFY(finished.front().value(1).toString().contains(u"Empty playlist.m3u"_s));
    QVERIFY(desktop.window()->statusBar()->currentMessage().startsWith(u"Could not finish importing playlists."_s));
    QVERIFY(desktop.shutdown());

    PlaylistDatabase legacy(u"verify-legacy-playlist-ingress"_s);
    QVERIFY(legacy.openReadOnly(stores.playlists().path()));
    const auto playlists = legacy.playlists();
    QCOMPARE(playlists.size(), 2);
    const auto imported = std::ranges::find(playlists, u"Legacy drop"_s, &Playlist::name);
    QVERIFY(imported != playlists.end());
    QCOMPARE(legacy.items(imported->id).size(), 1);
}

void LocalFileExplorerTest::portableControls()
{
    QTemporaryDir state, media, legacy;
    QVERIFY(state.isValid() && media.isValid() && legacy.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto stereoTaggedAudio = [](const QString &path, const char *title) {
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
        {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly)) return false;
            QDataStream stream(&file);
            stream.setByteOrder(QDataStream::LittleEndian);
            constexpr quint32 rate = 8000;
            constexpr quint32 bytes = rate * 4;
            stream.writeRawData("RIFF", 4);
            stream << quint32{36 + bytes};
            stream.writeRawData("WAVEfmt ", 8);
            stream << quint32{16} << quint16{1} << quint16{2} << rate << quint32{rate * 4} << quint16{4} << quint16{16};
            stream.writeRawData("data", 4);
            stream << bytes;
            stream.writeRawData(QByteArray(bytes, '\0').constData(), bytes);
            if (stream.status() != QDataStream::Ok) return false;
        }
        TagLib::FileRef file(QFile::encodeName(path).constData(), false);
        if (file.isNull()) return false;
        TagLib::PropertyMap tags;
        tags.insert("TITLE", TagLib::String(title));
        tags.insert("ARTIST", TagLib::StringList{TagLib::String("Exact performer"), TagLib::String("Guest performer")});
        tags.insert("ALBUMARTIST", TagLib::String("Exact album artist"));
        tags.insert("ALBUM", TagLib::String("Colliding edition"));
        tags.insert("TRACKNUMBER", TagLib::String("2/4"));
        tags.insert("DISCNUMBER", TagLib::String("1/2"));
        return file.file()->setProperties(tags).isEmpty() && file.file()->save();
    };
    const auto a = media.filePath(u"first.wav"_s);
    const auto b = media.filePath(u"second.wav"_s);
    QVERIFY(stereoTaggedAudio(a, "Portable first"));
    QVERIFY(stereoTaggedAudio(b, "Portable second"));
    const auto c = media.filePath(u"third.wav"_s);
    const auto d = media.filePath(u"fourth.wav"_s);
    QVERIFY(taggedAudio(c, nullptr, "Radio candidate one"));
    QVERIFY(taggedAudio(d, nullptr, "Radio candidate two"));
    QVERIFY(retagAudio(c, "Candidate artist A", "Candidate album A"));
    QVERIFY(retagAudio(d, "Candidate artist B", "Candidate album B"));
    QStringList fixturePaths{a, b, c, d};
    for (int i = 0; i < 3; ++i) {
        const auto path = media.filePath(u"fixture-%1.wav"_s.arg(i));
        const auto title = u"Taste fixture %1"_s.arg(i).toUtf8();
        QVERIFY(taggedAudio(path, nullptr, title.constData()));
        fixturePaths.append(path);
    }
    for (const auto &path : fixturePaths) {
        TagLib::FileRef file(QFile::encodeName(path).constData(), false);
        QVERIFY(!file.isNull());
        auto tags = file.file()->properties();
        tags.insert("GENRE", TagLib::StringList{TagLib::String("Synth rock")});
        tags.insert("COMPOSER", TagLib::StringList{TagLib::String("Fixture composer")});
        QVERIFY(file.file()->setProperties(tags).isEmpty() && file.file()->save());
    }
    {
        NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        QVERIFY(awaitScan(desktop, media.path()));
        QVERIFY(desktop.shutdown());
    }
    const auto features = stores.features();
    sqlite3 *analysis = nullptr;
    QCOMPARE(sqlite3_open(QFile::encodeName(features).constData(), &analysis), SQLITE_OK);
    {
        const QScopeGuard close([&] { sqlite3_close(analysis); });
        const auto schema = QByteArray("CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT);"
            "INSERT INTO meta VALUES('schema_version','5');"
            "CREATE TABLE files(path TEXT PRIMARY KEY,content_group_id INTEGER,status TEXT);"
            "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY,file_version TEXT NOT NULL,"
            "content_key TEXT,scalar_version TEXT);");
        QCOMPARE(sqlite3_exec(analysis, schema.constData(), nullptr, nullptr, nullptr), SQLITE_OK);
        for (const auto &path : {a, b, media.filePath(u"missing.wav"_s)}) {
            auto *sql = sqlite3_mprintf("INSERT INTO files VALUES(%Q,7,'ok')", QFile::encodeName(path).constData());
            const auto result = sqlite3_exec(analysis, sql, nullptr, nullptr, nullptr);
            sqlite3_free(sql);
            QCOMPARE(result, SQLITE_OK);
        }
        sqlite3_stmt *proof = nullptr;
        QCOMPARE(sqlite3_prepare_v2(analysis, "INSERT INTO analysis_file_sources VALUES(?1,?2,?3,NULL)",
            -1, &proof, nullptr), SQLITE_OK);
        const QScopeGuard finalizeProof([&] { sqlite3_finalize(proof); });
        for (const auto &path : {a, b}) {
            const auto encoded = QFile::encodeName(path);
            const auto source = AnalysisSource::observe(path);
            QVERIFY(source);
            qint64 budget = AnalysisSource::maxFileBytes;
            const auto version = AnalysisSource::version(*source).toUtf8();
            const auto key = AnalysisSource::contentKey(path, *source, budget).toUtf8();
            QVERIFY(!key.isEmpty());
            sqlite3_bind_text(proof, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(proof, 2, version.constData(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(proof, 3, key.constData(), -1, SQLITE_TRANSIENT);
            QCOMPARE(sqlite3_step(proof), SQLITE_DONE);
            sqlite3_reset(proof);
        }
    }

    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"MUZAITEN_STORE_GENERATION"_s, QString::fromStdString(generation.text()));
    const QDir testDirectory(QCoreApplication::applicationDirPath());
    const auto guard = testDirectory.filePath(u"libtest_portable_sql_guard.so"_s);
    QVERIFY(QFileInfo(guard).isFile());
    environment.insert(u"LD_PRELOAD"_s, guard);
    const auto build = testDirectory.absoluteFilePath(u".."_s);
    const auto app = qEnvironmentVariable("MUZAITEN_PORTABLE_APP", QDir(build).filePath(u"muzaiten-desktop"_s));
    const auto ctl = qEnvironmentVariable("MUZAITEN_PORTABLE_CTL", QDir(build).filePath(u"muzaiten"_s));
    struct Result { int code; QByteArray output, error; };
    const auto run = [&](QStringList args) {
        QProcess process;
        process.setProcessEnvironment(environment);
        process.start(ctl, args);
        if (!process.waitForFinished(10000)) return Result{-1, {}, process.errorString().toUtf8()};
        return Result{process.exitCode(), process.readAllStandardOutput(), process.readAllStandardError()};
    };

    const auto selectedId = environment.value(u"MUZAITEN_STORE_GENERATION"_s);
    environment.remove(u"MUZAITEN_STORE_GENERATION"_s);
    const auto legacyRead = run({u"search"_s, u"--refresh"_s, u"Portable first"_s});
    QCOMPARE(legacyRead.code, 87);
    QVERIFY(legacyRead.error.contains("legacy storage: tracks"));
    environment.insert(u"MUZAITEN_STORE_GENERATION"_s, selectedId);

    const auto search = run({u"search"_s, u"Portable first"_s, u"--json"_s});
    QVERIFY2(search.code == 0, search.error.constData());
    const auto results = QJsonDocument::fromJson(search.output).array();
    QCOMPARE(results.size(), 1);
    const auto portable = results.first().toObject().value(u"portable"_s).toObject();
    const auto recording = portable.value(u"recording_id"_s).toString();
    const auto file = portable.value(u"file_id"_s).toString();
    QVERIFY(recording.startsWith(u"recording_"_s));
    QVERIFY(file.startsWith(u"file_"_s));
    const auto absent = QString::fromStdString(domain::GenerationId::mint().text());
    environment.insert(u"MUZAITEN_STORE_GENERATION"_s, absent);
    const auto missing = run({u"search"_s, u"Portable first"_s});
    QVERIFY(missing.code != 0 && missing.error.contains("unavailable"));
    const auto escape = QDir(stores.profile().data).filePath(u"generations/"_s + absent);
    QVERIFY(QFile::link(media.path(), escape));
    const auto escaped = run({u"search"_s, u"Portable first"_s});
    QVERIFY(escaped.code != 0 && escaped.error.contains("escapes the isolated state root"));
    QVERIFY(QFile::remove(escape));
    environment.insert(u"MUZAITEN_STORE_GENERATION"_s, selectedId);

    const auto genres = run({u"genre-report"_s, u"--json"_s});
    QVERIFY2(genres.code == 0, genres.error.constData());
    QVERIFY(genres.output.contains("synth rock"));
    const auto taste = run({u"radio-taste"_s, u"export"_s, state.filePath(u"taste.json"_s), u"--opt-in"_s, u"--dry-run"_s});
    QVERIFY2(taste.code == 0, taste.error.constData());
    const auto learn = run({u"radio-learn"_s, u"--dry-run"_s});
    QVERIFY(learn.code != 0);
    QVERIFY2(learn.error.contains("not enough listening data yet (have 0"), learn.error.constData());
    auto groups = run({u"duplicate-groups"_s, u"--json"_s});
    QVERIFY2(groups.code == 0 && groups.output.contains(a.toUtf8()), groups.error.constData());
    const auto invalidPin = run({u"pin-copy"_s, u"7"_s, media.filePath(u"missing.wav"_s)});
    QVERIFY(invalidPin.code != 0 && invalidPin.error.contains("not a Core file"));
    const auto pin = run({u"pin-copy"_s, u"7"_s, b, u"--json"_s});
    QVERIFY2(pin.code == 0, pin.error.constData());
    groups = run({u"duplicate-groups"_s, u"--json"_s});
    QCOMPARE(QJsonDocument::fromJson(groups.output).array().first().toObject().value(u"pin"_s).toString(), b);
    QCOMPARE(run({u"unpin-copy"_s, u"7"_s}).code, 0);
    groups = run({u"duplicate-groups"_s, u"--json"_s});
    QVERIFY(QJsonDocument::fromJson(groups.output).array().first().toObject().value(u"pin"_s).toString().isEmpty());

    QProcess player;
    player.setProcessEnvironment(environment);
    player.start(app, QStringList{});
    QVERIFY(player.waitForStarted());
    const QScopeGuard shutDown([&] {
        if (player.state() == QProcess::NotRunning) return;
        player.terminate();
        if (!player.waitForFinished(6000)) { player.kill(); player.waitForFinished(); }
    });
    const auto ipc = [&](QStringList args) { return QJsonDocument::fromJson(run(args << u"--json"_s).output).object(); };
    QJsonObject status;
    const bool answered = QTest::qWaitFor([&] {
        status = ipc({u"status"_s});
        return status.value(u"ok"_s).toBool() || player.state() == QProcess::NotRunning;
    }, 10000);
    QVERIFY2(answered && status.value(u"ok"_s).toBool(), player.readAllStandardError().constData());
    QCOMPARE(status.value(u"generation"_s).toString(), QString::fromStdString(generation.text()));
    {
        QLocalSocket socket;
        socket.connectToServer(IpcSocket::serverPath(AppPaths::stateDir(stores.profile(), false)));
        QVERIFY(socket.waitForConnected(1000));
        socket.write("{\"command\":\"search\",\"args\":{\"query\":\"Portable first\"}}\n");
        QVERIFY(socket.waitForBytesWritten(1000));
        while (!socket.canReadLine() && socket.waitForReadyRead(1000)) {}
        const auto live = QJsonDocument::fromJson(socket.readLine()).object().value(u"results"_s).toArray();
        QCOMPARE(live.size(), 1);
        QCOMPARE(live.first().toObject().value(u"portable"_s).toObject().value(u"file_id"_s).toString(), file);
    }
    QVERIFY(ipc({u"enqueue"_s, u"--recording"_s, recording}).value(u"ok"_s).toBool());
    QVERIFY(ipc({u"enqueue"_s, a}).value(u"ok"_s).toBool());
    const auto queue = ipc({u"queue"_s});
    const auto tracks = queue.value(u"tracks"_s).toArray();
    QCOMPARE(tracks.size(), 2);
    const auto first = tracks.at(0).toObject().value(u"portable"_s).toObject();
    const auto second = tracks.at(1).toObject().value(u"portable"_s).toObject();
    QCOMPARE(first.value(u"file_id"_s).toString(), file);
    QCOMPARE(second.value(u"recording_id"_s).toString(), recording);
    QVERIFY(first.value(u"occurrence_id"_s) != second.value(u"occurrence_id"_s));
    const auto revision = queue.value(u"revision"_s).toInteger();
    const auto jump = [&](const QJsonObject &row, qint64 expected) {
        return ipc({u"jump"_s, row.value(u"occurrence_id"_s).toString(), u"--revision"_s, QString::number(expected)});
    };
    QVERIFY(!jump(second, revision - 1).value(u"ok"_s).toBool());
    QVERIFY(!ipc({u"jump"_s, u"occurrence_00000000000000000000000000"_s}).value(u"ok"_s).toBool());
    QVERIFY(jump(first, revision).value(u"ok"_s).toBool());
    const auto dbus = [](const QString &interface, const QString &property) {
        auto message = QDBusMessage::createMethodCall(u"org.mpris.MediaPlayer2.muzaiten"_s,
            u"/org/mpris/MediaPlayer2"_s, u"org.freedesktop.DBus.Properties"_s, u"Get"_s);
        message.setArguments({interface, property});
        const auto response = QDBusConnection::sessionBus().call(message, QDBus::Block, 2000);
        return response.arguments().value(0).value<QDBusVariant>().variant();
    };
    const auto trackId = [&] {
        const auto metadata = dbus(u"org.mpris.MediaPlayer2.Player"_s, u"Metadata"_s);
        return qdbus_cast<QVariantMap>(metadata).value(u"mpris:trackid"_s).value<QDBusObjectPath>().path();
    };
    const auto id1 = trackId();
    QVERIFY(!id1.isEmpty());
    QVERIFY(ipc({u"play-file"_s, u"--occurrence"_s, second.value(u"occurrence_id"_s).toString()})
        .value(u"ok"_s).toBool());
    const auto id2 = trackId();
    QVERIFY(!id2.isEmpty() && id2 != id1);
    const auto current = QJsonDocument::fromJson(dbus(u"org.muzaiten.Player"_s, u"CurrentTrackJson"_s).toString().toUtf8()).object();
    QCOMPARE(current.value(u"portable"_s).toObject().value(u"occurrence_id"_s), second.value(u"occurrence_id"_s));
    QCOMPARE(current.value(u"track"_s).toObject().value(u"composer"_s).toString(), u"Fixture composer"_s);

    const auto rating = ipc({u"rate"_s, u"raw"_s, u"67"_s, u"--recording"_s, recording}).value(u"ratingEdit"_s).toObject();
    QCOMPARE(rating.value(u"value"_s).toInt(), 67);
    QCOMPARE(rating.value(u"recording"_s).toString(), recording);
    QVERIFY(rating.value(u"id"_s).toString().startsWith(u"edit_"_s));
    for (const auto &value : {u"like"_s, u"dislike"_s, u"clear"_s}) {
        const auto choice = ipc({u"prefer"_s, value, u"--occurrence"_s, second.value(u"occurrence_id"_s).toString()});
        const auto receipt = choice.value(u"preferenceEdit"_s).toObject();
        QCOMPARE(receipt.value(u"subject"_s).toString(), recording);
        QCOMPARE(receipt.value(u"value"_s), value == u"clear"_s ? QJsonValue(QJsonValue::Null) : QJsonValue(value));
    }
    QVERIFY(ipc({u"play-file"_s, u"--file"_s, file}).value(u"ok"_s).toBool());
    QCOMPARE(ipc({u"start-radio"_s, u"--recording"_s, recording}).value(u"radio"_s).toString(), u"started"_s);
    QJsonArray picks;
    QTRY_VERIFY_WITH_TIMEOUT((picks = ipc({u"radio-reasons"_s}).value(u"picks"_s).toArray()).size() > 0, 5000);
    const auto picked = picks.first().toObject().value(u"portable"_s).toObject();
    QVERIFY(picked.contains(u"recording_id"_s) && picked.contains(u"file_id"_s) && picked.contains(u"occurrence_id"_s));
    QVERIFY(!QFileInfo::exists(stores.history(false).path()));

    player.terminate();
    QVERIFY(player.waitForFinished(6000));
    environment.insert(u"MUZAITEN_STATE_ROOT"_s, legacy.path());
    environment.remove(u"MUZAITEN_STORE_GENERATION"_s);
    environment.remove(u"LD_PRELOAD"_s);
    player.setProcessEnvironment(environment);
    player.start(app, QStringList{});
    QVERIFY(player.waitForStarted());
    QTRY_VERIFY_WITH_TIMEOUT((status = ipc({u"status"_s})).value(u"ok"_s).toBool(), 5000);
    QVERIFY(!status.contains(u"generation"_s));
    const auto refused = ipc({u"prefer"_s, u"like"_s});
    QVERIFY(!refused.value(u"ok"_s).toBool());
    QCOMPARE(refused.value(u"error"_s).toString(), u"Portable annotations require a Core generation"_s);
}

void LocalFileExplorerTest::coreRadioParity()
{
    QTemporaryDir state, media, oracle;
    QVERIFY(state.isValid() && media.isValid() && oracle.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair && initializePair(stores.profile(), generation));
    const auto a = media.filePath(u"chorus.wav"_s);
    const auto b = media.filePath(u"chorus-copy.wav"_s);
    const auto c = media.filePath(u"interlude.wav"_s);
    const auto seed = media.filePath(u"seed.wav"_s);
    const auto extra = media.filePath(u"extra.wav"_s);
    const auto closer = media.filePath(u"closer.wav"_s);
    const QStringList paths{a, b, c, seed, extra, closer};
    QVERIFY(taggedAudio(a, nullptr, "Chorus"));
    QVERIFY(taggedAudio(b, nullptr, "Chorus"));
    QVERIFY(taggedAudio(c, nullptr, "Interlude"));
    QVERIFY(taggedAudio(seed, nullptr, "Seed"));
    QVERIFY(taggedAudio(extra, nullptr, "Extra"));
    QVERIFY(taggedAudio(closer, nullptr, "Closer"));
    for (const auto &path : paths) {
        TagLib::FileRef tagged(QFile::encodeName(path).constData(), false);
        QVERIFY(!tagged.isNull());
        auto properties = tagged.file()->properties();
        TagLib::StringList genres{TagLib::String("Rock")};
        if (path == extra || path == closer) {
            genres.append(TagLib::String(path == extra ? "Classical" : "Baroque"));
            properties.erase("TRACKNUMBER");
        }
        properties.insert("GENRE", genres);
        const auto artist = path == a || path == b ? "Chorus artist" : QFileInfo(path).baseName().toStdString();
        properties.replace("ARTIST", TagLib::String(artist));
        QVERIFY(tagged.file()->setProperties(properties).isEmpty() && tagged.file()->save());
    }
    QVERIFY(QFile::remove(b) && QFile::copy(a, b));
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        QVERIFY(awaitScan(desktop, media.path()));
        QVERIFY(desktop.shutdown());
    }

    const auto aRecording = pathRecording(*pair, a);
    const auto bRecording = pathRecording(*pair, b);
    const auto cRecording = pathRecording(*pair, c);
    QVERIFY(!aRecording.empty() && !bRecording.empty() && !cRecording.empty());
    const auto from = QString::fromStdString(std::min(aRecording, cRecording));
    const auto to = QString::fromStdString(std::max(aRecording, cRecording));
    QVERIFY(seedEditions(stores.profile(), generation, media.path(), {}, FixtureArtistAlias{mintId("link"), from, to, {}}));

    std::string aFile;
    {
        const auto snapshot = domain::CoreStore::open(pair->corePath());
        QVERIFY(snapshot);
        QVERIFY(snapshot->visitLocalCatalogue({}, [&](domain::LocalCatalogueFile file) {
            if (file.path == QFile::encodeName(a).toStdString()) aFile = file.file;
        }, {}));
    }
    QVERIFY(!aFile.empty());

    const auto featuresFile = stores.features();
    sqlite3 *analysis = nullptr;
    QCOMPARE(sqlite3_open(QFile::encodeName(featuresFile).constData(), &analysis), SQLITE_OK);
    {
        const QScopeGuard close([&] { sqlite3_close(analysis); });
        const auto sql = QByteArray::fromStdString(
            "CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT);"
            "INSERT INTO meta VALUES('schema_version','5');"
            "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok');"
            "CREATE TABLE content_groups(id INTEGER PRIMARY KEY);"
            "INSERT INTO content_groups VALUES(7);"
            "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY,tempo_bpm REAL,loudness_lufs REAL,"
            "energy REAL,spectral_centroid_mean_hz REAL,version TEXT);"
            "CREATE TABLE file_features(path TEXT PRIMARY KEY,tempo_bpm REAL,loudness_lufs REAL,"
            "energy REAL,spectral_centroid_mean_hz REAL,version TEXT,extractor TEXT);"
            "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY,file_version TEXT NOT NULL,"
            "content_key TEXT,scalar_version TEXT);");
        QCOMPARE(sqlite3_exec(analysis, sql.constData(), nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_stmt *insert = nullptr;
        QCOMPARE(sqlite3_prepare_v2(analysis, "INSERT INTO files(path,content_group_id) VALUES(?1,7)", -1, &insert, nullptr), SQLITE_OK);
        const QScopeGuard finalize([&] { sqlite3_finalize(insert); });
        sqlite3_stmt *proof = nullptr;
        QCOMPARE(sqlite3_prepare_v2(analysis, "INSERT INTO analysis_file_sources VALUES(?1,?2,?3,NULL)",
            -1, &proof, nullptr), SQLITE_OK);
        const QScopeGuard finalizeProof([&] { sqlite3_finalize(proof); });
        for (const auto &path : {a, b}) {
            const auto encoded = QFile::encodeName(path);
            sqlite3_bind_text(insert, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
            QCOMPARE(sqlite3_step(insert), SQLITE_DONE);
            sqlite3_reset(insert);
            const auto source = AnalysisSource::observe(path);
            QVERIFY(source);
            qint64 budget = AnalysisSource::maxFileBytes;
            const auto version = AnalysisSource::version(*source).toUtf8();
            const auto key = AnalysisSource::contentKey(path, *source, budget).toUtf8();
            QVERIFY(!key.isEmpty());
            sqlite3_bind_text(proof, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(proof, 2, version.constData(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(proof, 3, key.constData(), -1, SQLITE_TRANSIENT);
            QCOMPARE(sqlite3_step(proof), SQLITE_DONE);
            sqlite3_reset(proof);
        }
    }
    const FeatureStore features(featuresFile);
    QVERIFY(features.isOpen());

    const auto weights = QJsonDocument::fromJson(TrackScorer::weightsToJson(TrackScorer::defaultWeights())).object();
    constexpr qint64 first = 1704067200;
    using domain::RadioAnnotation;
    const auto remote = mintId("listing");
    QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto installation = core->installation();
        const auto write = [&](auto body) {
            return submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(std::move(body)));
        };
        const auto event = [&](const char *kind, const QJsonObject &body) { return runtimeRadioFixture(owner, kind, body); };
        const auto play = [&](const QString &path, qint64 start, qint64 played) {
            return event("play-event/1", {{"track", QJsonObject{{"path", path}}}, {"source", "radio"},
                {"outcome", "skipped"}, {"started_at", start}, {"played_ms", played}, {"duration_ms", 1000}});
        };
        const auto picked = [&](const QString &path) {
            return event("org.muzaiten.radio-pick/1", {{"track", QJsonObject{{"path", path}}},
                {"occurred_at", first}, {"weights", weights},
                {"components", QJsonArray{QJsonObject{{"name", "genre"}, {"value", 1.0}}}}});
        };
        domain::AdmitCatalogue listing;
        listing.origin = installation->writerOrigin;
        const auto encode = [](const QJsonObject &body) {
            return md::buildTwinRecord((QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n').toStdString());
        };
        const auto append = [&](std::vector<domain::CatalogueItem> &records, md::RecordKind kind, const QJsonObject &body) {
            records.push_back({kind, encode(body)});
        };
        append(listing.records, md::RecordKind::Listing, {{"id", remote}, {"service", "fixture"},
            {"key", "remote"}, {"scope", "public"}});
        append(listing.records, md::RecordKind::Link, {{"id", mintId("link")}, {"from", remote},
            {"to", QString::fromStdString(cRecording)}, {"relation", "listing-of"}, {"state", "accepted"},
            {"at", 0}, {"origin", QString::fromStdString(installation->writerOrigin)}, {"supersedes", QJsonArray{}}});
        const auto history = domain::HistoryStore::open(*pair);
        if (!history) return false;
        const auto installationHistory = history->installation();
        if (!installationHistory) return false;
        const auto lineage = mintId("history");
        std::vector<domain::CatalogueItem> observations;
        append(observations, md::RecordKind::History, {{"id", lineage}, {"kind", "imported"},
            {"listener", QString::fromStdString(installationHistory->listener)}});
        for (const auto at : {first - 1, first + 2}) {
            append(observations, md::RecordKind::Listen, {{"id", mintId("listen")}, {"history", lineage},
                {"origin", QString::fromStdString(installationHistory->writerOrigin)}, {"witness", "provider-row"},
                {"recording", QString::fromStdString(cRecording)},
                {"at", QJsonObject{{"utc", at * 1000}, {"precision", "second"}, {"anchor", "start"}}}});
        }
        for (const auto &[service, count] : {std::pair{"lastfm", 9}, std::pair{"listenbrainz", 6}}) {
            append(observations, md::RecordKind::Evidence, {{"id", mintId("evidence")}, {"subject", lineage},
                {"kind", "aggregate-count/1"}, {"class", "private"}, {"at", first * 1000},
                {"method", "provider-backfill"}, {"attribution", QJsonObject{}},
                {"value", QJsonObject{{"source", service}, {"artist", "Fixture"}, {"title", "Chorus"}, {"count", count},
                    {"synced_at", first * 1000}, {"recording", QString::fromStdString(cRecording)}}}});
        }
        QObject request;
        std::optional<domain::CoreResult<domain::HistoryCommit>> imported;
        const auto sent = owner.appendHistoryObservations(&request, std::move(observations),
            [&](auto result) { imported = std::move(result); });
        if (!sent || !QTest::qWaitFor([&] { return imported.has_value(); }, 10000)) return false;
        if (!*imported) {
            qWarning("%s", imported->error().detail.c_str());
            return false;
        }
        return write(std::move(listing))
            && submitRadioFixture<domain::NativeListenOutcome>(owner,
                domain::ListenCommand{md::TypeId::mint("listen").format(), aRecording,
                    encode({{"utc", (first + 3) * 1000}, {"precision", "second"}, {"anchor", "start"}}),
                    encode({{"file", QString::fromStdString(aFile)}}), {}})
            && write(domain::EditRadioAnnotations{RadioAnnotation::ContentPin, 1, {{aFile, true}}})
            && write(domain::EditRadioAnnotations{RadioAnnotation::NeverRadio, 1, {{pathRecording(*pair, seed), true}}})
            && write(domain::EditRadioAnnotations{RadioAnnotation::NoLearn, 1, {{bRecording, true}}})
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, domain::CoreCommand{md::TypeId::mint("edit").format(),
                domain::EditAnnotation{installation->listener, aRecording, 1, domain::PreferenceEdit{domain::Preference::Dislike}}, {}})
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, domain::CoreCommand{md::TypeId::mint("edit").format(),
                domain::EditAnnotation{installation->listener, aRecording, 1, domain::RatingEdit{70}}, {}})
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, domain::CoreCommand{md::TypeId::mint("edit").format(),
                domain::EditAnnotation{installation->listener, bRecording, 1, domain::PreferenceEdit{domain::Preference::Like}}, {}})
            && submitRadioFixture<domain::CoreCommandOutcome>(owner, domain::CoreCommand{md::TypeId::mint("edit").format(),
                domain::EditAnnotation{installation->listener, bRecording, 1, domain::RatingEdit{60}}, {}})
            && picked(a) && picked(c)
            && play(a, first - 1, 100) && play(a, first, 100) && play(a, first + 1, 500) && play(b, first, 100)
            && event("org.muzaiten.forget-behavior/1", {{"paths", QJsonArray{a}}, {"occurred_at", first - 1},
                {"recording", QString::fromStdString(aRecording)}, {"include_imported", true}})
            && event("org.muzaiten.queue-removal/1", {{"track", QJsonObject{{"path", c}}},
                {"occurred_at", first + 5}, {"was_radio_pick", true}, {"was_unheard", true}});
    }));

    // Independent legacy stores use the same scanned metadata and history.
    Database legacy(u"legacy-radio-oracle"_s);
    QVERIFY(legacy.open(oracle.filePath(u"library.sqlite"_s)));
    ListenHistoryStore oldHistory(oracle.filePath(u"history.sqlite"_s));
    QVERIFY(oldHistory.isOpen());
    TagReader tags;
    for (const auto &path : paths) {
        MetadataBlob::FullMetadata metadata;
        auto track = tags.read(path, &metadata);
        const auto archive = MetadataBlob::encode(metadata);
        track.fullMetadataBlob = archive.data;
        track.fullMetadataRawSize = archive.rawSize;
        QVERIFY(legacy.upsertTrack(track));
    }
    QVERIFY(legacy.setTrackFlag(b, Database::TrackFlag::NoLearn, true));
    QVERIFY(legacy.setTrackFlag(seed, Database::TrackFlag::NeverRadio, true));
    QVERIFY(legacy.setContentGroupPin(7, a));
    QVERIFY(oldHistory.recordListen(legacy.trackForPath(a), first + 3, {}) > 0);
    for (const auto &path : {a, c}) {
        QVERIFY(oldHistory.recordListen(legacy.trackForPath(path), first + 2, {}) > 0);
        QVERIFY(oldHistory.upsertPlaycountBaseline({u"lastfm"_s, u"Fixture"_s, QFileInfo(path).fileName(),
            {}, path, 9, first}));
    }
    QVERIFY(legacy.setUserTrackRating(a, 70));
    QVERIFY(legacy.setUserTrackRating(b, 60));
    QVERIFY(legacy.setUserTrackRating(c, 70)); // Installation-trusted rating follows the accepted recording.
    for (const auto &[path, at, played] : {std::tuple{a, first, qint64(100)},
        std::tuple{a, first + 1, qint64(500)}, std::tuple{b, first, qint64(100)}}) {
        const ListenHistoryStore::PlayEvent event{.startedAtSecs = at, .endedAtSecs = at + 1,
            .playedMs = played, .durationMs = 1000, .outcome = u"skipped"_s, .source = u"radio"_s,
            .track = legacy.trackForPath(path), .sessionId = u"radio-parity"_s};
        QVERIFY(oldHistory.recordPlayEvent(event) > 0);
    }
    const RadioSources legacySources(&legacy, &features, &oldHistory);
    auto legacyInputs = prepareSeededRadio(legacySources, {seed});
    QVERIFY(!legacyInputs.pool.isEmpty());
    const auto expectedKeys = legacySources.resolvedSongKeys();

    legacyHistoryFile = QFile::encodeName(stores.history(false).path());
    legacyHistoryStatements = 0;
    legacyRadioStatements = 0;
    legacyRadioShapeColumns = 0;
    traceLegacyRadio = true;
    sqlite3_auto_extension(instrument);
    const QScopeGuard tracing([] {
        sqlite3_cancel_auto_extension(instrument);
        traceLegacyRadio = false;
        legacyHistoryFile.clear();
    });
    {
        const auto selected = std::make_shared<const domain::HistoryPath>(*pair);
        const RadioWorkerStores worker({stores.library(false), stores.features(false), {}, true, selected});
        QVERIFY2(worker.isOpen(), qPrintable(worker.error()));
        const auto sources = worker.sources();
        const auto keys = sources.resolvedSongKeys();
        // MDM SameAs unites a and c under the same song key while unaliased
        // tracks preserve exact parity with the legacy oracle.
        auto expectedMdmKeys = expectedKeys;
        expectedMdmKeys.insert(c, expectedKeys.value(a));
        QCOMPARE(keys, expectedMdmKeys);
        QCOMPARE(keys.value(a), keys.value(b));
        QCOMPARE(keys.value(a), keys.value(c));
        QCOMPARE(keys.size(), paths.size());
        QVERIFY(!keys.contains(remote));
        const auto poolPaths = [](const auto &pool) {
            QStringList result;
            for (const auto &candidate : pool) result.push_back(candidate.path);
            return result;
        };
        const auto fallback = poolPaths(sources.fallbackPool(500, {}, {}, keys));
        QVERIFY(fallback.contains(extra) && fallback.contains(closer));
        // Pick a match that the fallback alone would not place first.
        const auto match = fallback.front() == extra ? closer : extra;
        const auto genre = match == extra ? u"classical"_s : u"baroque"_s;
        const QHash<QString, QString> aliases{{u"clássica"_s, genre}};
        auto matchedFirst = fallback;
        matchedFirst.removeOne(match);
        matchedFirst.prepend(match);
        const auto aliased = poolPaths(sources.candidatePool({u"clássica"_s}, aliases, {}, keys, {}));
        const auto ignored = poolPaths(sources.candidatePool({genre}, aliases, {genre}, keys, {}));
        [&] { QCOMPARE(aliased, matchedFirst); }();
        [&] { QCOMPARE(ignored, fallback); }();
        {
            const auto held = domain::CoreStore::open(pair->corePath());
            QVERIFY(held);
            const auto accepted = held->recordingSources(cRecording);
            QVERIFY(accepted && std::ranges::any_of(*accepted, [&](const auto &source) {
                return source.kind == domain::RecordingSourceKind::Listing && source.id == remote.toStdString();
            }));
        }
        auto inputs = prepareSeededRadio(sources, {seed});
        QVERIFY2(sources.isOpen(), qPrintable(sources.error()));
        QCOMPARE(inputs.genreIdf, legacyInputs.genreIdf);
        QCOMPARE(inputs.affinities.size(), legacyInputs.affinities.size());
        QCOMPARE(inputs.affinities.value(a).playEvents, 2);
        QCOMPARE(inputs.affinities.value(a).skipped, 1);
        QVERIFY(!inputs.affinities.contains(b));
        // Because a and c share a SameAs canonical recording, their song-key
        // affinity pools without double-counting cRecording's imported listen;
        // queue removal on c remains a learner label only (skipped stays 1 from a).
        for (const auto &path : {a, c}) {
            const auto actual = inputs.affinities.value(path);
            const auto expected = legacyInputs.affinities.value(a);
            QCOMPARE(actual.playEvents, expected.playEvents);
            QCOMPARE(actual.skipped, expected.skipped);
            QCOMPARE(actual.listenCount, 2);
            QCOMPARE(actual.listenCount, expected.listenCount);
            QCOMPARE(actual.baselineMax, 9); // A sum yields 15.
            QCOMPARE(actual.baselineMax, expected.baselineMax);
        }

        const auto orderByPath = [](auto &pool) { std::ranges::sort(pool, {}, &TrackScorer::Candidate::path); };
        orderByPath(inputs.pool);
        orderByPath(legacyInputs.pool);
        QCOMPARE(inputs.pool.size(), legacyInputs.pool.size());
        for (qsizetype i = 0; i < inputs.pool.size(); ++i) {
            const auto &actual = inputs.pool[i];
            const auto &expected = legacyInputs.pool[i];
            QCOMPARE(actual.path, expected.path);
            QCOMPARE(actual.songKey, actual.path == c ? keys.value(a) : expected.songKey);
            QCOMPARE(actual.effectiveRating0To100, expected.effectiveRating0To100);
            QCOMPARE(actual.hasUserRating, expected.hasUserRating);
            QVERIFY(std::ranges::is_permutation(actual.genresFolded, expected.genresFolded));
        }
        const auto rated = [&](const QString &path) {
            return std::ranges::find(inputs.pool, path, &TrackScorer::Candidate::path);
        };
        QVERIFY(rated(a) != inputs.pool.end() && rated(b) != inputs.pool.end());
        const TrackScorer::Affinity oldPlay{.lastPlayedAtSecs = first};
        constexpr qint64 later = first + 200 * 86400;
        QVERIFY(RadioMix::isRediscoveryCandidate(*rated(a), oldPlay, later, 180));
        QVERIFY(!RadioMix::isRediscoveryCandidate(*rated(b), oldPlay, later, 180));
        QCOMPARE(inputs.anchors.size(), 1);
        QCOMPARE(legacyInputs.anchors.size(), 1);
        QRandomGenerator newRng(14), oldRng(14);
        RadioSession newSession(inputs.pool, inputs.affinities, inputs.genreIdf, inputs.anchors.front(), 0, first + 10, &newRng);
        RadioSession oldSession(legacyInputs.pool, legacyInputs.affinities, legacyInputs.genreIdf,
            legacyInputs.anchors.front(), 0, first + 10, &oldRng);
        const auto newPicks = newSession.nextTracks(2, {seed}, [&](const QString &path) { return sources.resolvePick(path, {seed}); });
        const auto oldPicks = oldSession.nextTracks(2, {seed}, [&](const QString &path) { return legacySources.resolvePick(path, {seed}); });
        QVERIFY(!newPicks.isEmpty());
        QCOMPARE(newPicks.size(), oldPicks.size());
        for (qsizetype i = 0; i < newPicks.size(); ++i) {
            QCOMPARE(newPicks[i].path, oldPicks[i].path);
            QCOMPARE(newSession.reasonFor(newPicks[i].path), oldSession.reasonFor(oldPicks[i].path));
            QVERIFY(newPicks[i].localFile && newPicks[i].localCatalogue);
        }
        QCOMPARE(sources.resolvePick(b, {}).path, a);
        QCOMPARE(sources.resolvePick(a, {a}).path, b);
        QCOMPARE(sources.resolvePick(a, {a, b}).path, c);
        QVERIFY(sources.resolvePick(a, {a, b, c}).path.isEmpty());
        QVERIFY(sources.resolvePick(remote, {}).path.isEmpty());
        QVERIFY(sources.resolvePick(u"muzaiten-ext:fixture/remote"_s, {}).path.isEmpty());

        QVector<TrackScorer::Candidate> taste;
        QString error;
        QVERIFY2(TasteProfiles::libraryCandidates(stores.library(false), stores.features(false), &taste, &error,
            &pair->corePath()), qPrintable(error));
        QVERIFY(std::ranges::none_of(taste, [&](const auto &candidate) { return candidate.path == b; }));
        QVERIFY(std::ranges::any_of(taste, [&](const auto &candidate) { return candidate.path == seed; }));
        TasteProfile profile;
        QVERIFY2(TasteProfiles::fromLibrary(stores.library(false), stores.features(false), true, false, &profile,
            &error, &pair->corePath()), qPrintable(error));
        QCOMPARE(profile.genres.value(u"rock"_s), 1.0);
        QVERIFY2(TasteProfiles::importProfile(u"Fixture"_s, profile, false, false, &error), qPrintable(error));
        const auto history = domain::HistoryStore::open(*pair);
        QVERIFY(history);
        const auto learned = WeightLearnerData::loadSamples(*history);
        QVERIFY2(learned.error.isEmpty(), qPrintable(learned.error));
        QCOMPARE(learned.playSamples, 1);
        QCOMPARE(learned.removalSamples, 1);
        QVERIFY(learned.samples[0].earlySkip);
        QCOMPARE(learned.samples[1].weight, WeightLearnerData::kRemovalWeight);
    }

    // Two separate radio song keys share an accepted slot without a same-as link.
    const auto boundRecording = mintId("recording");
    const auto boundSlot = mintId("track");
    QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto history = domain::HistoryStore::open(*pair);
        if (!core || !history) return false;
        const auto installation = core->installation();
        const auto importer = history->installation();
        if (!installation || !importer) return false;
        const auto observation = [](md::RecordKind kind, const QJsonObject &body) {
            return domain::CatalogueItem{kind, md::buildTwinRecord(
                (QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n').toStdString())};
        };
        domain::AdmitCatalogue binding;
        binding.origin = installation->writerOrigin;
        const auto append = [&](md::RecordKind kind, const QJsonObject &body) {
            binding.records.push_back(observation(kind, body));
        };
        const auto link = [&](const QString &from, const char *relation, const QString &to,
            const char *state, const QJsonArray &parents = {}) {
            append(md::RecordKind::Link, {{"id", mintId("link")}, {"from", from}, {"to", to},
                {"relation", relation}, {"state", state}, {"supersedes", parents},
                {"origin", QString::fromStdString(installation->writerOrigin)}, {"at", QDateTime::currentMSecsSinceEpoch()}});
        };
        append(md::RecordKind::Recording, {{"id", boundRecording}, {"title", "Bound recording"}});
        append(md::RecordKind::Release, {{"id", mintId("release")}, {"title", "Bound edition"},
            {"media", QJsonArray{QJsonObject{{"position", 1}, {"tracks", QJsonArray{
                QJsonObject{{"id", boundSlot}, {"position", 1}, {"title", "Bound recording"}}}}}}}});
        link(boundSlot, "plays-recording", boundRecording, "accepted");
        int attached = 0;
        const auto read = core->visitLocalCatalogue({}, [&](domain::LocalCatalogueFile file) {
            const auto path = QFile::decodeName(file.path.c_str());
            if (path != extra && path != closer) return;
            const auto direct = core->linkHeads({file.file, "file-of", domain::EntityTarget{file.observedRecording}});
            if (!direct || direct->state != domain::LinkState::Accepted) return;
            QJsonArray parents;
            for (const auto &id : direct->heads.ids) parents.append(QString::fromStdString(id));
            const auto fileId = QString::fromStdString(file.file);
            link(fileId, "file-of", QString::fromStdString(file.observedRecording), "retracted", parents);
            link(fileId, "file-of", boundSlot, "accepted");
            ++attached;
        }, {});
        if (!read || attached != 2
            || !submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(std::move(binding)))
            || !submitRadioFixture<domain::CoreCommandOutcome>(owner, domain::CoreCommand{md::TypeId::mint("edit").format(),
                domain::EditAnnotation{installation->listener, boundRecording.toStdString(), 1, domain::RatingEdit{78}}, {}}))
            return false;
        const auto lineage = mintId("history");
        QObject request;
        std::optional<domain::CoreResult<domain::HistoryCommit>> imported;
        const auto sent = owner.appendHistoryObservations(&request, {
            observation(md::RecordKind::History, {{"id", lineage}, {"kind", "imported"},
                {"listener", QString::fromStdString(importer->listener)}}),
            observation(md::RecordKind::Listen, {{"id", mintId("listen")}, {"history", lineage},
                {"origin", QString::fromStdString(importer->writerOrigin)}, {"witness", "provider-row"},
                {"recording", boundRecording},
                {"at", QJsonObject{{"utc", first * 1000}, {"precision", "second"}, {"anchor", "start"}}}})
        }, [&](auto result) { imported = std::move(result); });
        return sent && QTest::qWaitFor([&] { return imported.has_value(); }, 10000) && imported->has_value();
    }));

    const RadioStorePaths workerPaths{stores.library(false), stores.features(false), {}, true,
        std::make_shared<const domain::HistoryPath>(*pair)};
    {
        const RadioWorkerStores worker(workerPaths);
        QVERIFY2(worker.isOpen(), qPrintable(worker.error()));
        const auto sources = worker.sources();
        const auto keys = sources.resolvedSongKeys();
        const auto track = sources.trackForPath(extra);
        QVERIFY(track.localCatalogue);
        QCOMPARE(track.localCatalogue->slot, boundSlot);
        QCOMPARE(track.localCatalogue->recording, boundRecording);
        QVERIFY(track.localCatalogue->observedRecording != boundRecording);
        QCOMPARE(track.localCatalogue->canonicalRecording, boundRecording);
        QCOMPARE(keys.value(extra), keys.value(closer));
        QCOMPARE(sources.affinities(keys).value(closer).listenCount, 1);
        const auto pool = sources.fallbackPool(500, {}, {}, keys);
        const auto candidate = std::ranges::find(pool, extra, &TrackScorer::Candidate::path);
        QVERIFY(candidate != pool.end());
        const TrackScorer::Affinity oldPlay{.lastPlayedAtSecs = first};
        [&] { QCOMPARE(candidate->effectiveRating0To100, 78); }();
        [&] { QVERIFY(RadioMix::isRediscoveryCandidate(*candidate, oldPlay, first + 200 * 86400, 180)); }();
    }

    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(radioQuery(desktop, [seed](AppCore &core) { return core.startRadio(seed); }));
    QVERIFY(QTest::qWaitFor([&] {
        return radioQuery(desktop, [](AppCore &core) { return core.player()->radioActive(); });
    }, 10000));
    QVERIFY((radioQuery(desktop, [](AppCore &core) {
        const auto queue = core.player()->queue();
        return queue.size() > 1 && std::ranges::all_of(queue, [](const Track &track) {
            return track.localFile && track.localCatalogue;
        });
    })));
    QCOMPARE(radioQuery(desktop, [](AppCore &core) {
        return core.startTasteRadio(u"Fixture"_s);
    }), AppCore::TasteRadioStart::Started);
    QVERIFY(QTest::qWaitFor([&] {
        return radioQuery(desktop, [](AppCore &core) { return core.activeTasteSeedName() == u"Fixture"_s; });
    }, 10000));
    QCOMPARE(radioQuery(desktop, [extra](AppCore &core) {
        return core.forgetTrackBehaviorForSong(extra, true);
    }), 2);
    QVERIFY(desktop.shutdown());

    const RadioWorkerStores worker(workerPaths);
    QVERIFY2(worker.isOpen(), qPrintable(worker.error()));
    const auto sources = worker.sources();
    QCOMPARE(sources.affinities(sources.resolvedSongKeys()).value(closer).listenCount, 0);
    QVERIFY(!QFileInfo::exists(stores.history(false).path()));
    QCOMPARE(legacyHistoryStatements.load(), 0);
    QCOMPARE(legacyRadioStatements.load(), legacyRadioShapeColumns.load());
}

void LocalFileExplorerTest::coreRadioRuntimePointLookups()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair && initializePair(stores.profile(), generation));

    constexpr int kArtists = 12;
    constexpr int kTracksPerArtist = 10;
    constexpr int kTotalTracks = kArtists * kTracksPerArtist;
    QStringList allPaths;
    allPaths.reserve(kTotalTracks);
    QString seedPath;
    for (int artist = 0; artist < kArtists; ++artist) {
        const auto artistStr = QStringLiteral("Runtime Artist %1").arg(artist).toStdString();
        const auto genreStr = (artist % 2 == 0) ? "Rock" : "Jazz";
        for (int number = 0; number < kTracksPerArtist; ++number) {
            const auto path = media.filePath(QStringLiteral("a%1-t%2.wav").arg(artist).arg(number));
            const auto title = QStringLiteral("Track %1-%2").arg(artist).arg(number).toStdString();
            QVERIFY(taggedAudio(path, nullptr, title.c_str()));
            TagLib::FileRef tagged(QFile::encodeName(path).constData(), false);
            QVERIFY(!tagged.isNull());
            auto properties = tagged.file()->properties();
            properties.replace("ARTIST", TagLib::String(artistStr));
            properties.replace("ALBUMARTIST", TagLib::String(artistStr));
            properties.replace("ALBUM", TagLib::String(QStringLiteral("Album %1").arg(artist).toStdString()));
            properties.replace("GENRE", TagLib::String(genreStr));
            QVERIFY(tagged.file()->setProperties(properties).isEmpty() && tagged.file()->save());
            if (artist == 0 && number == 0) seedPath = path;
            allPaths.push_back(path);
        }
    }
    QVERIFY(!seedPath.isEmpty());

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QVERIFY(awaitScan(desktop, media.path()));
        QVERIFY(desktop.shutdown());
    }

    // Point lookup parity with SelectedRadioLibrary::read.
    {
        Database config(u"point-lookup-parity"_s);
        QVERIFY(config.open(stores.library(false).path()));
        const auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core);
        const auto full = SelectedRadioLibrary::read(*core, config);
        QVERIFY(full);
        QCOMPARE(full->size(), kTotalTracks);
        const auto point = SelectedRadioLibrary::readFile(*core, config, seedPath);
        QVERIFY(point && point->has_value());
        const auto expected = full->value(seedPath);
        QCOMPARE((*point)->track.path, expected.track.path);
        QCOMPARE((*point)->track.albumArtistName, expected.track.albumArtistName);
        QCOMPARE((*point)->track.localFile->id, expected.track.localFile->id);
        QCOMPARE((*point)->track.localCatalogue->observedRecording, expected.track.localCatalogue->observedRecording);
        QCOMPARE((*point)->track.localCatalogue->recording, expected.track.localCatalogue->recording);
        QCOMPARE((*point)->foldedGenres, expected.foldedGenres);
        const auto missing = SelectedRadioLibrary::readFile(*core, config, media.filePath(u"missing.wav"_s));
        QVERIFY(missing && !missing->has_value());
    }

    sqlite3_auto_extension(instrument);
    const QScopeGuard tracing([] {
        radioRuntimeTrace.measure = false;
        sqlite3_cancel_auto_extension(instrument);
    });

    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QVERIFY(radioQuery(desktop, [](AppCore &core) {
        core.setRadioBatchSize(5);
        return true;
    }));

    // 1. Seeded start + completion + opening batch append: zero catalogue scans
    // on the runtime thread while the worker performs the full library read.
    radioRuntimeTrace.reset();
    radioRuntimeTrace.measure = true;
    QVERIFY(radioQuery(desktop, [seedPath](AppCore &core) { return core.startRadio(seedPath); }));
    QVERIFY(QTest::qWaitFor([&] {
        return radioQuery(desktop, [](AppCore &core) {
            return core.player()->radioActive() && !core.radioLoading() && core.player()->queue().size() == 5;
        });
    }, 10000));
    radioRuntimeTrace.measure = false;
    QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
    QVERIFY2(radioRuntimeTrace.runtimeFileRows.load() <= 16,
             qPrintable(QStringLiteral("seeded runtimeFileRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeFileRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.runtimeSourceGroupRows.load() <= 16,
             qPrintable(QStringLiteral("seeded runtimeSourceGroupRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeSourceGroupRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.runtimeDataRows.load() < kTotalTracks,
             qPrintable(QStringLiteral("runtimeDataRows=%1 totalTracks=%2 queries=%3")
                            .arg(radioRuntimeTrace.runtimeDataRows.load())
                            .arg(kTotalTracks)
                            .arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.workerCoreRows.load() >= kTotalTracks,
             qPrintable(QStringLiteral("workerCoreRows=%1").arg(radioRuntimeTrace.workerCoreRows.load())));

    // 2. Artist radio start (found): zero catalogue scans on the runtime thread.
    radioRuntimeTrace.reset();
    radioRuntimeTrace.measure = true;
    auto artistOutcome = std::make_shared<std::atomic<int>>(-1);
    QVERIFY(radioQuery(desktop, [artistOutcome](AppCore &core) {
        AppCore::RadioStartHooks hooks;
        hooks.finished = [artistOutcome](AppCore::RadioStartOutcome outcome) {
            artistOutcome->store(static_cast<int>(outcome));
        };
        return core.startArtistRadio(u"Runtime Artist 3"_s, std::move(hooks));
    }));
    QVERIFY(QTest::qWaitFor([&] {
        return artistOutcome->load() >= 0 && radioQuery(desktop, [](AppCore &core) {
            return !core.radioLoading() && core.player()->queue().size() >= 1;
        });
    }, 10000));
    radioRuntimeTrace.measure = false;
    QCOMPARE(artistOutcome->load(), static_cast<int>(AppCore::RadioStartOutcome::Started));
    QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
    QVERIFY2(radioRuntimeTrace.runtimeFileRows.load() <= 16,
             qPrintable(QStringLiteral("artist runtimeFileRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeFileRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.runtimeSourceGroupRows.load() <= 16,
             qPrintable(QStringLiteral("artist runtimeSourceGroupRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeSourceGroupRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.runtimeDataRows.load() < kTotalTracks,
             qPrintable(QStringLiteral("artist runtimeDataRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeDataRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.workerCoreRows.load() >= kTotalTracks,
             qPrintable(QStringLiteral("artist workerCoreRows=%1").arg(radioRuntimeTrace.workerCoreRows.load())));
    QCOMPARE(radioQuery(desktop, [](AppCore &core) {
        return core.player()->queue().first().albumArtistName;
    }), u"Runtime Artist 3"_s);

    // 3. Artist radio start (unknown artist): deferred to worker without a
    // runtime-thread catalogue scan and finishes Unavailable cleanly.
    radioRuntimeTrace.reset();
    radioRuntimeTrace.measure = true;
    auto missingOutcome = std::make_shared<std::atomic<int>>(-1);
    QVERIFY(radioQuery(desktop, [missingOutcome](AppCore &core) {
        AppCore::RadioStartHooks hooks;
        hooks.finished = [missingOutcome](AppCore::RadioStartOutcome outcome) {
            missingOutcome->store(static_cast<int>(outcome));
        };
        return core.startArtistRadio(u"Unknown Runtime Artist"_s, std::move(hooks));
    }));
    QVERIFY(QTest::qWaitFor([&] { return missingOutcome->load() >= 0; }, 10000));
    radioRuntimeTrace.measure = false;
    QCOMPARE(missingOutcome->load(), static_cast<int>(AppCore::RadioStartOutcome::Unavailable));
    QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
    QCOMPARE(radioRuntimeTrace.runtimeFileRows.load(), 0);
    QCOMPARE(radioRuntimeTrace.runtimeSourceGroupRows.load(), 0);
    QVERIFY2(radioRuntimeTrace.runtimeDataRows.load() < 20,
             qPrintable(QStringLiteral("missing artist runtimeDataRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeDataRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.workerCoreRows.load() >= kTotalTracks,
             qPrintable(QStringLiteral("missing artist workerCoreRows=%1").arg(radioRuntimeTrace.workerCoreRows.load())));

    // 4. JIT pick proposal + commit (batchSize == 1): stays point-lookup on the
    // runtime thread without materializing the catalogue.
    QVERIFY(radioQuery(desktop, [](AppCore &core) {
        core.stopRadio();
        core.setRadioBatchSize(1);
        return true;
    }));
    radioRuntimeTrace.reset();
    radioRuntimeTrace.measure = true;
    QVERIFY(radioQuery(desktop, [seedPath](AppCore &core) { return core.startRadio(seedPath); }));
    QVERIFY(QTest::qWaitFor([&] {
        return radioQuery(desktop, [](AppCore &core) {
            return core.player()->radioActive() && !core.radioLoading();
        });
    }, 10000));
    QVERIFY(radioQuery(desktop, [](AppCore &core) {
        core.player()->next();
        return core.player()->queue().size() == 2;
    }));
    radioRuntimeTrace.measure = false;
    QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
    QVERIFY2(radioRuntimeTrace.runtimeFileRows.load() <= 16,
             qPrintable(QStringLiteral("jit runtimeFileRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeFileRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.runtimeSourceGroupRows.load() <= 16,
             qPrintable(QStringLiteral("jit runtimeSourceGroupRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeSourceGroupRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.runtimeDataRows.load() < kTotalTracks,
             qPrintable(QStringLiteral("jit runtimeDataRows=%1 queries=%2")
                            .arg(radioRuntimeTrace.runtimeDataRows.load()).arg(radioRuntimeTrace.summary())));
    QVERIFY2(radioRuntimeTrace.workerCoreRows.load() >= kTotalTracks,
             qPrintable(QStringLiteral("jit workerCoreRows=%1").arg(radioRuntimeTrace.workerCoreRows.load())));

    // 5. Worker store failure in selected mode must fail closed without falling
    // back to a runtime-thread full catalogue scan.
    {
        // Prime the library settings mirror so it holds an open descriptor to
        // the real library.sqlite inode before we temporarily hide the path.
        auto mirrorPrimed = std::make_shared<std::atomic<bool>>(false);
        QVERIFY(radioQuery(desktop, [mirrorPrimed](AppCore &core) {
            core.database()->setSetting(u"test.radio.worker_fail_prime"_s, u"1"_s);
            core.database()->settingsMirror()->flush(&core, [mirrorPrimed](bool) {
                mirrorPrimed->store(true);
            });
            return true;
        }));
        QVERIFY(QTest::qWaitFor([&] { return mirrorPrimed->load(); }, 10000));

        const QString libraryPath = stores.library(false).path();
        const QString hiddenLibraryPath = libraryPath + u".hidden"_s;
        QVERIFY(QFile::rename(libraryPath, hiddenLibraryPath));
        const QScopeGuard restoreLibrary([&] {
            if (QFileInfo::exists(hiddenLibraryPath)) {
                if (QFileInfo::exists(libraryPath)) {
                    QFile::remove(libraryPath);
                }
                QFile::rename(hiddenLibraryPath, libraryPath);
            }
        });

        // 5a. Artist radio start fails cleanly with zero runtime catalogue scans.
        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        auto failedArtistOutcome = std::make_shared<std::atomic<int>>(-1);
        QVERIFY(radioQuery(desktop, [failedArtistOutcome](AppCore &core) {
            core.stopRadio();
            AppCore::RadioStartHooks hooks;
            hooks.finished = [failedArtistOutcome](AppCore::RadioStartOutcome outcome) {
                failedArtistOutcome->store(static_cast<int>(outcome));
            };
            return core.startArtistRadio(u"Runtime Artist 3"_s, std::move(hooks));
        }));
        QVERIFY(QTest::qWaitFor([&] {
            return failedArtistOutcome->load() >= 0 && radioQuery(desktop, [](AppCore &core) {
                return !core.radioLoading();
            });
        }, 10000));
        radioRuntimeTrace.measure = false;
        QCOMPARE(failedArtistOutcome->load(), static_cast<int>(AppCore::RadioStartOutcome::Unavailable));
        QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
        QCOMPARE(radioRuntimeTrace.runtimeFileRows.load(), 0);

        // 5b. Seeded radio start stops radio cleanly when worker stores fail.
        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        QVERIFY(radioQuery(desktop, [seedPath](AppCore &core) { return core.startRadio(seedPath); }));
        QVERIFY(QTest::qWaitFor([&] {
            return radioQuery(desktop, [](AppCore &core) {
                return !core.radioLoading() && !core.player()->radioActive();
            });
        }, 10000));
        radioRuntimeTrace.measure = false;
        QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);

        // 5c. Radio shuffle preparation fails closed with zero runtime scans.
        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        QVERIFY(radioQuery(desktop, [](AppCore &core) {
            core.player()->setShuffleMode(ShuffleMode::Radio);
            return true;
        }));
        QVERIFY(QTest::qWaitFor([&] {
            return radioQuery(desktop, [](AppCore &core) { return !core.radioLoading(); });
        }, 10000));
        radioRuntimeTrace.measure = false;
        QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
        QVERIFY(radioQuery(desktop, [](AppCore &core) {
            core.player()->setShuffleMode(ShuffleMode::Off);
            return true;
        }));
    }

    QVERIFY(desktop.shutdown());

    // 6. Bridge path lookup uses ops_file_locator_path (O(log N)) instead of
    // scanning all unplaced file entities on the runtime thread.
    const QString bridgedHitPath = media.filePath(u"bridged/track-300.flac"_s);
    const QString bridgedMissPath = media.filePath(u"bridged/track-missing.flac"_s);
    {
        constexpr int kBridgedFiles = 600;
        const auto encode = [](const QJsonObject &body) {
            return md::buildTwinRecord((QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n').toStdString());
        };
        QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
            const auto core = domain::CoreStore::open(pair->corePath());
            if (!core) return false;
            const auto installation = core->installation();
            if (!installation) return false;
            domain::AdmitCatalogue batch;
            batch.origin = installation->writerOrigin;
            for (int i = 0; i < kBridgedFiles; ++i) {
                const QString path = media.filePath(QStringLiteral("bridged/track-%1.flac").arg(i));
                const QString fileId = mintId("file");
                const QString locator = QString::fromUtf8(QUrl::fromLocalFile(path).toEncoded());
                batch.records.push_back({md::RecordKind::File, encode({{"id", fileId}, {"locator", locator}})});
                if (i == 300) {
                    const QString recId = mintId("recording");
                    batch.records.push_back({md::RecordKind::Recording, encode({{"id", recId}, {"title", "Bridged Hit"}})});
                    batch.records.push_back({md::RecordKind::Link, encode({
                        {"id", mintId("link")}, {"from", fileId}, {"to", recId},
                        {"relation", "file-of"}, {"state", "accepted"}, {"supersedes", QJsonArray{}},
                        {"origin", QString::fromStdString(installation->writerOrigin)}, {"at", 1704067200000LL}})});
                    batch.records.push_back({md::RecordKind::Evidence, encode({
                        {"id", mintId("evidence")}, {"subject", recId},
                        {"kind", "org.muzaiten.library-row/1"}, {"class", "private"},
                        {"at", 1704067200000LL}, {"method", "bridge"}, {"attribution", QJsonObject{}},
                        {"value", QJsonObject{
                            {"table", "library.tracks"},
                            {"columns", QJsonObject{
                                {"path", path},
                                {"title", "Bridged Hit"},
                                {"artist_name", "Bridged Artist"},
                                {"album_artist_name", "Bridged Artist"},
                                {"album_title", "Bridged Album"},
                                {"duration_ms", 180000},
                                {"missing", 0},
                                {"metadata_scanned", 1},
                                {"scan_error", ""},
                            }}}}})});
                }
            }
            return submitRadioFixture<domain::CoreCommandOutcome>(owner, radioFixtureCommand(std::move(batch)));
        }));

        // Verify EXPLAIN QUERY PLAN seeks via ops_file_locator_path.
        const QString coreFile = QDir(stores.profile().data).filePath(
            u"generations/%1/core.sqlite"_s.arg(QString::fromStdString(generation.text())));
        sqlite3 *planDb = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &planDb, SQLITE_OPEN_READONLY, nullptr),
                 SQLITE_OK);
        const QScopeGuard closePlanDb([&] { sqlite3_close(planDb); });
        sqlite3_stmt *planStmt = nullptr;
        const char *explainSql =
            "EXPLAIN QUERY PLAN "
            "SELECT i.public_id FROM ops_file_locator l "
            "JOIN identity i ON i.rid=l.file_rid "
            "WHERE l.native_path=?1 "
            "AND NOT EXISTS (SELECT 1 FROM ops_file_placement p WHERE p.file_rid=l.file_rid)";
        QCOMPARE(sqlite3_prepare_v2(planDb, explainSql, -1, &planStmt, nullptr), SQLITE_OK);
        const QScopeGuard finalizePlan([&] { sqlite3_finalize(planStmt); });
        QStringList planLines;
        while (sqlite3_step(planStmt) == SQLITE_ROW) {
            const auto *detail = reinterpret_cast<const char *>(sqlite3_column_text(planStmt, 3));
            if (detail != nullptr) planLines.push_back(QString::fromUtf8(detail));
        }
        const QString planText = planLines.join(u"\n"_s);
        QVERIFY2(planText.contains(u"ops_file_locator_path"_s), qPrintable(planText));
        QVERIFY2(!planText.contains(u"SCAN "_s), qPrintable(planText));

        NavigationFixture bridgedFixture(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(bridgedFixture.start({}, 10000, &generation), qPrintable(bridgedFixture.startupError()));
        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        const QString hitTitle = radioQuery(bridgedFixture, [bridgedHitPath, pair](AppCore &core) {
            const auto store = domain::CoreStore::open(pair->corePath());
            if (!store) return QString{};
            const auto found = SelectedRadioLibrary::readFile(*store, *core.database(), bridgedHitPath);
            return (found && found->has_value()) ? (*found)->track.title : QString{};
        });
        radioRuntimeTrace.measure = false;
        QCOMPARE(hitTitle, u"Bridged Hit"_s);
        QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
        QVERIFY2(radioRuntimeTrace.runtimeDataRows.load() <= 32,
                 qPrintable(QStringLiteral("bridged hit rows=%1 queries=%2")
                                .arg(radioRuntimeTrace.runtimeDataRows.load()).arg(radioRuntimeTrace.summary())));

        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        const bool missEmpty = radioQuery(bridgedFixture, [bridgedMissPath, pair](AppCore &core) {
            const auto store = domain::CoreStore::open(pair->corePath());
            if (!store) return false;
            const auto found = SelectedRadioLibrary::readFile(*store, *core.database(), bridgedMissPath);
            return found && !found->has_value();
        });
        radioRuntimeTrace.measure = false;
        QVERIFY(missEmpty);
        QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
        QVERIFY2(radioRuntimeTrace.runtimeDataRows.load() <= 16,
                 qPrintable(QStringLiteral("bridged miss rows=%1 queries=%2")
                                .arg(radioRuntimeTrace.runtimeDataRows.load()).arg(radioRuntimeTrace.summary())));
        QVERIFY(bridgedFixture.shutdown());
    }

    // 7. Point group lookup preserves qualified copies at renamed paths before
    // analysis refreshes (both with worker groupPeers and via content proof).
    {
        const QString origA = media.filePath(u"dup-orig-a.wav"_s);
        const QString origB = media.filePath(u"dup-orig-b.wav"_s);
        QVERIFY(taggedAudio(origA, nullptr, "Dup Track"));
        {
            TagLib::FileRef tagged(QFile::encodeName(origA).constData(), false);
            QVERIFY(!tagged.isNull());
            auto properties = tagged.file()->properties();
            properties.replace("ARTIST", TagLib::String("Dup Artist"));
            properties.replace("ALBUMARTIST", TagLib::String("Dup Artist"));
            properties.replace("ALBUM", TagLib::String("Dup Album"));
            properties.replace("GENRE", TagLib::String("Rock"));
            QVERIFY(tagged.file()->setProperties(properties).isEmpty() && tagged.file()->save());
        }
        QVERIFY(QFile::copy(origA, origB));

        const auto origWitnessA = AnalysisSource::observe(origA);
        const auto origWitnessB = AnalysisSource::observe(origB);
        QVERIFY(origWitnessA && origWitnessB);
        qint64 budget = AnalysisSource::maxFileBytes;
        const QString keyA = AnalysisSource::contentKey(origA, *origWitnessA, budget);
        const QString keyB = AnalysisSource::contentKey(origB, *origWitnessB, budget);
        QVERIFY(!keyA.isEmpty());
        QCOMPARE(keyA, keyB);

        const QString featuresFile = stores.features();
        sqlite3 *analysis = nullptr;
        QCOMPARE(sqlite3_open(QFile::encodeName(featuresFile).constData(), &analysis), SQLITE_OK);
        {
            const QScopeGuard closeAnalysis([&] { sqlite3_close(analysis); });
            const char *sql =
                "CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT);"
                "INSERT INTO meta VALUES('schema_version','5');"
                "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok');"
                "CREATE TABLE content_groups(id INTEGER PRIMARY KEY);"
                "INSERT INTO content_groups VALUES(77);"
                "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY,tempo_bpm REAL,loudness_lufs REAL,"
                "energy REAL,spectral_centroid_mean_hz REAL,version TEXT);"
                "CREATE TABLE file_features(path TEXT PRIMARY KEY,tempo_bpm REAL,loudness_lufs REAL,"
                "energy REAL,spectral_centroid_mean_hz REAL,version TEXT,extractor TEXT);"
                "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY,file_version TEXT NOT NULL,"
                "content_key TEXT,scalar_version TEXT);";
            QCOMPARE(sqlite3_exec(analysis, sql, nullptr, nullptr, nullptr), SQLITE_OK);
            sqlite3_stmt *insFile = nullptr;
            QCOMPARE(sqlite3_prepare_v2(analysis, "INSERT INTO files(path,content_group_id) VALUES(?1,77)",
                                        -1, &insFile, nullptr), SQLITE_OK);
            const QScopeGuard finFile([&] { sqlite3_finalize(insFile); });
            sqlite3_stmt *insSrc = nullptr;
            QCOMPARE(sqlite3_prepare_v2(analysis, "INSERT INTO analysis_file_sources VALUES(?1,?2,?3,NULL)",
                                        -1, &insSrc, nullptr), SQLITE_OK);
            const QScopeGuard finSrc([&] { sqlite3_finalize(insSrc); });
            for (const auto &[path, witness, key] : {
                     std::tuple{origA, *origWitnessA, keyA},
                     std::tuple{origB, *origWitnessB, keyB}}) {
                const QByteArray encoded = QFile::encodeName(path);
                const QByteArray version = AnalysisSource::version(witness).toUtf8();
                const QByteArray keyUtf8 = key.toUtf8();
                sqlite3_bind_text(insFile, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
                QCOMPARE(sqlite3_step(insFile), SQLITE_DONE);
                sqlite3_reset(insFile);
                sqlite3_bind_text(insSrc, 1, encoded.constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(insSrc, 2, version.constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(insSrc, 3, keyUtf8.constData(), -1, SQLITE_TRANSIENT);
                QCOMPARE(sqlite3_step(insSrc), SQLITE_DONE);
                sqlite3_reset(insSrc);
            }
        }

        // Rename both copies on disk and rescan without refreshing features.sqlite.
        const QString movedA = media.filePath(u"dup-moved-a.wav"_s);
        const QString movedB = media.filePath(u"dup-moved-b.wav"_s);
        QVERIFY(QFile::rename(origA, movedA));
        QVERIFY(QFile::rename(origB, movedB));
        {
            NavigationFixture scanFixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(scanFixture.start({}, 10000, &generation), qPrintable(scanFixture.startupError()));
            QVERIFY(awaitScan(scanFixture, media.path()));
            QVERIFY(scanFixture.shutdown());
        }

        // Pin movedB in Core so the best-copy choice must discover movedB when asked for movedA.
        std::string movedBFileId;
        {
            const auto core = domain::CoreStore::open(pair->corePath());
            QVERIFY(core);
            Database config(u"dup-pin-lookup"_s);
            QVERIFY(config.open(stores.library(false).path()));
            const auto entryB = SelectedRadioLibrary::readFile(*core, config, movedB);
            QVERIFY(entryB && entryB->has_value() && (*entryB)->track.localFile);
            movedBFileId = (*entryB)->track.localFile->id.toStdString();
        }
        QVERIFY(!movedBFileId.empty());
        QVERIFY(seedRadioFixture(*pair, [&](auto &owner) {
            return submitRadioFixture<domain::CoreCommandOutcome>(
                owner, radioFixtureCommand(domain::EditRadioAnnotations{
                    domain::RadioAnnotation::ContentPin, 1, {{movedBFileId, true}}}));
        }));

        const RadioStorePaths workerPaths{stores.library(false), featuresFile, {}, true,
            std::make_shared<const domain::HistoryPath>(*pair)};
        const RadioWorkerStores worker(workerPaths);
        QVERIFY2(worker.isOpen(), qPrintable(worker.error()));
        const auto workerPeers = std::make_shared<const QHash<qint64, QStringList>>(
            worker.sources().selectedGroupPeers());
        QCOMPARE(workerPeers->value(77), QStringList({movedA, movedB}));

        // Runtime point-lookup RadioSources (without loading full files map)
        // resolves movedA to pinned movedB using worker groupPeers.
        {
            Database config(u"dup-point-resolve"_s);
            QVERIFY(config.open(stores.library(false).path()));
            FeatureStore features(featuresFile);
            QVERIFY(features.isOpen());
            const RadioSources pointWithPeers(
                &config, &features, std::make_shared<const domain::HistoryPath>(*pair), workerPeers);
            QCOMPARE(pointWithPeers.resolvePick(movedA, {}).path, movedB);
        }
    }

    // 8. Selected artist restore checks continued presence of the artist rather
    // than discarding a live artist when one representative path disappears, and
    // clears the session when the artist is gone even if the old path stays.
    {
        QString savedArtist5;
        QString artist5RepPath;
        {
            NavigationFixture artistFixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(artistFixture.start({}, 10000, &generation), qPrintable(artistFixture.startupError()));
            auto outcome = std::make_shared<std::atomic<int>>(-1);
            QVERIFY(radioQuery(artistFixture, [outcome](AppCore &core) {
                AppCore::RadioStartHooks hooks;
                hooks.finished = [outcome](AppCore::RadioStartOutcome value) {
                    outcome->store(static_cast<int>(value));
                };
                return core.startArtistRadio(u"Runtime Artist 5"_s, std::move(hooks));
            }));
            QVERIFY(QTest::qWaitFor([&] {
                return outcome->load() >= 0 && radioQuery(artistFixture, [](AppCore &core) {
                    return !core.radioLoading() && core.player()->radioActive() && !core.player()->queue().isEmpty();
                });
            }, 10000));
            QCOMPARE(outcome->load(), static_cast<int>(AppCore::RadioStartOutcome::Started));
            artist5RepPath = radioQuery(artistFixture, [](AppCore &core) {
                core.saveWindowState();
                return core.player()->queue().first().path;
            });
            savedArtist5 = radioQuery(artistFixture, [](AppCore &core) {
                return core.settings()->setting(u"radio.session.state"_s);
            });
            QVERIFY(artistFixture.shutdown());
        }
        QVERIFY(!artist5RepPath.isEmpty());
        QVERIFY(!savedArtist5.isEmpty());

        // 8a. Delete the representative track while 9 tracks of Runtime Artist 5 remain.
        QVERIFY(QFile::remove(artist5RepPath));
        {
            NavigationFixture rescanFixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(rescanFixture.start({}, 10000, &generation), qPrintable(rescanFixture.startupError()));
            QVERIFY(radioQuery(rescanFixture, [](AppCore &core) {
                core.stopRadio();
                return true;
            }));
            QVERIFY(awaitScan(rescanFixture, media.path()));
            QVERIFY(radioQuery(rescanFixture, [savedArtist5](AppCore &core) {
                core.settings()->setSetting(u"radio.session.state"_s, savedArtist5);
                return true;
            }));
            QVERIFY(rescanFixture.shutdown());
        }

        // Verify worker restore collects multiple artist witness paths.
        {
            const RadioStorePaths workerPaths{stores.library(false), stores.features(), {}, false,
                std::make_shared<const domain::HistoryPath>(*pair)};
            const RadioWorkerStores worker(workerPaths);
            QVERIFY2(worker.isOpen(), qPrintable(worker.error()));
            RestoredRadioRequest req;
            req.state = QJsonDocument::fromJson(savedArtist5.toUtf8()).object();
            req.kind = u"artist"_s;
            req.anchorMode = u"pinned"_s;
            req.exploration = 50;
            req.nowSecs = QDateTime::currentSecsSinceEpoch();
            const RestoredRadio restored = prepareRestoredRadio(worker.sources(), req);
            QVERIFY(restored.session != nullptr);
            QVERIFY(restored.artistWitnessPaths.size() >= 2);
            QVERIFY(!restored.artistWitnessPaths.contains(artist5RepPath));
        }

        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        {
            NavigationFixture restoredFixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(restoredFixture.start({}, 10000, &generation), qPrintable(restoredFixture.startupError()));
            QVERIFY(QTest::qWaitFor([&] {
                return radioQuery(restoredFixture, [](AppCore &core) {
                    return !core.radioLoading() && core.player()->radioActive();
                });
            }, 10000));
            radioRuntimeTrace.measure = false;
            QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
            QVERIFY(restoredFixture.shutdown());
        }

        // 8b. Retag every track of Runtime Artist 6 so the paths still exist
        // in Core, yet the artist itself is no longer present: restore clears.
        QString savedArtist6;
        {
            NavigationFixture artist6Fixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(artist6Fixture.start({}, 10000, &generation), qPrintable(artist6Fixture.startupError()));
            auto outcome = std::make_shared<std::atomic<int>>(-1);
            QVERIFY(radioQuery(artist6Fixture, [outcome](AppCore &core) {
                core.stopRadio();
                AppCore::RadioStartHooks hooks;
                hooks.finished = [outcome](AppCore::RadioStartOutcome value) {
                    outcome->store(static_cast<int>(value));
                };
                return core.startArtistRadio(u"Runtime Artist 6"_s, std::move(hooks));
            }));
            QVERIFY(QTest::qWaitFor([&] {
                return outcome->load() >= 0 && radioQuery(artist6Fixture, [](AppCore &core) {
                    return !core.radioLoading() && core.player()->radioActive();
                });
            }, 10000));
            QCOMPARE(outcome->load(), static_cast<int>(AppCore::RadioStartOutcome::Started));
            savedArtist6 = radioQuery(artist6Fixture, [](AppCore &core) {
                core.saveWindowState();
                return core.settings()->setting(u"radio.session.state"_s);
            });
            QVERIFY(artist6Fixture.shutdown());
        }
        QVERIFY(!savedArtist6.isEmpty());

        for (int number = 0; number < kTracksPerArtist; ++number) {
            const QString path = media.filePath(QStringLiteral("a6-t%1.wav").arg(number));
            TagLib::FileRef tagged(QFile::encodeName(path).constData(), false);
            QVERIFY(!tagged.isNull());
            auto properties = tagged.file()->properties();
            properties.replace("ARTIST", TagLib::String("Retagged Artist 6"));
            properties.replace("ALBUMARTIST", TagLib::String("Retagged Artist 6"));
            QVERIFY(tagged.file()->setProperties(properties).isEmpty() && tagged.file()->save());
        }
        {
            NavigationFixture rescan6Fixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(rescan6Fixture.start({}, 10000, &generation), qPrintable(rescan6Fixture.startupError()));
            QVERIFY(radioQuery(rescan6Fixture, [](AppCore &core) {
                core.stopRadio();
                return true;
            }));
            QVERIFY(awaitScan(rescan6Fixture, media.path()));
            QVERIFY(radioQuery(rescan6Fixture, [savedArtist6](AppCore &core) {
                core.settings()->setSetting(u"radio.session.state"_s, savedArtist6);
                return true;
            }));
            QVERIFY(rescan6Fixture.shutdown());
        }

        radioRuntimeTrace.reset();
        radioRuntimeTrace.measure = true;
        {
            NavigationFixture clearedFixture(factory, RuntimeHost::Mode::Threaded);
            QVERIFY2(clearedFixture.start({}, 10000, &generation), qPrintable(clearedFixture.startupError()));
            QVERIFY(QTest::qWaitFor([&] {
                return radioQuery(clearedFixture, [](AppCore &core) {
                    return !core.radioLoading() && core.settings()->setting(u"radio.session.state"_s).isEmpty();
                });
            }, 10000));
            radioRuntimeTrace.measure = false;
            QCOMPARE(radioRuntimeTrace.runtimeCatalogueScans.load(), 0);
            QVERIFY(!radioQuery(clearedFixture, [](AppCore &core) { return core.player()->radioActive(); }));
            QVERIFY(clearedFixture.shutdown());
        }
    }
}

void LocalFileExplorerTest::coreHistoryParity()
{
    QFile reference(qEnvironmentVariable("MUZAITEN_PARITY_FIXTURE"));
    QVERIFY(reference.open(QIODevice::ReadOnly));
    const auto expected = QJsonDocument::fromJson(reference.readAll()).object().value(u"history"_s).toObject();
    QTemporaryDir state;
    QVERIFY(state.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto history = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(history && initializePair(stores.profile(), generation));

    legacyHistoryFile = QFile::encodeName(stores.history(false).path());
    legacyHistoryStatements = 0;
    sqlite3_auto_extension(instrument);
    const QScopeGuard tracing([] { sqlite3_cancel_auto_extension(instrument); legacyHistoryFile.clear(); });
    Track track;
    track.path = state.filePath(u"chorus.wav"_s);
    track.title = u"Chorus"_s;
    track.artistName = u"Fixture artist"_s;
    track.durationMs = 2000;
    constexpr qint64 first = 1704067200, second = 1704153600;
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QVERIFY(desktop.client()->environment().historyPath.isEmpty());
        desktop.client()->post([track](AppCore &core) {
            for (const auto start : {first, second}) {
                core.listenTracker()->listenReached(track, start);
                ListenHistoryStore::PlayEvent event;
                event.track = track;
                event.startedAtSecs = start;
                event.endedAtSecs = start + 2;
                event.playedMs = event.durationMs = 2000;
                event.completion = 1;
                event.outcome = u"completed"_s;
                event.sessionId = u"fixture-session"_s;
                core.playEventRecorder()->playEventReady(event);
            }
        });
        QVERIFY(desktop.drain());
        QVERIFY(desktop.shutdown());
    }
    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    QObject context;
    std::optional<Async::Result<std::pair<int, QList<ListenHistoryStore::HistoryRow>>>> rows;
    desktop.reader()->read(&context, 1, [](LibraryReader::Stores &reader) {
        return std::pair{reader.totalListens(), reader.historyRows(20)};
    }, [&](auto result) { rows = std::move(result); });
    QTRY_VERIFY(rows.has_value());
    QVERIFY2(rows->ok(), qPrintable(rows->error.message));
    QJsonArray listens, plays;
    const auto label = [](qint64 start) { return start == first ? u"first"_s : u"second"_s; };
    for (const auto &row : rows->value->second) {
        QVERIFY(row.listenId.startsWith(u"listen_"_s));
        listens.append(QJsonObject{{"occurrence", label(row.listenedAtSecs)}, {"path", QFileInfo(row.track.path).fileName()},
            {"listened_at", row.listenedAtSecs}, {"owed_destinations", row.owedCount()}});
    }
    {
        const auto snapshot = domain::HistoryStore::open(*history);
        QVERIFY(snapshot);
        const auto events = snapshot->recentRuntimeRecords("play-event/1", 20);
        QVERIFY(events);
        for (const auto &event : *events) {
            const auto fields = QJsonDocument::fromJson(event.body).object();
            const auto start = fields.value("started_at").toInteger();
            const auto path = fields.value("track").toObject().value("path").toString();
            plays.append(QJsonObject{{"occurrence", label(start)}, {"path", QFileInfo(path).fileName()}, {"started_at", start},
                {"ended_at", fields.value("ended_at")}, {"played_ms", fields.value("played_ms")},
                {"outcome", fields.value("outcome")}, {"session", fields.value("session_id")}});
        }
    }
    QCOMPARE((QJsonObject{{"listen_count", rows->value->first}, {"listens", listens}, {"play_count", plays.size()},
        {"plays", plays}}), expected);

    std::optional<Async::Result<bool>> refused;
    desktop.writer()->write(&context, 0, LibraryWriter::Store::History,
        [](LibraryWriter::Stores &, QString &) { return true; }, [&](auto result) { refused = std::move(result); });
    QTRY_VERIFY(refused);
    QVERIFY(!refused->ok());
    QCOMPARE(refused->error.message, u"Legacy history store is unavailable"_s);
    // Exercise a real legacy statement for the trace's detection control.
    QVERIFY(desktop.shutdown());
    QCOMPARE(legacyHistoryStatements.load(), 0);
    QVERIFY(!QFileInfo::exists(stores.history(false).path()));
    QVERIFY(QDir().mkpath(QFileInfo(stores.history(false).path()).absolutePath()));
    sqlite3 *probe = nullptr;
    QCOMPARE(sqlite3_open(legacyHistoryFile.constData(), &probe), SQLITE_OK);
    QCOMPARE(sqlite3_exec(probe, "SELECT 1", nullptr, nullptr, nullptr), SQLITE_OK);
    QCOMPARE(sqlite3_close(probe), SQLITE_OK);
    QCOMPARE(legacyHistoryStatements.load(), 1);
}

void LocalFileExplorerTest::coreHistoryDesktop()
{
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto history = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(history && initializePair(stores.profile(), generation));

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    const auto endpoint = u"http://127.0.0.1:%1"_s.arg(server.serverPort());
    QList<QByteArray> listenRequests, lastFmRequests;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto *socket = server.nextPendingConnection();
        auto input = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket, input] {
            input->append(socket->readAll());
            const auto split = input->indexOf("\r\n\r\n");
            if (split < 0) return;
            const auto header = input->left(split).toLower();
            const auto lengthAt = header.indexOf("content-length:");
            const auto length = lengthAt < 0 ? 0
                : header.mid(lengthAt + 15).split('\n').front().trimmed().toInt();
            if (input->size() < split + 4 + length) return;
            const auto body = input->mid(split + 4, length);
            QByteArray answer = R"({"status":"ok"})";
            if (header.startsWith("post /lastfm")) {
                if (body.contains("method=track.scrobble")) lastFmRequests.append(body);
                answer = R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"/></lfm>)";
            } else if (header.startsWith("post ") && body.contains("\"import\"")) {
                listenRequests.append(header);
            } else if (header.startsWith("get /lastfm")) {
                answer = R"({"toptracks":{"@attr":{"page":"1","totalPages":"1"},"track":[{"name":"Remote track","artist":{"name":"Remote artist"},"playcount":"7"}]}})";
            } else if (header.startsWith("get /1/validate-token")) {
                answer = R"({"valid":true,"user_name":"fixture-account"})";
            } else if (header.contains("/listen-count ")) {
                answer = R"({"payload":{"count":2}})";
            } else if (header.contains("/listens?") && !header.contains("max_ts=")) {
                answer = R"({"payload":{"listens":[
                    {"listen_id":"alpha","listened_at":1700000000,"track_metadata":{"artist_name":"Remote artist","track_name":"Remote track"}},
                    {"listen_id":"beta","listened_at":1700000000,"track_metadata":{"artist_name":"Remote artist","track_name":"Remote track"}}
                ]}})";
            } else if (header.contains("/listens")) {
                answer = R"({"payload":{"listens":[]}})";
            }
            socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(answer.size()) + "\r\n\r\n" + answer);
            socket->disconnectFromHost();
        });
    });

    auto config = ScrobbleDestinationConfig::defaults();
    config.setEnabled(ScrobbleDestinationConfig::lastFmId(), true);
    const auto url = endpoint + u"/1"_s;
    const auto disconnected = config.addCustom(u"Disconnected"_s, url, true);
    const auto protectedId = config.addCustom(u"Protected"_s, url, false);
    const auto memory = config.addCustom(u"Memory"_s, url, true);
    const auto enabledLater = config.addCustom(u"Later"_s, url, false);
    Track track;
    track.path = media.filePath(u"track.wav"_s);
    QVERIFY(taggedAudio(track.path, nullptr, "Fixture track"));
    track.title = u"Fixture track"_s;
    track.artistName = u"Fixture artist"_s;
    track.durationMs = 120000;
    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    ScrobbleDeliveryPath deliveryPath;
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QObject::connect(desktop.client(), &CoreClient::notice, desktop.client(),
            [](const QString &message, int) { qInfo().noquote() << message; });
        deliveryPath = desktop.client()->environment().scrobbleDelivery;
        QCOMPARE(deliveryPath.file.path(), QDir(stores.profile().state).filePath(u"scrobble-delivery.sqlite"_s));
        constexpr auto shared = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup |
            QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
        QVERIFY(!(QFileInfo(deliveryPath.file.path()).permissions() & shared));
        QVERIFY(!(QFileInfo(stores.profile().state).permissions() & shared));
        desktop.client()->post([root = media.path()](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, media.path()));
        {
            const auto core = domain::CoreStore::open(history->corePath());
            QVERIFY(core);
            const auto selected = core->ratingSelection(QFile::encodeName(track.path).toStdString());
            QVERIFY(selected && *selected && !(**selected).file.empty());
            track.localFile.emplace().id = QString::fromStdString((**selected).file);
        }
        auto setup = std::make_shared<std::atomic<bool>>(false);
        desktop.client()->post([=](AppCore &core) {
            auto *lastFm = core.lastFmScrobbler();
            QMetaObject::invokeMethod(lastFm, [lastFm, endpoint] { lastFm->setApiEndpoint(QUrl(endpoint + u"/lastfm"_s)); });
            auto *backfill = core.m_scrobbleBackfill;
            QMetaObject::invokeMethod(backfill, [backfill, url, endpoint] { backfill->setEndpoints(url, endpoint + u"/lastfm"_s); });
            core.database()->setSetting(u"lastfm.apiKey"_s, u"fixture-api-key"_s);
            core.database()->setSetting(u"lastfm.sharedSecret"_s, u"fixture-secret"_s);
            core.database()->setSetting(ScrobbleSessions::legacyKey(ScrobbleDestinationConfig::listenBrainzId()), u"fixture-backfill"_s);
            core.setScrobbleDestinations(config);
            core.disconnectScrobbleCredential(disconnected, [&core, disconnected, memory, setup](auto result) {
                if (result != ScrobbleSessions::Result::Ok) return;
                core.database()->setSetting(ScrobbleSessions::legacyKey(disconnected), u"fixture-revoked"_s);
                core.storeScrobbleCredential(memory, ExtensionSecretBackend::SessionMemory,
                    ScrobbleSessions::secret(u"fixture-memory"_s), [setup](auto saved) {
                        *setup = saved == ScrobbleSessions::Result::Ok;
                    });
            });
        });
        QTRY_VERIFY(setup->load());
        auto lastFmReady = std::make_shared<std::atomic<bool>>(false);
        desktop.client()->post([lastFmReady](AppCore &core) {
            const auto id = ScrobbleDestinationConfig::lastFmId();
            core.m_scrobbleSessions->store(id, ExtensionSecretBackend::SessionMemory,
                ScrobbleSessions::secret(u"fixture-lastfm"_s), [&core, id, lastFmReady](auto result) {
                    if (result != ScrobbleSessions::Result::Ok) return;
                    core.retryScrobbleCredential(id);
                    *lastFmReady = true;
                }, {}, u"fixture-user"_s);
        });
        QTRY_VERIFY(lastFmReady->load());
        auto adopted = std::make_shared<std::atomic<bool>>(false);
        desktop.client()->post([protectedId, adopted](AppCore &core) {
            auto *host = core.extensionHost();
            auto adoptStarted = std::make_shared<bool>(false);
            auto conn = std::make_shared<QMetaObject::Connection>();
            *conn = QObject::connect(host, &ExtensionHost::secretVaultChanged, host,
                [&core, host, protectedId, adopted, adoptStarted, conn] {
                    if (!host->secretVaultState().unlocked || *adoptStarted || adopted->load()) return;
                    *adoptStarted = true;
                    QObject::disconnect(*conn);
                    core.database()->setSetting(ScrobbleSessions::legacyKey(protectedId), u"fixture-protected"_s);
                    core.adoptScrobbleCredential(protectedId, ExtensionSecretBackend::Passphrase, [&core, protectedId, adopted](auto result) {
                        if (result != ScrobbleSessions::Result::Ok) return;
                        core.database()->setSetting(ScrobbleSessions::legacyKey(protectedId), u"fixture-stale"_s);
                        *adopted = true;
                    });
                });
            host->openSecretVault(true, ExtensionSecrets::passphrase(u"fixture vault passphrase"_s));
        });
        QTRY_VERIFY(adopted->load());
        config.setEnabled(protectedId, true);
        desktop.client()->post([config, track](AppCore &core) {
            core.setScrobbleDestinations(config);
            core.listenTracker()->listenReached(track, 1700000100);
            core.player()->resetQueue({track}, 0);
            core.recordUserQueueRemovals({0});
            core.m_radioSession = std::make_unique<RadioSession>(QVector<TrackScorer::Candidate>{},
                QHash<QString, TrackScorer::Affinity>{}, QHash<QString, double>{}, 25, 1700000100);
            core.recordRadioPicks({track});
        });
        ScrobbleDeliveryStore delivery(deliveryPath);
        QVERIFY2(delivery.isOpen(), qPrintable(delivery.lastError()));
        QTRY_COMPARE(delivery.count(memory, true), 1);
        QTRY_COMPARE(delivery.count(protectedId, true), 1);
        QTRY_COMPARE(delivery.count(ScrobbleDestinationConfig::lastFmId(), true), 1);
        QCOMPARE(delivery.count(disconnected, false), 1);
        QCOMPARE(delivery.count(disconnected, true), 0);
        QCOMPARE(lastFmRequests.size(), 1);
        QVERIFY(lastFmRequests.front().contains("sk=fixture-lastfm"));
        const auto selection = [&] {
            auto core = domain::CoreStore::open(history->corePath());
            return core ? core->ratingSelection(QFile::encodeName(track.path).toStdString()).value_or(std::nullopt)
                : std::optional<domain::RatingSelection>{};
        }();
        QVERIFY(selection);
        {
            auto view = domain::HistoryStore::open(*history);
            QVERIFY(view);
            const auto rows = view->recentNativeListens(10);
            QVERIFY(rows && rows->size() == 1);
            const auto body = muzaiten::musicdata::decodeRecord(rows->front().listen.body);
            QCOMPARE(muzaiten::musicdata::textMember(body, "recording"), selection->recording);
            QCOMPARE(muzaiten::musicdata::text(muzaiten::musicdata::member(
                muzaiten::musicdata::member(body, "source"), "file")), selection->file);
        }
        auto rated = std::make_shared<std::atomic<bool>>(false);
        desktop.client()->post([path = track.path, rated](AppCore &core) {
            auto *ratings = core.ratingSyncService();
            ratings->selectTrackForRating(path, [ratings, rated](Track selected, QString error) {
                if (!error.isEmpty()) return;
                ratings->applyIsolatedRating(selected, 85, [rated](RatingEditAck ack) { *rated = ack.error.isEmpty(); },
                    u"fixture"_s);
            });
        });
        QTRY_VERIFY(rated->load());
        const auto ratingContexts = [&] {
            const auto core = domain::CoreStore::open(history->corePath());
            if (!core) return std::size_t(0);
            const auto heads = core->annotationHeads({selection->listener, selection->recording, "rating/1"});
            if (!heads || heads->ids.size() != 1) return std::size_t(0);
            const auto evidence = core->evidenceFor(heads->ids.front(), "rating-context/1", 10);
            return evidence ? evidence->size() : 0;
        };
        QTRY_COMPARE(ratingContexts(), 1);
        QCOMPARE(listenRequests.size(), 2);
        QVERIFY(std::ranges::any_of(listenRequests, [](const auto &request) { return request.contains("token fixture-protected"); }));
        QVERIFY(std::ranges::none_of(listenRequests, [](const auto &request) { return request.contains("fixture-revoked") || request.contains("fixture-stale"); }));

        config.setEnabled(enabledLater, true);
        desktop.client()->post([config](AppCore &core) { core.setScrobbleDestinations(config); });
        QVERIFY(desktop.drain());
        QCOMPARE(delivery.count(enabledLater, false), 0);
        QCOMPARE(delivery.count(enabledLater, true), 0);

        QObject context;
        std::optional<Async::Result<QString>> result;
        desktop.client()->queryValue(&context, [](AppCore &core) { return core.startBackfill(u"listenbrainz"_s); },
            [&](auto outcome) { result = std::move(outcome); });
        QTRY_VERIFY(result && result->ok());
        const auto imported = [&] {
            const auto snapshot = domain::HistoryStore::open(*history);
            return snapshot ? snapshot->importedListenCount().value_or(0) : 0;
        };
        QTRY_COMPARE_WITH_TIMEOUT(imported(), 2, 10000);
        QTRY_VERIFY(!delivery.metaValue(ScrobbleBackfill::CompletedMetaKey).isEmpty());
        result.reset();
        desktop.client()->queryValue(&context, [](AppCore &core) { return core.startBackfill(u"lastfm"_s); },
            [&](auto outcome) { result = std::move(outcome); });
        QTRY_VERIFY(result && result->ok());
        QCOMPARE(*result->value, u"started"_s);
        QTRY_VERIFY(!delivery.metaValue(ScrobbleBackfill::LastFmSyncedMetaKey).isEmpty());

        const auto snapshot = domain::HistoryStore::open(*history);
        QVERIFY(snapshot);
        QCOMPARE(snapshot->nativeListenCount().value_or(0), 1);
        QCOMPARE(snapshot->importedListenCount().value_or(0), 2);
        QCOMPARE(snapshot->recentRuntimeRecords("org.muzaiten.queue-removal/1", 10).value().size(), 1);
        QCOMPARE(snapshot->recentRuntimeRecords("org.muzaiten.radio-pick/1", 10).value().size(), 1);
        std::size_t baselines = 0, imports = 0;
        const auto lineages = snapshot->lineages("imported", 10);
        QVERIFY(lineages);
        for (const auto &lineage : *lineages) {
            const auto evidence = snapshot->evidenceFor(*lineage.id, "aggregate-count/1", 10).value();
            baselines += evidence.size();
            for (const auto &row : evidence) {
                const auto value = muzaiten::musicdata::decodeRecord(row.body);
                const auto *count = muzaiten::musicdata::get<std::uint64_t>(
                    muzaiten::musicdata::member(muzaiten::musicdata::member(value, "value"), "count"));
                QVERIFY(count);
                QCOMPARE(*count, 7);
            }
            const auto page = snapshot->listens(*lineage.id, 10);
            QVERIFY(page);
            for (const auto &row : page->records) {
                ++imports;
                const auto listen = muzaiten::musicdata::decodeRecord(row.body);
                QVERIFY(!muzaiten::musicdata::member(listen, "recording"));
                QCOMPARE(snapshot->evidenceFor(*row.id, "provider-row/1", 10).value().size(), 1);
                QVERIFY(delivery.deliveries(QString::fromStdString(*row.id)).isEmpty());
            }
        }
        QCOMPARE(imports, 2);
        QCOMPARE(baselines, 1);
        QCOMPARE(delivery.count(memory, true), 1);
        QCOMPARE(delivery.count(memory, false), 0);
        QVERIFY(desktop.shutdown());
    }

    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.client()->post([=](AppCore &core) {
            core.listenTracker()->listenReached(track, 1700000200);
            core.forgetTrackBehaviorForSong(track.path, true);
        });
        ScrobbleDeliveryStore delivery(deliveryPath);
        QTRY_COMPARE(delivery.count(memory, false), 1);
        QCOMPARE(delivery.count(memory, true), 1);
        QCOMPARE(delivery.count(disconnected, false), 2);
        QCOMPARE(delivery.count(disconnected, true), 0);
        QCOMPARE(listenRequests.size(), 2);
        QCOMPARE(lastFmRequests.size(), 1);
        desktop.client()->post([endpoint](AppCore &core) {
            auto *lastFm = core.lastFmScrobbler();
            QMetaObject::invokeMethod(lastFm, [lastFm, endpoint] { lastFm->setApiEndpoint(QUrl(endpoint + u"/lastfm"_s)); });
            const auto id = ScrobbleDestinationConfig::lastFmId();
            core.m_scrobbleSessions->store(id, ExtensionSecretBackend::SessionMemory,
                ScrobbleSessions::secret(u"fixture-lastfm-restarted"_s), [&core, id](auto status) {
                    if (status == ScrobbleSessions::Result::Ok) core.retryScrobbleCredential(id);
                });
        });
        QTRY_COMPARE(delivery.count(ScrobbleDestinationConfig::lastFmId(), true), 2);
        QCOMPARE(lastFmRequests.size(), 2);
        QVERIFY(lastFmRequests.back().contains("sk=fixture-lastfm-restarted"));
        QVERIFY(lastFmRequests.back().contains("1700000200"));
        desktop.client()->post([](AppCore &core) {
            core.extensionHost()->openSecretVault(false, ExtensionSecrets::passphrase(u"fixture vault passphrase"_s));
        });
        QTRY_COMPARE(delivery.count(protectedId, true), 2);
        QCOMPARE(listenRequests.size(), 3);
        QVERIFY(listenRequests.back().contains("token fixture-protected"));
        {
            ListeningHistoryPanel panel(desktop.reader(), desktop.writer(), config);
            auto *table = panel.findChild<QTableView *>();
            QVERIFY(table);
            QTRY_COMPARE(table->model()->rowCount(), 2);
            QVERIFY(table->model()->index(0, 0).data(Qt::UserRole).toString().startsWith(u"listen_"_s));
            QPushButton *queue = nullptr, *clear = nullptr, *retry = nullptr;
            for (auto *button : panel.findChildren<QPushButton *>()) {
                if (button->text() == u"Scrobble selected"_s) queue = button;
                if (button->text() == u"Clear backlog"_s) clear = button;
                if (button->text() == u"Retry pending"_s) retry = button;
            }
            QVERIFY(queue && clear && retry);
            for (auto *action : panel.findChildren<QAction *>()) {
                if (action->text() == u"Later"_s) { action->trigger(); break; }
            }
            QTRY_COMPARE(table->model()->rowCount(), 2);
            table->selectRow(1);
            QTRY_VERIFY(queue->isEnabled());
            queue->click();
            QTRY_COMPARE(delivery.count(enabledLater, false), 2);
            QTRY_VERIFY(retry->isEnabled());
            QSignalSpy backlogs(&panel, &ListeningHistoryPanel::backlogChanged);
            retry->click();
            QCOMPARE(backlogs.size(), 1);
            QCOMPARE(backlogs.first().at(0).toString(), enabledLater);
            QVERIFY(clear->isEnabled());
            clear->click();
            QTRY_COMPARE(delivery.count(enabledLater, false), 0);
            QCOMPARE(delivery.count(memory, true), 1);
        }
        desktop.client()->removeScrobbleDestination(disconnected, *desktop.writer());
        QTRY_VERIFY(!desktop.client()->scrobbleDestinations().find(disconnected));
        QCOMPARE(delivery.count(disconnected, false), 0);
        QCOMPARE(delivery.count(memory, true), 1);
        QVERIFY(desktop.shutdown());
        const auto snapshot = domain::HistoryStore::open(*history);
        QVERIFY(snapshot);
        QCOMPARE(snapshot->recentRuntimeRecords("org.muzaiten.forget-behavior/1", 10).value().size(), 1);
        QCOMPARE(snapshot->nativeListenCount().value_or(0), 2);
        QCOMPARE(snapshot->importedListenCount().value_or(0), 2);
    }
    QVERIFY(!QFileInfo::exists(stores.history(false).path()));
}

void LocalFileExplorerTest::checkpointQueueListens()
{
    namespace md = muzaiten::musicdata;
    QTemporaryDir state, media, recovery;
    QVERIFY(state.isValid() && media.isValid() && recovery.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    const auto history = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(history && initializePair(stores.profile(), generation));
    const auto path = media.filePath(u"Repeated.wav"_s);
    QVERIFY(taggedAudio(path, nullptr));
    NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Threaded);
    QVERIFY(desktop.start({}, 10000, &generation));
    desktop.client()->post([root = media.path()](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
    QVERIFY(desktop.drain());
    QVERIFY(awaitScan(desktop, media.path()));
    const auto selection = [&] {
        const auto core = domain::CoreStore::open(history->corePath());
        return core ? core->ratingSelection(QFile::encodeName(path).toStdString()).value_or(std::nullopt)
                    : std::optional<domain::RatingSelection>{};
    }();
    QVERIFY(selection);
    Track track;
    track.path = path;
    track.title = u"Repeated"_s;
    track.durationMs = 1000;
    track.localCatalogue.emplace().recording = QString::fromStdString(selection->recording);
    auto *player = desktop.client()->player();
    player->resetQueue({track, track});
    const auto savedQueueSize = [&] {
        const auto core = domain::CoreStore::open(history->corePath());
        const auto queue = core ? core->currentQueue().value_or(std::nullopt) : std::nullopt;
        return queue ? queue->occurrences.size() : std::size_t{0};
    };
    const auto saveQueue = [&] {
        desktop.client()->post([](AppCore &core) { core.queueSession()->saveQueueState(); });
    };
    saveQueue();
    QTRY_COMPARE(savedQueueSize(), std::size_t{2});
    QTRY_COMPARE(player->queue().size(), 2);
    const auto first = player->queue()[0].queueOccurrenceId;
    const auto second = player->queue()[1].queueOccurrenceId;
    QVERIFY(!first.isEmpty() && !second.isEmpty() && first != second);
    const auto count = [&] {
        const auto snapshot = domain::HistoryStore::open(*history);
        return snapshot ? snapshot->nativeListenCount().value_or(0) : 0;
    };
    player->playAt(0);
    QTRY_COMPARE(count(), 1);
    player->playAt(1);
    QTRY_COMPARE(count(), 2);
    // Replacing the queue can remove the place while the opened source keeps
    // playing. The completed play keeps the original witness.
    const auto remaining = player->queue()[1];
    player->playAt(0);
    player->resetQueue({remaining}, 0);
    saveQueue();
    QTRY_COMPARE(savedQueueSize(), std::size_t{1});
    QCOMPARE(count(), 2);
    QTRY_COMPARE(count(), 3);
    QVERIFY(desktop.shutdown());

    const auto snapshot = domain::HistoryStore::open(*history);
    QVERIFY(snapshot);
    const auto rows = snapshot->recentNativeListens(10);
    QVERIFY(rows && rows->size() == 3);
    QHash<QString, QString> expected;
    QStringList places;
    for (const auto &row : *rows) {
        const auto body = md::decodeRecord(row.listen.body);
        const auto occurrence = QString::fromStdString(std::string(md::textMember(body, "occurrence")));
        places.push_back(occurrence);
        QCOMPARE(md::textMember(body, "recording"), selection->recording);
        expected.insert(QString::fromStdString(*row.listen.id), occurrence);
    }
    QCOMPARE(expected.size(), 3);
    QCOMPARE(places.count(first), 2);
    QCOMPARE(places.count(second), 1);

    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"MUZAITEN_STORE_GENERATION"_s, QString::fromStdString(generation.text()));
    const QDir build(QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(u".."_s));
    QProcess publish;
    publish.setProcessEnvironment(environment);
    publish.start(build.filePath(u"muzaiten"_s), {u"checkpoint"_s, u"advance"_s, recovery.path()});
    QVERIFY(publish.waitForFinished(15000));
    QVERIFY2(publish.exitCode() == 0, publish.readAllStandardError().constData());
    const auto manifest = QJsonDocument::fromJson(publish.readAllStandardOutput()).object();
    const auto segments = manifest.value(u"segments"_s).toArray();
    QCOMPARE(segments.size(), 1);
    const auto lineage = manifest.value(u"installation"_s).toString() + u'_' +
        manifest.value(u"core_origin"_s).toString() + u'_' + manifest.value(u"history_origin"_s).toString();
    const auto segment = recovery.filePath(lineage + u'/' +
        segments.first().toObject().value(u"generation"_s).toString() + u".mlb"_s);
    QProcess read;
    read.start(build.filePath(u"mdm-conform"_s), {u"dump"_s, segment, u"--profile"_s, u"muzaiten"_s});
    QVERIFY(read.waitForFinished(15000));
    QVERIFY2(read.exitCode() == 0, read.readAllStandardError().constData());
    QHash<QString, QString> published;
    bool foundFormer = false;
    for (const auto &line : read.readAllStandardOutput().split('\n')) {
        const auto row = QJsonDocument::fromJson(line).object();
        const auto listen = row.value(u"listen"_s).toObject();
        if (!listen.isEmpty())
            published.insert(listen.value(u"id"_s).toString(), listen.value(u"occurrence"_s).toString());
        if (row.value(u"former"_s).toObject().value(u"id"_s).toString() == first)
            foundFormer = true;
    }
    QVERIFY(foundFormer);
    QCOMPARE(published, expected);
}

void LocalFileExplorerTest::coreQueueDesktop()
{
    // Reopening and playing the real desktop queue must use accepted Core
    // sources and the playlist mirror. No operation may open legacy playlists.
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto path = domain::CorePath::checked(stores.profile(), generation);
    QVERIFY(path);
    const auto root = media.filePath(u"Queue"_s);
    const auto first = root + u"/original/track.wav"_s;
    const auto copy = root + u"/alternative/track.wav"_s;
    constexpr auto foreign = "f22ea1d5-1d91-4eda-a5c5-ba0573f2d9c4";
    QVERIFY(taggedAudio(first, foreign, "Original", "1/1", "1/1"));
    QVERIFY(taggedAudio(copy, foreign, "Alternative", "1/1", "1/1"));
    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard traceOff([] { sqlite3_cancel_auto_extension(instrument); });
    playlistStatements = 0;

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    EditionFixture originalEdition, alternativeEdition;
    originalEdition.firstCopies = {first};
    alternativeEdition.firstCopies = {copy};
    QVERIFY(seedEditions(stores.profile(), generation, root, {originalEdition, alternativeEdition}));
    const auto held = originalEdition.recording1;
    const auto alternative = alternativeEdition.recording1;
    QVERIFY(held != alternative);
    QString originalFile;
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        desktop.client()->post([root](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, root));
        const auto core = domain::CoreStore::open(*path);
        QVERIFY(core);
        const auto resolve = [&](const QString &recording, const QString &selected) {
            QString id;
            const auto result = core->resolvePlaylistRecording(recording.toStdString(), {}, {},
                [&](const domain::LocalDirectoryFile &file) {
                    if (file.path == QFile::encodeName(selected).toStdString() && file.archiveSize)
                        id = QString::fromUtf8(file.id.data(), file.id.size());
                }, {});
            return result ? id : QString{};
        };
        originalFile = resolve(held, first);
        QVERIFY(!originalFile.isEmpty() && !resolve(alternative, copy).isEmpty());
        QVERIFY(desktop.shutdown());
    }
    const auto [from, to] = std::minmax(held, alternative);
    QVERIFY(seedEditions(stores.profile(), generation, {}, {}, FixtureArtistAlias{mintId("link"), from, to, {}}));

    QString playlist;
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY(desktop.start({}, 10000, &generation));
        QObject context;
        bool libraryRan = false, rejected = false;
        std::atomic<bool> playlistRan = false;
        desktop.writer()->write(&context, 1, LibraryWriter::Store::Playlists, [&](auto &, QString &) {
            playlistRan = true;
            return true;
        }, [&](auto result) {
            rejected = !result.ok() && result.error.message == u"Legacy playlist store is unavailable"_s;
        });
        QTRY_VERIFY(rejected);
        QVERIFY(!playlistRan);
        desktop.writer()->write(&context, 2, LibraryWriter::Store::Library, [](auto &owned, QString &) {
            owned.library.setSetting(u"queue-fixture"_s, u"accepted"_s);
            return true;
        }, [&](auto result) { libraryRan = result.ok(); });
        QTRY_VERIFY(libraryRan);

        PlaylistItem item;
        item.recordingId = held;
        item.boundSourceId = originalFile;
        item.titleSnapshot = u"Original display"_s;
        QString error;
        desktop.client()->submitPlaylist(&context, {domain::CreatePlaylist{.name = "Linked",
            .description = {}, .occurrences = {LocalCatalogue::playlistInput(item)}}},
            [&](QString id, QStringList, QString failure) { playlist = id; error = failure; });
        QTRY_VERIFY(!playlist.isEmpty() || !error.isEmpty());
        QVERIFY2(error.isEmpty(), qPrintable(error));

        desktop.client()->post([](AppCore &runtime) {
            runtime.queueSession()->setPlaylistSyncMode(PlaylistSyncMode::LiveMirror);
        });
        QVERIFY(desktop.drain());
        desktop.showWindow();
        QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
        auto *view = desktop.window()->findChild<PlaylistView *>();
        QVERIFY(view);
        view->selectCoreOccurrence(playlist, {});
        QTRY_COMPARE(view->corePlaylistId(view->currentPlaylistId()), playlist);
        auto *table = view->findChild<QTableView *>(u"PlaylistItemTable"_s);
        QVERIFY(table);
        QTRY_COMPARE(table->model()->rowCount(), 1);
        view->playCurrentPlaylist();
        QTRY_COMPARE(desktop.client()->snapshot().queue.sourcePlaylistCoreId, playlist);
        QTRY_VERIFY(desktop.client()->snapshot().hasSource);
        const auto row = desktop.client()->snapshot().queue.tracks.front();
        const auto count = [&] {
            const auto reader = domain::CoreStore::open(*path);
            if (!reader) return std::size_t{0};
            const auto occurrences = reader->playlistOccurrences(playlist.toStdString());
            return occurrences ? occurrences->size() : std::size_t{0};
        };
        emit view->coreQueueRequested({row}, false, false);
        QTRY_COMPARE(count(), std::size_t{2});
        emit view->coreQueueRequested({row}, false, true);
        QTRY_COMPARE(desktop.client()->snapshot().queue.tracks.size(), 3);
        desktop.client()->player()->injectTracks({row});
        QTRY_COMPARE(desktop.client()->snapshot().queue.tracks.size(), 4);
        QCOMPARE(count(), std::size_t{2});

        desktop.window()->showDemoQueue({});
        auto *screen = desktop.window()->findChild<QueueScreen *>();
        QVERIFY(screen);
        emit screen->unlinkQueueFromPlaylistRequested();
        QTRY_VERIFY(desktop.client()->snapshot().queue.sourcePlaylistCoreId.isEmpty());
        desktop.client()->post([](AppCore &runtime) {
            runtime.queueSession()->saveCurrentQueueAs(u"Saved"_s);
            runtime.queueSession()->snapshotCurrentQueueAsPrevious();
        });
        QTRY_COMPARE(desktop.client()->queueSnapshots().value(u"saved"_s).toArray().size(), 1);
        QTRY_COMPARE(desktop.client()->queueSnapshots().value(u"backlog"_s).toArray().size(), 1);
        QVERIFY(desktop.shutdown());
    }

    QVERIFY(QFile::remove(first));
    NavigationFixture reopened(factory, RuntimeHost::Mode::Threaded);
    QVERIFY(reopened.start({}, 10000, &generation));
    QTRY_COMPARE(reopened.client()->snapshot().queue.tracks.size(), 4);
    const auto originalId = reopened.client()->snapshot().queue.tracks.front().queueOccurrenceId;
    QCOMPARE(reopened.client()->snapshot().queue.tracks.front().path, copy);
    QCOMPARE(reopened.client()->snapshot().queue.tracks.front().title, u"Original display"_s);
    reopened.client()->player()->playAt(0);
    QTRY_VERIFY(reopened.client()->snapshot().hasSource);
    reopened.client()->post([root](AppCore &runtime) {
        runtime.queueSession()->setCoreSourceDirectories({scanRoot(root, false)});
        runtime.player()->playAt(0);
    });
    QTRY_VERIFY(!reopened.client()->snapshot().hasSource);
    reopened.client()->post([root](AppCore &runtime) {
        runtime.queueSession()->setCoreSourceDirectories({scanRoot(root)});
        runtime.player()->playAt(0);
    });
    QTRY_VERIFY(reopened.client()->snapshot().hasSource);
    QVERIFY(QFile::remove(copy));
    reopened.client()->player()->playAt(0);
    QTRY_VERIFY(!reopened.client()->snapshot().hasSource);
    QCOMPARE(reopened.client()->snapshot().queue.tracks.front().queueOccurrenceId, originalId);
    QCOMPARE(reopened.client()->snapshot().queue.tracks.front().title, u"Original display"_s);
    QCOMPARE(reopened.client()->queueSnapshots().value(u"saved"_s).toArray().size(), 1);
    QCOMPARE(reopened.client()->queueSnapshots().value(u"backlog"_s).toArray().size(), 1);

    const auto named = reopened.client()->queueSnapshots().value(u"saved"_s).toArray().at(0).toObject();
    const auto savedId = named.value(u"id"_s).toString();
    reopened.showWindow();
    QVERIFY(triggerShortcut(reopened.window(), u"3"_s));
    auto *view = reopened.window()->findChild<PlaylistView *>();
    QVERIFY(view);
    const auto *list = view->findChild<QListWidget *>(u"PlaylistList"_s);
    QVERIFY(list);
    QTRY_VERIFY(std::ranges::any_of(std::views::iota(0, list->count()), [list](int row) {
        return list->item(row)->text() == u"Saved"_s;
    }));
    emit view->playSavedQueueRequested(savedId, 0);
    QTRY_VERIFY(reopened.client()->snapshot().queue.tracks.front().queueOccurrenceId != originalId);
    QCOMPARE(reopened.client()->snapshot().queue.tracks.front().title, u"Original display"_s);
    emit view->deleteSavedQueuesConfirmedRequested({savedId});
    QTRY_VERIFY(reopened.client()->queueSnapshots().value(u"saved"_s).toArray().isEmpty());

    QVERIFY(reopened.shutdown());
    SettingsStore legacy(stores.settings(false).path());
    for (const auto &key : {u"queue.state"_s, u"queue.cursor"_s, u"queue.snapshots"_s})
        QCOMPARE(legacy.setting(key, u"absent"_s), u"absent"_s);
    QCOMPARE(playlistStatements.load(), 0);
}

void LocalFileExplorerTest::coreQueueRatingsAndLegacyPaths()
{
    using domain::PersonalState;

    const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restoreEnv([previousRoot, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previousRoot);
        if (previousGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto corePath = domain::CorePath::checked(stores.profile(), generation);
    const auto pairPath = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(corePath && pairPath);

    const auto writeRatedFlac = [](const QString &filePath, const char *mbid, const char *title,
        const char *position, const char *medium, const char *ratingTag) {
        if (!taggedFlac(filePath, mbid, title, position, medium)) return false;
        const auto native = QFile::encodeName(filePath);
        TagLib::FileRef file(native.constData(), false);
        if (file.isNull()) return false;
        auto tags = file.file()->properties();
        tags.replace("RATING", TagLib::StringList{TagLib::String(ratingTag)});
        return file.file()->setProperties(tags).isEmpty() && file.file()->save();
    };

    const auto root = media.filePath(u"Library"_s);
    const auto tagOnlyPath = root + u"/01-tag-only.flac"_s;
    const auto tagOnlyCopyB = root + u"/01b-tag-only-copy.flac"_s;
    const auto coreSetPath = root + u"/02-core-set.flac"_s;
    const auto coreClearedPath = root + u"/03-core-cleared.flac"_s;
    const auto missingPath = root + u"/04-missing.flac"_s;
    const auto unmanagedPath = media.filePath(u"Outside/legacy-unmanaged.flac"_s);

    constexpr auto mbidA = "1c9e76b2-4e7a-4b11-9b93-4e2bb6e91011";
    constexpr auto mbidB = "5a8b21f4-8d31-41e0-a611-2a3fc9128022";
    QVERIFY(writeRatedFlac(tagOnlyPath, mbidA, "Tag Only", "1/2", "1/2", "80"));
    QVERIFY(writeRatedFlac(tagOnlyCopyB, mbidA, "Tag Only", "1/2", "1/2", "40"));
    QVERIFY(writeRatedFlac(coreSetPath, mbidA, "Core Set", "1/2", "2/2", "40"));
    QVERIFY(writeRatedFlac(coreClearedPath, mbidB, "Core Cleared", "1/2", "1/2", "70"));
    QVERIFY(writeRatedFlac(missingPath, mbidB, "Missing File", "1/2", "2/2", "50"));
    QVERIFY(taggedFlac(unmanagedPath, nullptr, "Legacy Unmanaged", "1/1", "1/1"));

    EditionFixture editionA, editionB;
    editionA.firstCopies = {tagOnlyPath, tagOnlyCopyB};
    editionA.second = coreSetPath;
    editionB.firstCopies = {coreClearedPath};
    editionB.second = missingPath;
    QVERIFY(seedEditions(stores.profile(), generation, root, {editionA, editionB}));

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    QString fileTagOnly, fileTagOnlyB, fileCoreSet, fileCoreCleared, fileMissing;
    {
        NavigationFixture setup(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(setup.start({}, 10000, &generation), qPrintable(setup.startupError()));
        setup.client()->post([root](AppCore &core) { core.database()->saveScanRoot(scanRoot(root)); });
        QVERIFY(setup.drain());
        QVERIFY(awaitScan(setup, root));
        const auto core = domain::CoreStore::open(*corePath);
        QVERIFY(core);
        const auto rootName = QFile::encodeName(root);
        const auto rootToken = core->fileRoot(rootName.toStdString());
        QVERIFY(rootToken && *rootToken);
        const auto resolveFileId = [&](const QString &filePath) {
            const auto native = QFile::encodeName(filePath);
            const auto rel = native.sliced(rootName.size() + 1).toStdString();
            const auto placement = core->filePlacement((*rootToken)->root, rel);
            if (!placement || !*placement || !(*placement)->present) return QString{};
            return QString::fromStdString((*placement)->handle.file);
        };
        fileTagOnly = resolveFileId(tagOnlyPath);
        fileTagOnlyB = resolveFileId(tagOnlyCopyB);
        fileCoreSet = resolveFileId(coreSetPath);
        fileCoreCleared = resolveFileId(coreClearedPath);
        fileMissing = resolveFileId(missingPath);
        QVERIFY(!fileTagOnly.isEmpty() && !fileTagOnlyB.isEmpty() && !fileCoreSet.isEmpty()
                && !fileCoreCleared.isEmpty() && !fileMissing.isEmpty());
        QVERIFY(fileTagOnly != fileTagOnlyB);
        QVERIFY(setup.shutdown());
    }

    const auto recTagOnly = editionA.recording1.toStdString();
    const auto recCoreSet = editionA.recording2.toStdString();
    const auto recCoreCleared = editionB.recording1.toStdString();
    const auto recMissing = editionB.recording2.toStdString();

    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*pairPath, domain::DomainOpen::ExistingPair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready.has_value());
        QVERIFY(ready->has_value());
        const QScopeGuard closeOwner([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }, 10000));
        });
        const auto submit = [&](auto body) {
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> reply;
            QObject req;
            const auto accepted = owner.submit(&req,
                domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(body), {}},
                [&](auto result) { reply = std::move(result); });
            if (!accepted) return false;
            return QTest::qWaitFor([&] { return reply.has_value(); }, 10000) && reply->has_value();
        };
        const auto install = [&] {
            const auto reader = domain::CoreStore::open(*corePath);
            return reader ? reader->installation() : domain::CoreResult<domain::CoreInstallation>(std::unexpected(reader.error()));
        }();
        QVERIFY(install);

        QVERIFY(submit(domain::EditAnnotation{install->listener, recCoreSet, 100, domain::RatingEdit{90}}));
        QVERIFY(submit(domain::EditAnnotation{install->listener, recCoreCleared, 100, domain::RatingEdit{70}}));
        QVERIFY(submit(domain::EditAnnotation{install->listener, recCoreCleared, 200, domain::RatingEdit{std::nullopt}}));
        QVERIFY(submit(domain::EditAnnotation{install->listener, recMissing, 100, domain::RatingEdit{60}}));

        const auto checkPersonal = [&](const std::string &subject, PersonalState expectedState,
            std::optional<unsigned> expectedScore) {
            const auto reader = domain::CoreStore::open(*corePath);
            if (!reader) return false;
            const std::array subjects{subject};
            const auto views = reader->personalViews(install->listener, subjects);
            return views && views->size() == 1 && views->front().active.state == expectedState
                && views->front().active.score == expectedScore;
        };
        QVERIFY(checkPersonal(recTagOnly, PersonalState::Unobserved, std::nullopt));
        QVERIFY(checkPersonal(recCoreSet, PersonalState::Set, 90u));
        QVERIFY(checkPersonal(recCoreCleared, PersonalState::Cleared, std::nullopt));
        QVERIFY(checkPersonal(recMissing, PersonalState::Set, 60u));

        const auto makeResolved = [](const std::string &recording, const QString &fileId, const char *title,
            const char *legacyPath = nullptr) {
            auto body = md::object();
            auto display = md::object();
            md::setMember(display, "title", md::stringValue(title));
            md::setMember(display, "artist", md::stringValue("Exact performer"));
            md::setMember(display, "album", md::stringValue("Colliding edition"));
            md::setMember(display, "duration_ms", md::Value{std::uint64_t{150}});
            md::setMember(body, "display", std::move(display));
            md::setMember(body, "recording", md::stringValue(recording));
            md::setMember(body, "status", md::stringValue("resolved"));
            md::setMember(body, "bound_to", md::stringValue(fileId.toStdString()));
            if (legacyPath != nullptr) {
                auto legacySrc = md::object();
                md::setMember(legacySrc, "ordinal", md::Value{std::uint64_t{5}});
                md::setMember(legacySrc, "path", md::stringValue(legacyPath));
                auto exts = md::object();
                md::setMember(exts, "org.muzaiten.legacy-source.v1", std::move(legacySrc));
                md::setMember(body, "extensions", std::move(exts));
            }
            return domain::QueueOccurrenceInput{{}, md::encodeRecord(body), {}};
        };

        const auto makeLegacyUnresolved = [](std::string_view rawPath, std::uint64_t ordinal) {
            auto legacyBody = md::object();
            auto legacyDisplay = md::object();
            md::setMember(legacyDisplay, "title", md::stringValue(""));
            md::setMember(legacyDisplay, "artist", md::stringValue("Legacy Artist"));
            md::setMember(legacyDisplay, "album", md::stringValue("Legacy Album"));
            md::setMember(legacyDisplay, "duration_ms", md::Value{std::uint64_t{123000}});
            md::setMember(legacyBody, "display", std::move(legacyDisplay));
            md::setMember(legacyBody, "recording", md::Value{});
            md::setMember(legacyBody, "status", md::stringValue("unresolved"));
            auto legacySrc = md::object();
            md::setMember(legacySrc, "ordinal", md::Value{ordinal});
            md::setMember(legacySrc, "path", md::stringValue(std::string(rawPath)));
            auto legacyExts = md::object();
            md::setMember(legacyExts, "org.muzaiten.legacy-source.v1", std::move(legacySrc));
            md::setMember(legacyBody, "extensions", std::move(legacyExts));
            return domain::QueueOccurrenceInput{{}, md::encodeRecord(legacyBody), {}};
        };

        const std::string embeddedNulPath("/tmp/bad\0name.flac", 18);
        const auto buildInputs = [&](const QString &firstFileId) {
            return std::vector<domain::QueueOccurrenceInput>{
                makeResolved(recTagOnly, firstFileId, "Tag Only"),
                makeResolved(recCoreSet, fileCoreSet, "Core Set"),
                makeResolved(recCoreCleared, fileCoreCleared, "Core Cleared"),
                makeResolved(recMissing, fileMissing, "Missing File"),
                makeLegacyUnresolved(unmanagedPath.toStdString(), 4),
                makeResolved(recMissing, fileMissing, "Resolved With Legacy Path",
                    "/stale/resolved/should-not-recover.flac"),
                makeLegacyUnresolved("relative/unmanaged.flac", 6),
                makeLegacyUnresolved(embeddedNulPath, 7),
                makeLegacyUnresolved("file:///tmp/unmanaged.flac", 8),
                makeLegacyUnresolved("https:example.invalid/track.flac", 9),
                makeLegacyUnresolved("//host/share/track.flac", 10),
                makeLegacyUnresolved("muzaiten-ext:ext/track-1", 11),
            };
        };

        const auto currentInputs = buildInputs(fileTagOnly);
        const auto savedInputs = buildInputs(fileTagOnlyB);

        domain::QueueMetadata currentMeta;
        currentMeta.key = "queue:ratings-current";
        currentMeta.currentIndex = 0;
        currentMeta.playNextIndex = 1;
        currentMeta.sourceKind = "queue";
        currentMeta.savedAt = 1781460895;
        QVERIFY(submit(domain::QueueCommand{domain::ReplaceCurrentQueue{currentMeta, currentInputs}}));

        domain::QueueMetadata savedMeta;
        savedMeta.name = "Ratings Saved Queue";
        savedMeta.currentIndex = 0;
        savedMeta.playNextIndex = 1;
        savedMeta.sourceKind = "queue";
        savedMeta.savedAt = 1781460896;
        QVERIFY(submit(domain::QueueCommand{domain::SaveNamedQueue{savedMeta, savedInputs}}));
    }

    QVERIFY(QFile::remove(missingPath));

    NavigationFixture reopened(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(reopened.start({}, 10000, &generation), qPrintable(reopened.startupError()));
    QTRY_COMPARE(reopened.client()->snapshot().queue.tracks.size(), 12);

    const auto &liveTracks = reopened.client()->snapshot().queue.tracks;
    QCOMPARE(liveTracks.at(0).path, tagOnlyPath);
    QVERIFY(!liveTracks.at(0).missing);
    QCOMPARE(liveTracks.at(0).rating0To100, 80);
    QCOMPARE(liveTracks.at(0).effectiveRating0To100, 80);
    QVERIFY(!liveTracks.at(0).hasUserRating);

    QCOMPARE(liveTracks.at(1).path, coreSetPath);
    QVERIFY(!liveTracks.at(1).missing);
    QCOMPARE(liveTracks.at(1).rating0To100, 40);
    QCOMPARE(liveTracks.at(1).effectiveRating0To100, 90);
    QVERIFY(liveTracks.at(1).hasUserRating);

    QCOMPARE(liveTracks.at(2).path, coreClearedPath);
    QVERIFY(!liveTracks.at(2).missing);
    QCOMPARE(liveTracks.at(2).rating0To100, 70);
    QCOMPARE(liveTracks.at(2).effectiveRating0To100, Rating::unset);
    QVERIFY(liveTracks.at(2).hasUserRating);

    QVERIFY(liveTracks.at(3).missing);
    QCOMPARE(liveTracks.at(3).effectiveRating0To100, 60);
    QVERIFY(liveTracks.at(3).hasUserRating);

    QCOMPARE(liveTracks.at(4).path, unmanagedPath);
    QCOMPARE(liveTracks.at(4).filename, u"legacy-unmanaged.flac"_s);
    QCOMPARE(liveTracks.at(4).parentDir, QFileInfo(unmanagedPath).absolutePath());
    QVERIFY(liveTracks.at(4).missing);

    QVERIFY(liveTracks.at(5).missing);
    QVERIFY(liveTracks.at(5).path.startsWith(u"queue-occurrence:"_s));

    for (int i = 6; i < 12; ++i) {
        QVERIFY(liveTracks.at(i).missing);
        QVERIFY2(liveTracks.at(i).path.startsWith(u"queue-occurrence:"_s),
                 qPrintable(liveTracks.at(i).path));
    }

    // Recovering the legacy display path must not bypass Core playback resolution.
    {
        QObject req;
        std::optional<Async::Result<QString>> resolvedPlayback;
        reopened.client()->queryValue(&req, [row = liveTracks.at(4)](AppCore &core) {
            return core.queueSession()->corePlaybackPath(row);
        }, [&](Async::Result<QString> result) { resolvedPlayback = std::move(result); });
        QTRY_VERIFY(resolvedPlayback.has_value());
        QVERIFY(resolvedPlayback->ok());
        QVERIFY(resolvedPlayback->value->isEmpty());
    }

    const auto cachedSavedTracks = [&]() -> QVector<Track> {
        const auto saved = reopened.client()->queueSnapshots().value(u"saved"_s).toArray();
        for (const auto &entry : saved) {
            const auto obj = entry.toObject();
            if (obj.value(u"name"_s).toString() != u"Ratings Saved Queue"_s) continue;
            QVector<Track> rows;
            for (const auto &trackVal : obj.value(u"tracks"_s).toArray())
                rows.push_back(QueueSession::snapshotTrackFromJson(trackVal.toObject()));
            return rows;
        }
        return {};
    };

    QTRY_COMPARE(cachedSavedTracks().size(), 12);
    const QVector<Track> savedTracks = cachedSavedTracks();

    QCOMPARE(savedTracks.at(0).path, tagOnlyCopyB);
    QVERIFY(!savedTracks.at(0).missing);
    QCOMPARE(savedTracks.at(0).rating0To100, 40);
    QCOMPARE(savedTracks.at(0).effectiveRating0To100, 40);
    QVERIFY(!savedTracks.at(0).hasUserRating);
    QVERIFY(!savedTracks.at(0).queueOccurrenceId.isEmpty());
    QVERIFY(!savedTracks.at(0).queueOccurrenceBody.isEmpty());
    QVERIFY(savedTracks.at(0).localCatalogue.has_value());
    QCOMPARE(savedTracks.at(0).localCatalogue->recording, editionA.recording1);
    QVERIFY(savedTracks.at(0).localFile.has_value());
    QCOMPARE(savedTracks.at(0).localFile->id, fileTagOnlyB);

    QCOMPARE(savedTracks.at(1).path, coreSetPath);
    QVERIFY(!savedTracks.at(1).missing);
    QCOMPARE(savedTracks.at(1).rating0To100, 40);
    QCOMPARE(savedTracks.at(1).effectiveRating0To100, 90);
    QVERIFY(savedTracks.at(1).hasUserRating);

    QCOMPARE(savedTracks.at(2).path, coreClearedPath);
    QVERIFY(!savedTracks.at(2).missing);
    QCOMPARE(savedTracks.at(2).rating0To100, 70);
    QCOMPARE(savedTracks.at(2).effectiveRating0To100, Rating::unset);
    QVERIFY(savedTracks.at(2).hasUserRating);

    QVERIFY(savedTracks.at(3).missing);
    QCOMPARE(savedTracks.at(3).effectiveRating0To100, 60);
    QVERIFY(savedTracks.at(3).hasUserRating);
    QVERIFY(savedTracks.at(3).localCatalogue.has_value());
    QCOMPARE(savedTracks.at(3).localCatalogue->recording, editionB.recording2);

    QCOMPARE(savedTracks.at(4).path, unmanagedPath);
    QCOMPARE(savedTracks.at(4).filename, u"legacy-unmanaged.flac"_s);
    QCOMPARE(savedTracks.at(4).parentDir, QFileInfo(unmanagedPath).absolutePath());
    QVERIFY(savedTracks.at(4).missing);

    QVERIFY(savedTracks.at(5).missing);
    QVERIFY(savedTracks.at(5).path.startsWith(u"queue-occurrence:"_s));

    for (int i = 6; i < 12; ++i) {
        QVERIFY(savedTracks.at(i).missing);
        QVERIFY2(savedTracks.at(i).path.startsWith(u"queue-occurrence:"_s),
                 qPrintable(savedTracks.at(i).path));
    }

    reopened.showWindow();
    QVERIFY(triggerShortcut(reopened.window(), u"3"_s));
    auto *view = reopened.window()->findChild<PlaylistView *>();
    QVERIFY(view);
    view->applyViewSettingsJson(QStringLiteral(R"({"unfoldedQueueGroups":["manual"]})"));
    auto *list = view->findChild<QListWidget *>(u"PlaylistList"_s);
    auto *table = view->findChild<QTableView *>(u"PlaylistItemTable"_s);
    QVERIFY(list && table);

    int savedRow = -1;
    QTRY_VERIFY([&] {
        for (int row = 0; row < list->count(); ++row) {
            if (list->item(row)->text() == u"Ratings Saved Queue"_s) {
                savedRow = row;
                return true;
            }
        }
        return false;
    }());
    list->setCurrentRow(savedRow);
    QTRY_COMPARE(table->model()->rowCount(), 12);

    QCOMPARE(table->model()->index(0, 0).data().toString(), u"1"_s);
    QCOMPARE(table->model()->index(0, 1).data().toString(), u"Tag Only"_s);
    QCOMPARE(table->model()->index(0, 5).data().toInt(), 40);

    QCOMPARE(table->model()->index(1, 0).data().toString(), u"2"_s);
    QCOMPARE(table->model()->index(1, 1).data().toString(), u"Core Set"_s);
    QCOMPARE(table->model()->index(1, 5).data().toInt(), 90);

    QCOMPARE(table->model()->index(2, 0).data().toString(), u"3"_s);
    QCOMPARE(table->model()->index(2, 1).data().toString(), u"Core Cleared"_s);
    QCOMPARE(table->model()->index(2, 5).data().toInt(), Rating::unset);

    QCOMPARE(table->model()->index(3, 0).data().toString(), u"×"_s);
    QVERIFY(table->model()->index(3, 1).data().toString().contains(u"[missing]"_s));
    QCOMPARE(table->model()->index(3, 5).data().toInt(), 60);

    QCOMPARE(table->model()->index(4, 0).data().toString(), u"×"_s);
    QVERIFY(table->model()->index(4, 1).data().toString().contains(u"legacy-unmanaged.flac"_s));
    QVERIFY(table->model()->index(4, 1).data().toString().contains(u"[missing]"_s));
    QCOMPARE(table->model()->index(4, 5).data().toInt(), Rating::unset);

    QCOMPARE(table->model()->index(5, 0).data().toString(), u"×"_s);
    QVERIFY(table->model()->index(5, 1).data().toString().contains(u"[missing]"_s));
    QCOMPARE(table->model()->index(5, 5).data().toInt(), 60);

    // Toggling Core source directories refreshes saved queue availability.
    reopened.client()->post([root](AppCore &runtime) {
        runtime.queueSession()->setCoreSourceDirectories({scanRoot(root, false)});
    });
    QTRY_COMPARE(table->model()->index(0, 0).data().toString(), u"×"_s);
    QCOMPARE(table->model()->index(1, 0).data().toString(), u"×"_s);
    QCOMPARE(table->model()->index(2, 0).data().toString(), u"×"_s);
    QCOMPARE(table->model()->index(0, 5).data().toInt(), Rating::unset);
    QCOMPARE(table->model()->index(1, 5).data().toInt(), 90);

    reopened.client()->post([root](AppCore &runtime) {
        runtime.queueSession()->setCoreSourceDirectories({scanRoot(root, true)});
    });
    QTRY_COMPARE(table->model()->index(0, 0).data().toString(), u"1"_s);
    QCOMPARE(table->model()->index(1, 0).data().toString(), u"2"_s);
    QCOMPARE(table->model()->index(2, 0).data().toString(), u"3"_s);
    QCOMPARE(table->model()->index(0, 5).data().toInt(), 40);
    QCOMPARE(table->model()->index(1, 5).data().toInt(), 90);
    QCOMPARE(table->model()->index(2, 5).data().toInt(), Rating::unset);

    // A rejected rating edit on copy A (tag 80) rolling back to Unobserved must
    // restore copy B's own tag rating (40), not overwrite it with copy A's tag.
    auto *sync = reopened.window()->findChild<RatingSyncController *>();
    QVERIFY(sync);
    {
        Track staleCopyA = reopened.client()->snapshot().queue.tracks.at(0);
        QVERIFY(staleCopyA.localFile.has_value());
        staleCopyA.localFile->observed.inode ^= 1;
        sync->setEditDebounceMs(5000);
        sync->applyTrackRating(staleCopyA, 100, u"queue"_s);
        QTRY_COMPARE(table->model()->index(0, 5).data().toInt(), 100);
        reopened.window()->statusBar()->clearMessage();
        sync->flushPendingEdits(false);
        QTRY_VERIFY(!sync->hasPendingEdits());
        QTRY_VERIFY(reopened.window()->statusBar()->currentMessage().contains(u"could not be saved"_s));
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 40);
        const auto rowsAfterRollback = cachedSavedTracks();
        QCOMPARE(rowsAfterRollback.size(), 12);
        QCOMPARE(rowsAfterRollback.at(0).rating0To100, 40);
        QCOMPARE(rowsAfterRollback.at(0).effectiveRating0To100, 40);
        QVERIFY(!rowsAfterRollback.at(0).hasUserRating);
    }

    // Optimistic rating on copy A updates saved queue row referencing copy B,
    // and survives a full saved-queue snapshot rebuild while still debouncing.
    sync->setEditDebounceMs(5000);
    sync->applyTrackRating(reopened.client()->snapshot().queue.tracks.at(0), 100, u"queue"_s);
    QTRY_COMPARE(table->model()->index(0, 5).data().toInt(), 100);
    QVERIFY(sync->hasPendingEdits());

    reopened.client()->post([](AppCore &runtime) {
        runtime.queueSession()->saveCurrentQueueAs(u"Rebuild Trigger"_s);
    });
    QTRY_COMPARE(reopened.client()->queueSnapshots().value(u"saved"_s).toArray().size(), 2);
    QCOMPARE(table->model()->index(0, 5).data().toInt(), 100);

    // Switch away to the newly created saved queue and back to verify cached saved-queue rollback persisted cleanly.
    int triggerRow = -1;
    for (int row = 0; row < list->count(); ++row) {
        if (list->item(row)->text() == u"Rebuild Trigger"_s) {
            triggerRow = row;
            break;
        }
    }
    QVERIFY(triggerRow >= 0);
    list->setCurrentRow(triggerRow);
    QTRY_COMPARE(table->model()->index(0, 5).data().toInt(), 100);
    for (int row = 0; row < list->count(); ++row) {
        if (list->item(row)->text() == u"Ratings Saved Queue"_s) {
            savedRow = row;
            break;
        }
    }
    list->setCurrentRow(savedRow);
    QTRY_COMPARE(table->model()->index(0, 5).data().toInt(), 100);

    // Flush commit and verify authoritative cached snapshot reflects copy A's rating on copy B's row.
    reopened.window()->statusBar()->clearMessage();
    sync->flushPendingEdits(false);
    QTRY_VERIFY(!sync->hasPendingEdits());
    QVERIFY2(!reopened.window()->statusBar()->currentMessage().contains(u"could not be saved"_s),
             qPrintable(reopened.window()->statusBar()->currentMessage()));
    QTRY_VERIFY([&] {
        const auto rows = cachedSavedTracks();
        return rows.size() == 12 && rows.at(0).effectiveRating0To100 == 100 && rows.at(0).hasUserRating;
    }());
    QCOMPARE(table->model()->index(0, 5).data().toInt(), 100);

    // Wait for CoreRatingWorker to settle tag publication on copy A and copy B before issuing the
    // follow-up Clear edit with the pre-publish queue track handle (matching ratingsAfterTagPublishAvoidRebuildsAndStaleErrors).
    QTRY_VERIFY_WITH_TIMEOUT([&] {
        const auto core = domain::CoreStore::open(*corePath);
        if (!core) return false;
        const auto install = core->installation();
        if (!install) return false;
        const std::array subjects{recTagOnly};
        const auto views = core->personalViews(install->listener, subjects);
        if (!views || views->empty() || views->front().ratings.heads.empty() || !views->front().ratings.heads.front().edit)
            return false;
        const auto intents = core->ratingIntents(*views->front().ratings.heads.front().edit);
        return intents && !intents->empty() && std::ranges::all_of(*intents, [](const auto &row) {
            return row.target.state == domain::RatingIntentState::Published;
        });
    }(), 10000);

    // Clearing via local rating service retains hasUserRating == true in the committed cached snapshot
    // and must not resurrect the freshly published file tag.
    reopened.window()->statusBar()->clearMessage();
    sync->setEditDebounceMs(0);
    sync->applyTrackRating(reopened.client()->snapshot().queue.tracks.at(0), Rating::unset, u"queue"_s);
    QTRY_VERIFY(!sync->hasPendingEdits());
    QVERIFY2(!reopened.window()->statusBar()->currentMessage().contains(u"could not be saved"_s),
             qPrintable(reopened.window()->statusBar()->currentMessage()));
    QVERIFY(reopened.drain());
    QTRY_VERIFY([&] {
        const auto rows = cachedSavedTracks();
        return rows.size() == 12 && rows.at(0).effectiveRating0To100 == Rating::unset && rows.at(0).hasUserRating;
    }());
    QCOMPARE(table->model()->index(0, 5).data().toInt(), Rating::unset);

    // Direct EditAnnotation on an unavailable occurrence invalidates and refreshes cached snapshots and UI.
    {
        QObject req;
        std::optional<QString> directAnnotationError;
        reopened.client()->post([subject = editionB.recording2, receiver = QPointer(&req),
                                 &directAnnotationError](AppCore &runtime) {
            runtime.ratingSyncService()->editPersonalAnnotation(subject, {}, 80, {},
                [receiver, &directAnnotationError](QString, std::vector<std::string>, QString error) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [&directAnnotationError, error = std::move(error)]() mutable {
                        directAnnotationError = std::move(error);
                    }, Qt::QueuedConnection);
                });
        });
        QTRY_VERIFY(directAnnotationError.has_value());
        QVERIFY2(directAnnotationError->isEmpty(), qPrintable(*directAnnotationError));
    }
    QTRY_VERIFY([&] {
        const auto rows = cachedSavedTracks();
        return rows.size() == 12
            && rows.at(3).effectiveRating0To100 == 80 && rows.at(3).hasUserRating
            && rows.at(5).effectiveRating0To100 == 80 && rows.at(5).hasUserRating;
    }());
    QTRY_COMPARE(table->model()->index(3, 5).data().toInt(), 80);
    QTRY_COMPARE(table->model()->index(5, 5).data().toInt(), 80);

    // Scanning within an unchanged source root refreshes saved queue availability automatically.
    QVERIFY(writeRatedFlac(missingPath, mbidB, "Missing File", "1/2", "2/2", "50"));
    QVERIFY(awaitScan(reopened, root));
    QTRY_VERIFY([&] {
        const auto rows = cachedSavedTracks();
        return rows.size() == 12 && !rows.at(3).missing && rows.at(3).path == missingPath;
    }());
    QTRY_COMPARE(table->model()->index(3, 0).data().toString(), u"4"_s);
    QCOMPARE(table->model()->index(3, 5).data().toInt(), 80);

    QVERIFY(QFile::remove(missingPath));
    QVERIFY(awaitScan(reopened, root));
    QTRY_VERIFY([&] {
        const auto rows = cachedSavedTracks();
        return rows.size() == 12 && rows.at(3).missing;
    }());
    QTRY_COMPARE(table->model()->index(3, 0).data().toString(), u"×"_s);

    QVERIFY(reopened.shutdown());
}

void LocalFileExplorerTest::optimisticCoalescedRatingUx()
{
    using domain::PersonalState;
    using domain::Preference;

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] {
        qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        pauseRatingWrite = false;
        ratingWriteRelease.release(4);
        sqlite3_cancel_auto_extension(instrument);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    while (ratingWriteEntered.tryAcquire()) {}
    while (ratingWriteRelease.tryAcquire()) {}
    sqlite3_auto_extension(instrument);

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    EditionFixture edition;
    const auto a = media.filePath(u"01-alpha.wav"_s);
    const auto b = media.filePath(u"02-beta.wav"_s);
    edition.firstCopies = {a};
    edition.second = b;
    constexpr auto mbid = "9b2a115e-82b1-4b88-90b5-1f9f0e61c710";
    QVERIFY(taggedAudio(a, mbid, "Same opening", "1/1", "1/2"));
    QVERIFY(taggedAudio(b, mbid, "Second medium", "1/1", "2/2"));
    QVERIFY(seedEditions(stores.profile(), generation, media.path(), {edition}));

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture setup(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(setup.start({}, 10000, &generation), qPrintable(setup.startupError()));
        setup.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(media.path())));
        });
        QVERIFY(setup.drain());
        QVERIFY(awaitScan(setup, media.path()));
        QVERIFY(setup.shutdown());
    }

    const auto first = edition.recording1.toStdString();
    const auto second = edition.recording2.toStdString();
    const auto held = [&](const std::string &subject) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto install = core->installation();
        const std::array subjects{subject};
        auto view = core->personalViews(install->listener, subjects);
        return std::move(view->front());
    };
    const auto coreFile = QDir(stores.profile().data).filePath(
        u"generations/%1/core.sqlite"_s.arg(QString::fromStdString(generation.text())));
    const auto countAnnotations = [&](const std::string &subject, const char *kind) -> int {
        sqlite3 *db = nullptr;
        if (sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            return -1;
        }
        const QScopeGuard closeDb([db] { sqlite3_close(db); });
        sqlite3_stmt *stmt = nullptr;
        const char *sql =
            "SELECT COUNT(*) FROM annotation a "
            "JOIN annotation_key k ON k.k = a.k "
            "JOIN identity s ON s.rid = k.subject_rid "
            "WHERE s.public_id = ?1 AND k.kind = ?2";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
        const QScopeGuard closeStmt([stmt] { sqlite3_finalize(stmt); });
        sqlite3_bind_text(stmt, 1, subject.c_str(), static_cast<int>(subject.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_STATIC);
        return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    };
    const auto countRatingIntents = [&]() -> int {
        sqlite3 *db = nullptr;
        if (sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            return -1;
        }
        const QScopeGuard closeDb([db] { sqlite3_close(db); });
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM ops_rating_intent", -1, &stmt, nullptr) != SQLITE_OK) return -1;
        const QScopeGuard closeStmt([stmt] { sqlite3_finalize(stmt); });
        return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    };
    const auto starPoint = [](int score) {
        return QPoint(10 + (score / 10 - 1) * 9, 11);
    };

    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        desktop.window()->resize(1160, 760);
        desktop.window()->activateWindow();

        auto *sync = desktop.window()->findChild<RatingSyncController *>();
        auto *table = desktop.window()->findChild<TrackTable *>();
        auto *grid = desktop.window()->findChild<AlbumGrid *>();
        auto *queue = desktop.window()->findChild<QueueTable *>();
        auto *strip = desktop.window()->findChild<QWidget *>(u"playerRating"_s);
        auto *heart = desktop.window()->findChild<QToolButton *>(u"playerPreference"_s);
        auto *clearDislike = desktop.window()->findChild<QToolButton *>(u"playerClearDislike"_s);
        QVERIFY(sync && table && grid && queue && strip && heart && clearDislike);
        auto *queueRows = queue->findChild<QTableView *>();
        QVERIFY(queueRows);

        QTRY_COMPARE(grid->rowCount(), 1);
        grid->setCurrentRow(0);
        grid->activateCurrentAlbum();
        QTRY_COMPARE(table->rowCount(), 2);
        const Track trackA = panelTrack(table, 0);
        const Track trackB = panelTrack(table, 1);
        QVERIFY(trackA.localFile && trackB.localFile);

        // Create and populate a Core playlist containing track A so PlaylistView updates are observed too.
        QString playlistId;
        {
            QObject context;
            PlaylistItem item;
            item.recordingId = edition.recording1;
            item.boundSourceId = trackA.localFile->id;
            item.titleSnapshot = trackA.title;
            QString error;
            desktop.client()->submitPlaylist(&context, {domain::CreatePlaylist{.name = "Optimistic Check",
                .description = {}, .occurrences = {LocalCatalogue::playlistInput(item)}}},
                [&](QString id, QStringList, QString failure) { playlistId = id; error = failure; });
            QTRY_VERIFY(!playlistId.isEmpty() || !error.isEmpty());
            QVERIFY2(error.isEmpty(), qPrintable(error));
        }
        QVERIFY(triggerShortcut(desktop.window(), u"3"_s));
        auto *playlistView = desktop.window()->findChild<PlaylistView *>();
        QVERIFY(playlistView);
        playlistView->selectCoreOccurrence(playlistId, {});
        QTRY_COMPARE(playlistView->corePlaylistId(playlistView->currentPlaylistId()), playlistId);
        auto *playlistTable = playlistView->findChild<QTableView *>(u"PlaylistItemTable"_s);
        QVERIFY(playlistTable);
        QTRY_COMPARE(playlistTable->model()->rowCount(), 1);
        QVERIFY(triggerShortcut(desktop.window(), u"2"_s));

        // Queue and play track A.
        desktop.client()->post([tracks = QVector{trackA, trackB}](AppCore &core) {
            core.player()->resetQueue(tracks);
            core.player()->playAt(0, false, true);
        });
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, a);
        QTRY_VERIFY(heart->isVisible());
        QTRY_COMPARE(queueRows->model()->rowCount(), 2);

        sync->setEditDebounceMs(220);

        // 1. Immediate optimistic UI across PlayerBar, TrackTable, QueueTable, and PlaylistView before commit.
        QCOMPARE(countAnnotations(first, "rating/1"), 0);
        QCOMPARE(countRatingIntents(), 0);
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(100));
        QVERIFY2(strip->toolTip().contains(u"100/100"_s), qPrintable(strip->toolTip()));
        QCOMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"100/100"_s);
        QCOMPARE(queueRows->model()->index(0, 3).data(Qt::ToolTipRole).toString(), u"100/100"_s);
        QCOMPARE(playlistTable->model()->index(0, 5).data().toInt(), 100);
        QVERIFY(sync->hasPendingEdits());
        QCOMPARE(countAnnotations(first, "rating/1"), 0);

        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(100));
        QCOMPARE(countAnnotations(first, "rating/1"), 1);
        QCOMPARE(countRatingIntents(), 1);

        // 2. 5 -> 4 -> 5 before debounce expires is a true no-op (0 Core writes, 0 rating intents).
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(80));
        QVERIFY2(strip->toolTip().contains(u"80/100"_s), qPrintable(strip->toolTip()));
        QCOMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"80/100"_s);
        QCOMPARE(queueRows->model()->index(0, 3).data(Qt::ToolTipRole).toString(), u"80/100"_s);
        QCOMPARE(playlistTable->model()->index(0, 5).data().toInt(), 80);
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(100));
        QVERIFY2(strip->toolTip().contains(u"100/100"_s), qPrintable(strip->toolTip()));
        QCOMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"100/100"_s);
        QCOMPARE(playlistTable->model()->index(0, 5).data().toInt(), 100);
        QVERIFY(!sync->hasPendingEdits());
        QTest::qWait(320);
        QVERIFY(desktop.drain());
        QCOMPARE(countAnnotations(first, "rating/1"), 1);
        QCOMPARE(countRatingIntents(), 1);

        // 3. 5 -> 3 -> 4 before debounce expires coalesces to exactly 1 Core write and 1 intent.
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(60));
        QVERIFY2(strip->toolTip().contains(u"60/100"_s), qPrintable(strip->toolTip()));
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(80));
        QVERIFY2(strip->toolTip().contains(u"80/100"_s), qPrintable(strip->toolTip()));
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(80));
        QCOMPARE(countAnnotations(first, "rating/1"), 2);
        QCOMPARE(countRatingIntents(), 2);

        // 4. Preference optimistic UI: Like -> Clear before debounce is a no-op; Like -> Dislike coalesces to 1 write.
        QCOMPARE(countAnnotations(first, "preference/1"), 0);
        QTest::mouseClick(heart, Qt::LeftButton);
        QCOMPARE(heart->accessibleName(), u"Clear like"_s);
        QVERIFY(sync->hasPendingEdits());
        QCOMPARE(countAnnotations(first, "preference/1"), 0);
        QTest::mouseClick(heart, Qt::LeftButton);
        QCOMPARE(heart->accessibleName(), u"Like"_s);
        QVERIFY(!sync->hasPendingEdits());
        QTest::qWait(320);
        QVERIFY(desktop.drain());
        QCOMPARE(countAnnotations(first, "preference/1"), 0);

        QTest::mouseClick(heart, Qt::LeftButton);
        QCOMPARE(heart->accessibleName(), u"Clear like"_s);
        {
            bool picked = false;
            QTimer pick;
            pick.setInterval(10);
            QObject::connect(&pick, &QTimer::timeout, heart, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                for (auto *action : menu->actions()) {
                    if (action->text() != u"Dislike"_s) continue;
                    pick.stop();
                    action->trigger();
                    picked = true;
                    menu->close();
                    return;
                }
            });
            QTimer::singleShot(3000, heart, [] {
                if (auto *menu = QApplication::activePopupWidget()) menu->close();
            });
            pick.start();
            heart->showMenu();
            QVERIFY(picked);
        }
        QVERIFY(clearDislike->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_VERIFY(held(first).preference.value == Preference::Dislike);
        QCOMPARE(countAnnotations(first, "preference/1"), 1);

        // 5. Release rating optimistic update on AlbumGrid.
        sync->applyReleaseRating(edition.release, 70);
        QVERIFY2(grid->model()->index(0, 0).data(Qt::ToolTipRole).toString().contains(u"70/100"_s),
            qPrintable(grid->model()->index(0, 0).data(Qt::ToolTipRole).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_COMPARE(held(edition.release.toStdString()).active.score, std::optional<unsigned>(70));

        // 6. In-flight chaining:
        //    6a) 80 -> 40 in flight; while in flight click 60 then 40 -> 0 follow-up commits.
        sync->setEditDebounceMs(0);
        const int beforeInFlightA = countAnnotations(first, "rating/1");
        pauseRatingWrite = true;
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(40));
        QVERIFY(ratingWriteEntered.tryAcquire(1, 5000));
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(60));
        QVERIFY2(strip->toolTip().contains(u"60/100"_s), qPrintable(strip->toolTip()));
        QCOMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"60/100"_s);
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(40));
        QVERIFY2(strip->toolTip().contains(u"40/100"_s), qPrintable(strip->toolTip()));
        QCOMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"40/100"_s);
        ratingWriteRelease.release();
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(40));
        QVERIFY(desktop.drain());
        QCOMPARE(countAnnotations(first, "rating/1"), beforeInFlightA + 1);

        //    6b) 40 -> 80 in flight; while in flight click 60 -> chains 1 follow-up 80 -> 60 without flashing 80.
        struct FlashGuard final : QObject {
            QWidget *target = nullptr;
            bool sawStale = false;
            bool eventFilter(QObject *obj, QEvent *event) override
            {
                if (obj == target && event->type() == QEvent::ToolTipChange
                    && target->toolTip().contains(u"80/100"_s)) {
                    sawStale = true;
                }
                return false;
            }
        } flashGuard;
        flashGuard.target = strip;
        const int beforeInFlightB = countAnnotations(first, "rating/1");
        desktop.window()->statusBar()->clearMessage();
        pauseRatingWrite = true;
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(80));
        QVERIFY(ratingWriteEntered.tryAcquire(1, 5000));
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(60));
        QVERIFY2(strip->toolTip().contains(u"60/100"_s), qPrintable(strip->toolTip()));
        strip->installEventFilter(&flashGuard);
        ratingWriteRelease.release();
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        strip->removeEventFilter(&flashGuard);
        QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(60));
        QVERIFY(!flashGuard.sawStale);
        QVERIFY2(strip->toolTip().contains(u"60/100"_s), qPrintable(strip->toolTip()));
        QCOMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"60/100"_s);
        QCOMPARE(queueRows->model()->index(0, 3).data(Qt::ToolTipRole).toString(), u"60/100"_s);
        QCOMPARE(playlistTable->model()->index(0, 5).data().toInt(), 60);
        QCOMPARE(countAnnotations(first, "rating/1"), beforeInFlightB + 2);
        QVERIFY2(desktop.window()->statusBar()->currentMessage().isEmpty(),
            qPrintable(desktop.window()->statusBar()->currentMessage()));

        // 7. Survive track switch (with optimistic overlay) and queue clearing during debounce & in-flight.
        sync->setEditDebounceMs(600);
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(100));
        QTest::mouseClick(heart, Qt::LeftButton);
        QVERIFY(strip->toolTip().contains(u"100/100"_s));
        QCOMPARE(heart->accessibleName(), u"Clear like"_s);
        desktop.client()->player()->playAt(1, false, true);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, b);
        desktop.client()->player()->playAt(0, false, true);
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, a);
        QTRY_VERIFY(strip->toolTip().contains(u"100/100"_s));
        QCOMPARE(heart->accessibleName(), u"Clear like"_s);
        desktop.client()->player()->resetQueue({});
        QTRY_VERIFY(desktop.client()->snapshot().queue.tracks.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(100));
        QTRY_VERIFY(held(first).preference.value == Preference::Like);
        QVERIFY2(desktop.window()->statusBar()->currentMessage().isEmpty(),
            qPrintable(desktop.window()->statusBar()->currentMessage()));

        // Also clear queue while an edit is already in flight.
        desktop.client()->post([tracks = QVector{trackA, trackB}](AppCore &core) {
            core.player()->resetQueue(tracks);
            core.player()->playAt(0, false, true);
        });
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, a);
        QTRY_VERIFY(strip->toolTip().contains(u"100/100"_s));
        sync->setEditDebounceMs(0);
        pauseRatingWrite = true;
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(20));
        QVERIFY(ratingWriteEntered.tryAcquire(1, 5000));
        desktop.client()->player()->resetQueue({});
        QTRY_VERIFY(desktop.client()->snapshot().queue.tracks.isEmpty());
        ratingWriteRelease.release();
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
        QTRY_COMPARE(held(first).active.score, std::optional<unsigned>(20));
        QVERIFY2(desktop.window()->statusBar()->currentMessage().isEmpty(),
            qPrintable(desktop.window()->statusBar()->currentMessage()));

        // 8. Shutdown flush: rate track B with a 5s debounce and immediately shut down -> durably committed.
        desktop.client()->post([tracks = QVector{trackA, trackB}](AppCore &core) {
            core.player()->resetQueue(tracks);
            core.player()->playAt(1, false, true);
        });
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, b);
        QTRY_VERIFY(heart->isVisible());
        sync->setEditDebounceMs(5000);
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(90));
        QVERIFY(strip->toolTip().contains(u"90/100"_s));
        QCOMPARE(held(second).active.state, PersonalState::Unobserved);
        QVERIFY(desktop.shutdown());
    }
    QCOMPARE(held(second).active.score, std::optional<unsigned>(90));

    // 9. Graceful rollback on genuine error (externally modified file) across all visible views.
    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        desktop.window()->resize(1160, 760);
        desktop.window()->activateWindow();

        auto *sync = desktop.window()->findChild<RatingSyncController *>();
        auto *table = desktop.window()->findChild<TrackTable *>();
        auto *grid = desktop.window()->findChild<AlbumGrid *>();
        auto *queue = desktop.window()->findChild<QueueTable *>();
        auto *strip = desktop.window()->findChild<QWidget *>(u"playerRating"_s);
        QVERIFY(sync && table && grid && queue && strip);
        auto *queueRows = queue->findChild<QTableView *>();
        QVERIFY(queueRows);

        QTRY_COMPARE(grid->rowCount(), 1);
        grid->setCurrentRow(0);
        grid->activateCurrentAlbum();
        QTRY_COMPARE(table->rowCount(), 2);
        const int rowB = panelTrack(table, 0).path == b ? 0 : 1;
        QCOMPARE(panelTrack(table, rowB).path, b);
        const QVector tracks{panelTrack(table, 1 - rowB), panelTrack(table, rowB)};
        desktop.client()->post([tracks](AppCore &core) {
            core.player()->resetQueue(tracks);
            core.player()->playAt(1, false, true);
        });
        QTRY_COMPARE(desktop.client()->player()->currentTrack().path, b);
        QTRY_VERIFY(strip->toolTip().contains(u"90/100"_s));
        QTRY_COMPARE(table->model()->index(rowB, 0).data(Qt::ToolTipRole).toString(), u"90/100"_s);
        QTRY_COMPARE(queueRows->model()->index(1, 3).data(Qt::ToolTipRole).toString(), u"90/100"_s);

        sync->setEditDebounceMs(40);
        QVERIFY(retagAudio(b, "Modified after selection"));
        desktop.window()->statusBar()->clearMessage();
        QTest::mouseClick(strip, Qt::LeftButton, Qt::NoModifier, starPoint(30));
        QVERIFY(strip->toolTip().contains(u"30/100"_s));
        QCOMPARE(table->model()->index(rowB, 0).data(Qt::ToolTipRole).toString(), u"30/100"_s);
        QCOMPARE(queueRows->model()->index(1, 3).data(Qt::ToolTipRole).toString(), u"30/100"_s);

        QTRY_VERIFY_WITH_TIMEOUT(
            desktop.window()->statusBar()->currentMessage().contains(u"selected file changed"_s, Qt::CaseInsensitive),
            5000);
        const QString errorMsg = desktop.window()->statusBar()->currentMessage();
        QVERIFY2(!errorMsg.contains(u"Generation command queue is full"_s, Qt::CaseInsensitive), qPrintable(errorMsg));
        QVERIFY2(!errorMsg.contains(QChar(0x2014)), qPrintable(errorMsg));
        QTRY_VERIFY(strip->toolTip().contains(u"90/100"_s));
        QCOMPARE(table->model()->index(rowB, 0).data(Qt::ToolTipRole).toString(), u"90/100"_s);
        QCOMPARE(queueRows->model()->index(1, 3).data(Qt::ToolTipRole).toString(), u"90/100"_s);
        QCOMPARE(held(second).active.score, std::optional<unsigned>(90));
        QVERIFY(desktop.shutdown());
    }
}

void LocalFileExplorerTest::ratingsAfterTagPublishAvoidRebuildsAndStaleErrors()
{
    using domain::PersonalState;
    using domain::RatingIntentState;

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] {
        qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        catalogueTrace.measure = false;
        sqlite3_cancel_auto_extension(instrument);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    sqlite3_auto_extension(instrument);

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    EditionFixture edition;
    const auto a = media.filePath(u"01-published.flac"_s);
    const auto b = media.filePath(u"02-control.flac"_s);
    edition.firstCopies = {a};
    edition.second = b;
    constexpr auto mbid = "42fa6c10-5b8d-44be-a6a8-8b2f0b6c9411";
    QVERIFY(taggedFlac(a, mbid, "Same opening", "1/1", "1/2"));
    QVERIFY(taggedFlac(b, mbid, "Second medium", "1/1", "2/2"));
    QVERIFY(seedEditions(stores.profile(), generation, media.path(), {edition}));

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture setup(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(setup.start({}, 10000, &generation), qPrintable(setup.startupError()));
        setup.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(media.path())));
        });
        QVERIFY(setup.drain());
        QVERIFY(awaitScan(setup, media.path()));
        QVERIFY(setup.shutdown());
    }

    const auto first = edition.recording1.toStdString();
    const auto second = edition.recording2.toStdString();
    const auto held = [&](const std::string &subject) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto install = core->installation();
        const std::array subjects{subject};
        auto view = core->personalViews(install->listener, subjects);
        return std::move(view->front());
    };
    const auto placementVersion = [&](const QString &path) -> std::int64_t {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto sel = core ? core->ratingSelection(QFile::encodeName(path).toStdString())
                              : domain::CoreResult<std::optional<domain::RatingSelection>>(std::unexpected(core.error()));
        return (sel && *sel) ? (*sel)->version : -1;
    };
    const auto catalogueRevision = [&]() -> std::int64_t {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto rev = core ? core->localCatalogueRevision()
                              : domain::CoreResult<domain::LocalCatalogueRevision>(std::unexpected(core.error()));
        return rev ? rev->revision : -1;
    };
    const auto latestIntentState = [&](const std::string &subject) -> std::optional<RatingIntentState> {
        const auto view = held(subject);
        if (view.ratings.heads.empty() || !view.ratings.heads.front().edit) return std::nullopt;
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto rows = core->ratingIntents(*view.ratings.heads.front().edit);
        if (!rows || rows->empty()) return std::nullopt;
        return rows->front().target.state;
    };

    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    desktop.showWindow();
    desktop.window()->resize(1160, 760);
    desktop.window()->activateWindow();

    auto *sync = desktop.window()->findChild<RatingSyncController *>();
    auto *table = desktop.window()->findChild<TrackTable *>();
    auto *grid = desktop.window()->findChild<AlbumGrid *>();
    QVERIFY(sync && table && grid);
    QTRY_COMPARE(grid->rowCount(), 1);
    grid->setCurrentRow(0);
    grid->activateCurrentAlbum();
    QTRY_COMPARE(table->rowCount(), 2);

    // Snapshot tracks BEFORE any rating tag publication advances placementVersion.
    const Track prePublishA = panelTrack(table, 0);
    const Track prePublishB = panelTrack(table, 1);
    QCOMPARE(prePublishA.path, a);
    QCOMPARE(prePublishB.path, b);
    const std::int64_t initialVersionA = placementVersion(a);
    QVERIFY(initialVersionA >= 0);

    int catalogueSignals = 0;
    QObject::connect(desktop.client(), &CoreClient::localCatalogueChanged, desktop.window(), [&] {
        ++catalogueSignals;
    });
    const std::int64_t beforeRev = catalogueRevision();
    QVERIFY(beforeRev >= 0);
    catalogueTrace.enumerations = 0;
    catalogueTrace.measure = true;

    sync->setEditDebounceMs(0);
    desktop.window()->statusBar()->clearMessage();

    // 1. Rate track A -> wait for CoreRatingWorker to publish FLAC rating tag (advancing placementVersion).
    sync->applyTrackRating(prePublishA, 80, u"track_table"_s);
    QTRY_COMPARE_WITH_TIMEOUT(held(first).active.score, std::optional<unsigned>(80), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(latestIntentState(first), std::optional<RatingIntentState>(RatingIntentState::Published), 10000);
    const std::int64_t afterFirstPublish = placementVersion(a);
    QVERIFY2(afterFirstPublish > initialVersionA, "Tag publication should advance placement version");

    // 2. Rate track A again using the STILL pre-publish Track snapshot -> succeeds and publishes cleanly.
    sync->applyTrackRating(prePublishA, 60, u"track_table"_s);
    QTRY_COMPARE_WITH_TIMEOUT(held(first).active.score, std::optional<unsigned>(60), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(latestIntentState(first), std::optional<RatingIntentState>(RatingIntentState::Published), 10000);
    const std::int64_t afterSecondPublish = placementVersion(a);
    QVERIFY(afterSecondPublish > afterFirstPublish);

    // 3. Play & Queue using the STILL pre-publish Track snapshot -> zero stale-file refusal, zero browse rebuilds.
    emit table->trackActivated(prePublishA);
    QTRY_COMPARE_WITH_TIMEOUT(desktop.client()->player()->currentTrack().path, a, 5000);
    emit table->addToQueueRequested({prePublishA});
    QTRY_VERIFY_WITH_TIMEOUT(desktop.client()->snapshot().queue.tracks.size() >= 2, 5000);
    QVERIFY2(!desktop.window()->statusBar()->currentMessage().contains(u"files have changed"_s, Qt::CaseInsensitive),
        qPrintable(desktop.window()->statusBar()->currentMessage()));
    QCOMPARE(catalogueSignals, 0);
    QCOMPARE(catalogueRevision(), beforeRev);
    QCOMPARE(catalogueTrace.enumerations.load(), 0);

    // 4. Re-browsing the album still shows the published track with updated rating and zero browse rebuilds.
    grid->activateCurrentAlbum();
    QTRY_COMPARE(table->rowCount(), 2);
    QTRY_COMPARE(table->model()->index(0, 0).data(Qt::ToolTipRole).toString(), u"60/100"_s);
    QCOMPARE(catalogueTrace.enumerations.load(), 0);

    // 5. Negative control: externally modifying track B without scanning MUST still refuse Play and Rating.
    QVERIFY(retagAudio(b, "Externally modified FLAC"));
    desktop.window()->statusBar()->clearMessage();
    emit table->trackActivated(prePublishB);
    QTRY_VERIFY_WITH_TIMEOUT(
        desktop.window()->statusBar()->currentMessage().contains(u"files have changed"_s, Qt::CaseInsensitive),
        5000);
    QCOMPARE(desktop.client()->player()->currentTrack().path, a);

    desktop.window()->statusBar()->clearMessage();
    sync->applyTrackRating(prePublishB, 40, u"track_table"_s);
    QTRY_VERIFY_WITH_TIMEOUT(
        desktop.window()->statusBar()->currentMessage().contains(u"selected file changed"_s, Qt::CaseInsensitive),
        5000);
    QCOMPARE(held(second).active.state, PersonalState::Unobserved);

    // 6. Concurrent readPair queuing + Core-only rating commit while readPair is blocked.
    {
        auto entered = std::make_shared<QSemaphore>(0);
        auto release = std::make_shared<QSemaphore>(0);
        const QScopeGuard unblockPair([release] { release->release(4); });
        auto blockedDone = std::make_shared<std::atomic_bool>(false);
        auto queuedOk = std::make_shared<std::atomic_int>(0);
        auto queuedFailed = std::make_shared<std::atomic_int>(0);

        desktop.client()->post([entered, release, blockedDone, queuedOk, queuedFailed](AppCore &core) {
            auto hold = core.m_catalogueOwner->readPair(&core,
                [entered, release](const domain::PairedRead &, const std::function<bool()> &) -> domain::CoreResult<void> {
                    entered->release();
                    (void)release->tryAcquire(1, 10000);
                    return {};
                },
                [blockedDone](domain::CoreResult<domain::PairedCut> result) {
                    if (result) blockedDone->store(true);
                });
            QVERIFY2(hold.has_value(), hold ? "" : hold.error().detail.c_str());

            for (int i = 0; i < 5; ++i) {
                auto queued = core.m_catalogueOwner->readPair(&core,
                    [](const domain::PairedRead &, const std::function<bool()> &) -> domain::CoreResult<void> {
                        return {};
                    },
                    [queuedOk, queuedFailed](domain::CoreResult<domain::PairedCut> result) {
                        if (result) ++(*queuedOk);
                        else ++(*queuedFailed);
                    });
                if (!queued) ++(*queuedFailed);
            }
        });
        QVERIFY(entered->tryAcquire(1, 5000));

        // Fire rapid ratings while readPair is STILL held: commits via Core-only read without touching readPair.
        sync->setEditDebounceMs(40);
        desktop.window()->statusBar()->clearMessage();
        sync->applyTrackRating(prePublishA, 100, u"track_table"_s);
        sync->applyTrackRating(prePublishA, 70, u"track_table"_s);
        QTRY_COMPARE_WITH_TIMEOUT(held(first).active.score, std::optional<unsigned>(70), 5000);
        QVERIFY2(desktop.window()->statusBar()->currentMessage().isEmpty(),
            qPrintable(desktop.window()->statusBar()->currentMessage()));

        release->release();
        QTRY_VERIFY_WITH_TIMEOUT(blockedDone->load() && queuedOk->load() == 5, 5000);
        QCOMPARE(queuedFailed->load(), 0);
    }

    // 7. Rapid track flag toggles (false -> true -> false -> true): immediate optimistic UI + clean Core convergence.
    auto *queue = desktop.window()->findChild<QueueTable *>();
    QVERIFY(queue);
    auto *queueRows = queue->findChild<QTableView *>();
    QVERIFY(queueRows);
    QTRY_VERIFY(queueRows->model()->rowCount() >= 1);
    const auto triggerAndInspectFlag = [](QAbstractItemView *view, int row, const QString &label, bool click) {
        QRect rect;
        for (int col = 0; col < view->model()->columnCount() && !rect.isValid(); ++col)
            rect = view->visualRect(view->model()->index(row, col));
        const auto checked = std::make_shared<bool>(false);
        QTimer::singleShot(0, view, [checked, label, click] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions()) {
                if (action->text() != label) continue;
                if (click) action->trigger();
                *checked = action->isChecked();
                break;
            }
            menu->close();
        });
        view->customContextMenuRequested(rect.center());
        return *checked;
    };
    QVERIFY(triggerAndInspectFlag(queueRows, 0, u"Never play on radio"_s, true));
    QVERIFY(triggerAndInspectFlag(queueRows, 0, u"Never play on radio"_s, false));
    QVERIFY(!triggerAndInspectFlag(queueRows, 0, u"Never play on radio"_s, true));
    QVERIFY(!triggerAndInspectFlag(queueRows, 0, u"Never play on radio"_s, false));
    QVERIFY(triggerAndInspectFlag(queueRows, 0, u"Never play on radio"_s, true));
    QVERIFY(triggerAndInspectFlag(queueRows, 0, u"Never play on radio"_s, false));
    QTRY_VERIFY_WITH_TIMEOUT(
        radioQuery(desktop, [a](AppCore &core) { return core.trackFlag(a, u"never_radio"_s); }),
        5000);

    // 8. Negative control after rescan: externally retagging and rescanning track B
    // advances placementVersion WITHOUT a rating-publication witness chain, so the
    // pre-rescan snapshot must still be rejected by personalAnnotations and playback.
    QVERIFY(awaitScan(desktop, media.path()));
    QVERIFY(placementVersion(b) > initialVersionA);
    {
        auto reader = desktop.reader();
        QVERIFY(reader);
        auto annotationDone = std::make_shared<bool>(false);
        auto annotationOk = std::make_shared<bool>(true);
        QObject probe;
        reader->personalAnnotations(&probe, 1, {}, prePublishB,
            [annotationDone, annotationOk](Async::Result<LibraryReader::PersonalAnnotations> res) {
                *annotationOk = res.ok();
                *annotationDone = true;
            });
        QTRY_VERIFY_WITH_TIMEOUT(*annotationDone, 5000);
        QVERIFY2(!*annotationOk, "Rescanned external replacement must not satisfy personalAnnotations for stale snapshot");

        // Also verify QueueSession::corePlaybackPath rejects a file-only stale snapshot after rescan.
        Track fileOnlyB = prePublishB;
        fileOnlyB.localCatalogue.reset();
        fileOnlyB.queueOccurrenceBody.clear();
        fileOnlyB.queueOccurrenceId.clear();
        QString playbackPath;
        desktop.client()->post([fileOnlyB, &playbackPath](AppCore &core) {
            playbackPath = core.queueSession()->corePlaybackPath(fileOnlyB);
        });
        QVERIFY(desktop.drain());
        QVERIFY2(playbackPath.isEmpty(), qPrintable(playbackPath));
    }

    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::bootAndBrowsePerformanceRegressions()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media, legacyDir;
    QVERIFY(state.isValid() && media.isValid() && legacyDir.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    // 1. Legacy scrobble-settings cache: witness-validated hit skips scratch copy,
    //    and both -wal and main-DB mutations or unsafe cache permissions invalidate it.
    {
        const QString legacyLib = legacyDir.filePath(u"library.sqlite"_s);
        const QString validScratch = legacyDir.filePath(u"scratch"_s);
        const QString blockedScratch = legacyDir.filePath(u"blocked-scratch"_s);
        const QString cacheDir = legacyDir.filePath(u"state"_s);
        const QString cachePath = QDir(cacheDir).filePath(u".legacy-scrobble-settings.cache"_s);
        QVERIFY(::mkdir(QFile::encodeName(cacheDir).constData(), 0700) == 0);
        {
            QFile blocker(blockedScratch);
            QVERIFY(blocker.open(QIODevice::WriteOnly));
            blocker.write("not a directory");
        }
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(legacyLib).constData(), &raw,
                SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr), SQLITE_OK);
            const QScopeGuard closeRaw([&] { sqlite3_close(raw); });
            QCOMPARE(sqlite3_exec(raw,
                "CREATE TABLE app_settings(key TEXT PRIMARY KEY, value TEXT, updated_at TEXT);"
                "INSERT INTO app_settings VALUES('lastfm.sessionKey','base-token','2026-01-01');"
                "INSERT INTO app_settings VALUES('scrobble.destination.alpha.token','dest-v1','2026-01-01');",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        const auto writeUncheckpointedWal = [&](const QString &key, const QString &val) {
            QProcess py;
            py.start(u"python3"_s, {u"-c"_s,
                u"import os, sqlite3, sys\n"
                "db = sqlite3.connect(sys.argv[1])\n"
                "db.execute('PRAGMA journal_mode=WAL')\n"
                "db.execute('PRAGMA wal_autocheckpoint=0')\n"
                "db.execute('UPDATE app_settings SET value=? WHERE key=?', (sys.argv[3], sys.argv[2]))\n"
                "db.commit()\n"
                "os._exit(0)\n"_s,
                legacyLib, key, val});
            return py.waitForFinished(10000) && py.exitCode() == 0;
        };
        QVERIFY(writeUncheckpointedWal(u"lastfm.sessionKey"_s, u"wal-token-1"_s));
        QVERIFY(QFileInfo(legacyLib + u"-wal"_s).size() > 0);

        const auto first = LegacySource::readOriginalScrobbleSettings(legacyLib, validScratch, cachePath);
        QCOMPARE(first.value(u"lastfm.sessionKey"_s), u"wal-token-1"_s);
        QCOMPARE(first.value(u"scrobble.destination.alpha.token"_s), u"dest-v1"_s);
        struct stat cacheInfo {};
        QCOMPARE(::lstat(QFile::encodeName(cachePath).constData(), &cacheInfo), 0);
        QCOMPARE(static_cast<int>(cacheInfo.st_mode & 07777), 0600);

        // Cache hit must bypass scratch creation completely (blockedScratch would fail if touched).
        const auto hit = LegacySource::readOriginalScrobbleSettings(legacyLib, blockedScratch, cachePath);
        QCOMPARE(hit, first);

        // Modifying only -wal must invalidate the cache.
        QVERIFY(writeUncheckpointedWal(u"lastfm.sessionKey"_s, u"wal-token-2"_s));
        bool refusedOnMiss = false;
        try {
            (void)LegacySource::readOriginalScrobbleSettings(legacyLib, blockedScratch, cachePath);
        } catch (const StartupStorage::Failure &) {
            refusedOnMiss = true;
        }
        QVERIFY2(refusedOnMiss, "Cache should miss after -wal modification and attempt scratch copy");

        const auto refreshed = LegacySource::readOriginalScrobbleSettings(legacyLib, validScratch, cachePath);
        QCOMPARE(refreshed.value(u"lastfm.sessionKey"_s), u"wal-token-2"_s);
        QCOMPARE(LegacySource::readOriginalScrobbleSettings(legacyLib, blockedScratch, cachePath), refreshed);

        // Overly permissive cache mode must be ignored and repaired to 0600.
        QCOMPARE(::chmod(QFile::encodeName(cachePath).constData(), 0644), 0);
        bool refusedUnsafeCache = false;
        try {
            (void)LegacySource::readOriginalScrobbleSettings(legacyLib, blockedScratch, cachePath);
        } catch (const StartupStorage::Failure &) {
            refusedUnsafeCache = true;
        }
        QVERIFY(refusedUnsafeCache);
        QCOMPARE(LegacySource::readOriginalScrobbleSettings(legacyLib, validScratch, cachePath), refreshed);
        QCOMPARE(::lstat(QFile::encodeName(cachePath).constData(), &cacheInfo), 0);
        QCOMPARE(static_cast<int>(cacheInfo.st_mode & 07777), 0600);

        // A FIFO at the cache path must be rejected without blocking and replaced cleanly.
        QCOMPARE(::unlink(QFile::encodeName(cachePath).constData()), 0);
        QCOMPARE(::mkfifo(QFile::encodeName(cachePath).constData(), 0600), 0);
        QElapsedTimer fifoTimer;
        fifoTimer.start();
        bool refusedFifoCache = false;
        try {
            (void)LegacySource::readOriginalScrobbleSettings(legacyLib, blockedScratch, cachePath);
        } catch (const StartupStorage::Failure &) {
            refusedFifoCache = true;
        }
        QVERIFY(refusedFifoCache);
        QVERIFY2(fifoTimer.elapsed() < 5000, "Reading a FIFO cache path blocked");
        QCOMPARE(LegacySource::readOriginalScrobbleSettings(legacyLib, validScratch, cachePath), refreshed);
        QCOMPARE(::lstat(QFile::encodeName(cachePath).constData(), &cacheInfo), 0);
        QVERIFY(S_ISREG(cacheInfo.st_mode));
        QCOMPARE(static_cast<int>(cacheInfo.st_mode & 07777), 0600);

        // Main database mutation (checkpoint + switch out of WAL) must also invalidate the cache.
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(legacyLib).constData(), &raw,
                SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const QScopeGuard closeRaw([&] { sqlite3_close(raw); });
            QCOMPARE(sqlite3_exec(raw,
                "UPDATE app_settings SET value='main-token-3' WHERE key='lastfm.sessionKey';"
                "PRAGMA wal_checkpoint(TRUNCATE); PRAGMA journal_mode=DELETE;",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        QVERIFY(!QFileInfo::exists(legacyLib + u"-wal"_s));
        const auto mainRead = LegacySource::readOriginalScrobbleSettings(legacyLib, validScratch, cachePath);
        QCOMPARE(mainRead.value(u"lastfm.sessionKey"_s), u"main-token-3"_s);
    }

    // 2. Seed a realistic paired Core generation: 20 single-track provisional scanner releases,
    //    2 shared editions with an artist same-as alias, 1 catalogue-metadata/1 override on a
    //    single-track scanner release, and 200 non-present bridged ops_source_group rows.
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto historyPath = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(historyPath);
    const auto corePath = historyPath->corePath();
    const auto root = media.filePath(u"PerfLib"_s);

    QStringList singlePaths;
    constexpr int singleCount = 20;
    for (int i = 0; i < singleCount; ++i) {
        const auto path = root + u"/Singles/Album_%1/01.wav"_s.arg(i, 2, 10, QLatin1Char('0'));
        QVERIFY(taggedAudio(path, "", qPrintable(u"Solo Track %1"_s.arg(i, 2, 10, QLatin1Char('0'))), "1/1", "1/1"));
        const auto native = QFile::encodeName(path);
        TagLib::FileRef ref(native.constData(), false);
        QVERIFY(!ref.isNull());
        auto props = ref.file()->properties();
        const auto artist = u"Solo Artist %1"_s.arg(i, 2, 10, QLatin1Char('0')).toStdString();
        const auto album = u"Solo Album %1"_s.arg(i, 2, 10, QLatin1Char('0')).toStdString();
        props.replace("ARTIST", TagLib::StringList{TagLib::String(artist)});
        props.replace("ALBUMARTIST", TagLib::StringList{TagLib::String(artist)});
        props.replace("ALBUM", TagLib::StringList{TagLib::String(album)});
        QVERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
        singlePaths.push_back(path);
    }
    EditionFixture ed1, ed2;
    ed1.firstCopies = {root + u"/Editions/E1/01.wav"_s};
    ed1.second = root + u"/Editions/E1/02.wav"_s;
    ed2.firstCopies = {root + u"/Editions/E2/01.wav"_s};
    QVERIFY(taggedAudio(ed1.firstCopies.first(), "", "Shared Opening", "1/1", "1/2"));
    QVERIFY(taggedAudio(ed1.second, "", "Shared Closing", "1/1", "2/2"));
    QVERIFY(taggedAudio(ed2.firstCopies.first(), "", "Aliased Opening", "1/1", "1/1"));
    QVERIFY(seedEditions(stores.profile(), generation, root, {ed1, ed2}));
    const auto aliasFrom = std::min(ed1.artist, ed2.artist);
    const auto aliasTo = std::max(ed1.artist, ed2.artist);
    QVERIFY(seedEditions(stores.profile(), generation, root, {},
        FixtureArtistAlias{mintId("link"), aliasFrom, aliasTo, {}}));
    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.client()->post([root](AppCore &core) { QVERIFY(core.database()->saveScanRoot(scanRoot(root))); });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, root));
        QVERIFY(desktop.shutdown());
    }

    // Attach catalogue-metadata/1 override onto singlePaths[0]'s provisional scanner release,
    // and admit 200 non-present bridged recordings into ops_source_group.
    QString overriddenRelease;
    QStringList singleRecordings;
    {
        auto core = domain::CoreStore::open(corePath);
        QVERIFY(core);
        for (const auto &p : singlePaths) {
            const auto rec = core->currentObservedRecordingForPath(QFile::encodeName(p).toStdString());
            QVERIFY(rec && !rec->empty());
            singleRecordings.push_back(QString::fromStdString(*rec));
        }
        const auto firstNative = QFile::encodeName(singlePaths.first()).toStdString();
        QVERIFY(core->visitLocalCatalogue(std::nullopt, [&](domain::LocalCatalogueFile file) {
            if (file.path == firstNative) overriddenRelease = QString::fromStdString(file.observedRelease);
        }, {}));
        QVERIFY2(!overriddenRelease.isEmpty(), "Expected observed release on scanned single");
    }
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY_WITH_TIMEOUT(ready.has_value(), 10000);
        QVERIFY(*ready);
        const QScopeGuard closeOwner([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }, 10000));
        });
        auto core = domain::CoreStore::open(corePath);
        QVERIFY(core);
        const auto install = core->installation();
        QVERIFY(install);
        const auto origin = QString::fromStdString(install->writerOrigin);

        domain::AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        const auto append = [&](md::RecordKind kind, const QJsonObject &body) {
            auto json = QJsonDocument(body).toJson(QJsonDocument::Compact);
            json.append('\n');
            batch.records.push_back({kind, md::buildTwinRecord(json.toStdString())});
        };
        append(md::RecordKind::Evidence, {
            {"id", mintId("evidence")}, {"subject", overriddenRelease},
            {"kind", "catalogue-metadata/1"}, {"origin", origin}, {"at", 10},
            {"method", "observed"}, {"attribution", QJsonObject{}},
            {"value", QJsonObject{
                {"service", "fixture"}, {"item", "album"}, {"key", overriddenRelease},
                {"fields", QJsonObject{{"title", "Catalogue Override Title"}}},
            }},
        });
        for (int i = 0; i < 200; ++i) {
            const auto recId = mintId("recording");
            const auto fileId = mintId("file");
            append(md::RecordKind::Recording, {{"id", recId}, {"title", u"Bridged %1"_s.arg(i)}});
            append(md::RecordKind::File, {{"id", fileId},
                {"locator", u"file:///bridged-missing/track_%1.flac"_s.arg(i)}, {"size", 1024}, {"mtime", 1000}});
            append(md::RecordKind::Link, {{"id", mintId("link")}, {"from", fileId}, {"relation", "file-of"},
                {"to", recId}, {"state", "accepted"}, {"origin", origin}, {"at", 0}, {"supersedes", QJsonArray{}}});
        }
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> reply;
        QObject req;
        QVERIFY(owner.submit(&req,
            domain::CoreCommand{QUuid::createUuid().toString().toStdString(), std::move(batch), {}},
            [&](auto res) { reply = std::move(res); }));
        QTRY_VERIFY_WITH_TIMEOUT(reply.has_value(), 10000);
        QVERIFY2(reply->has_value(), reply->has_value() ? "" : reply->error().detail.c_str());
    }

    // 3. Verify ops_pair_event_state index is used by PairProtocol::start() query plan.
    {
        const auto coreFile = QDir(stores.profile().data).filePath(
            u"generations/%1/core.sqlite"_s.arg(QString::fromStdString(generation.text())));
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        const QScopeGuard closeRaw([&] { sqlite3_close(raw); });
        sqlite3_stmt *stmt = nullptr;
        QCOMPARE(sqlite3_prepare_v2(raw,
            "EXPLAIN QUERY PLAN SELECT seq,effect FROM ops_pair_event WHERE state=0 ORDER BY seq",
            -1, &stmt, nullptr), SQLITE_OK);
        const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
        QString plan;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            plan += QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3))) + u'\n';
        }
        QVERIFY2(plan.contains(u"ops_pair_event_state"_s), qPrintable(plan));
        QVERIFY2(!plan.contains(u"SCAN ops_pair_event"_s), qPrintable(plan));
        QVERIFY2(!plan.contains(u"TEMP B-TREE"_s), qPrintable(plan));
    }

    // 4. Verify makeBrowseIndex parity and absence of N+1 artist-alias / localEdition / bridged scans.
    QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
    const QScopeGuard untrace([] {
        perfTrace.measure = false;
        sqlite3_cancel_auto_extension(instrument);
    });
    {
        auto core = domain::CoreStore::open(corePath);
        QVERIFY(core);
        const auto rev = core->localCatalogueRevision();
        QVERIFY(rev);
        perfTrace.reset();
        perfTrace.measure = true;
        const auto index = LocalCatalogue::makeBrowseIndex(*core, *rev, std::nullopt, true, [] { return false; });
        perfTrace.measure = false;

        qInfo() << "Browse perf (20 singles + 2 editions + 200 bridged): totalCoreSql="
                << perfTrace.coreAll.load()
                << "aliasPoint=" << perfTrace.aliasPointLookups.load()
                << "aliasBulk=" << perfTrace.aliasBulkPreloads.load()
                << "catMetaEvidence=" << perfTrace.catalogueMetadataEvidence.load()
                << "sourceGroupFullScan=" << perfTrace.sourceGroupFullScans.load();

        QCOMPARE(perfTrace.aliasPointLookups.load(), 0);
        QCOMPARE(perfTrace.aliasBulkPreloads.load(), 1);
        QCOMPARE(perfTrace.sourceGroupFullScans.load(), 0);
        // Only the 2 concrete editions + 1 single-track release with catalogue-metadata/1 evidence
        // invoke localEdition/observations (not the other 19 single-track scanner releases).
        QCOMPARE(perfTrace.catalogueMetadataEvidence.load(), 3);

        // Verify parity: 20 single-track artists + 1 merged aliased artist = 21 artists, 22 albums, 23 sources.
        QCOMPARE(index.artists.size(), singleCount + 1);
        bool sawOverride = false;
        int mergedAlbums = 0;
        int totalSources = 0;
        for (const auto &artist : index.artists) {
            if (artist.albums.contains(ed1.release) && artist.albums.contains(ed2.release))
                mergedAlbums = static_cast<int>(artist.albums.size());
        }
        for (const auto &album : index.albums) {
            if (album.display.title == u"Catalogue Override Title"_s) sawOverride = true;
            for (const auto &src : album.sources) {
                QVERIFY(!src.path.startsWith(u"/bridged-missing"_s));
                ++totalSources;
            }
        }
        QVERIFY2(sawOverride, "Expected catalogue-metadata/1 title override on scanner release");
        QCOMPARE(mergedAlbums, 2);
        QCOMPARE(totalSources, singleCount + 3);
    }

    // 5. Verify LibraryReader persistent handle reuse, live visibility across commits,
    //    and clean handle/snapshot teardown allowing immediate same-process owner reopen.
    {
        std::optional<domain::CoreResult<void>> ready;
        auto owner = std::make_unique<domain::DomainCoordinator>(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto result) { ready = std::move(result); });
        auto closeOwner = [&] {
            if (!owner) return;
            bool closed = false;
            owner->close([&] { closed = true; });
            QElapsedTimer timer;
            timer.start();
            while (!closed && timer.elapsed() < 10000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            owner.reset();
        };
        const QScopeGuard cleanupOwner([&] { closeOwner(); });
        QTRY_VERIFY_WITH_TIMEOUT(ready.has_value(), 10000);
        QVERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail.c_str());

        LibraryReader reader({stores.library(), stores.playlists(), stores.history(), stores.features()},
            std::make_shared<const domain::CorePath>(corePath), nullptr);
        bool readerClosed = false;
        auto closeReader = [&] {
            if (readerClosed) return;
            readerClosed = true;
            QSignalSpy stopped(&reader, &LibraryReader::stopped);
            reader.stop();
            QElapsedTimer timer;
            timer.start();
            while (stopped.isEmpty() && timer.elapsed() < 10000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        };
        const QScopeGuard cleanupReader([&] { closeReader(); });
        QObject req;
        Async::Revision rev = 0;
        perfTrace.reset();
        perfTrace.measure = true;

        using Page = LibraryReader::CatalogueQuery::Page;
        for (int round = 0; round < 3; ++round) {
            std::optional<Async::Result<LibraryReader::CatalogueRows>> artists;
            reader.localCatalogue(&req, ++rev, {Page::Artists}, [&](auto r) { artists = std::move(r); });
            QTRY_VERIFY_WITH_TIMEOUT(artists.has_value(), 10000);
            QVERIFY2(artists->ok(), qPrintable(artists->error.message));
            QCOMPARE(artists->value->artists.size(), singleCount + 1);

            const auto firstKey = artists->value->artists.first().browseId;
            std::optional<Async::Result<LibraryReader::CatalogueRows>> albums;
            reader.localCatalogue(&req, ++rev, {Page::Albums, firstKey}, [&](auto r) { albums = std::move(r); });
            QTRY_VERIFY_WITH_TIMEOUT(albums.has_value(), 10000);
            QVERIFY2(albums->ok(), qPrintable(albums->error.message));
        }
        for (int round = 0; round < 4; ++round) {
            std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> pl;
            reader.corePlaylists(&req, ++rev, std::nullopt, false, [&](auto r) { pl = std::move(r); });
            QTRY_VERIFY_WITH_TIMEOUT(pl.has_value(), 10000);
            QVERIFY2(pl->ok(), qPrintable(pl->error.message));
        }
        perfTrace.measure = false;
        qInfo() << "LibraryReader reuse across 10 reads: schemaVerifications=" << perfTrace.schemaVerifications.load();
        // 1 catalogue lane + 2 worker lanes -> at most 3 cold opens across 10 reads.
        QVERIFY2(perfTrace.schemaVerifications.load() <= 3,
            qPrintable(u"Expected <= 3 schema verifications, got %1"_s.arg(perfTrace.schemaVerifications.load())));

        // Commit a rating through the live owner while LibraryReader keeps its cached handles,
        // and verify LibraryReader observes it on the very next read without blocking the owner.
        const auto install = domain::CoreStore::open(corePath).and_then([](const auto &s) { return s.installation(); });
        QVERIFY(install);
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> rated;
        QVERIFY(owner->submit(&req, domain::CoreCommand{mintId("edit").toStdString(),
            domain::EditAnnotation{install->listener, singleRecordings[0].toStdString(), 1000, domain::RatingEdit{80}}, {}},
            [&](auto res) { rated = std::move(res); }));
        QTRY_VERIFY_WITH_TIMEOUT(rated.has_value(), 10000);
        QVERIFY2(rated->has_value(), rated->has_value() ? "" : rated->error().detail.c_str());

        std::optional<Async::Result<LibraryReader::PersonalAnnotations>> ann;
        reader.personalAnnotations(&req, ++rev, singleRecordings[0], Track{}, [&](auto r) { ann = std::move(r); });
        QTRY_VERIFY_WITH_TIMEOUT(ann.has_value(), 10000);
        QVERIFY2(ann->ok(), qPrintable(ann->error.message));
        QCOMPARE(ann->value->view->active.score, std::optional<unsigned>(80));

        // Releasing idle memory across LibraryReader and DomainCoordinator must drop
        // cached browse state and shrink SQLite caches without disrupting follow-up reads.
        reader.releaseIdleMemory(/*dropBrowseIndex=*/true);
        owner->releaseIdleMemory();
        {
            std::optional<Async::Result<LibraryReader::CatalogueRows>> artistsAfterTrim;
            reader.localCatalogue(&req, ++rev, {Page::Artists}, [&](auto r) { artistsAfterTrim = std::move(r); });
            QTRY_VERIFY_WITH_TIMEOUT(artistsAfterTrim.has_value(), 10000);
            QVERIFY2(artistsAfterTrim->ok(), qPrintable(artistsAfterTrim->error.message));
            QCOMPARE(artistsAfterTrim->value->artists.size(), singleCount + 1);

            std::optional<Async::Result<LibraryReader::PersonalAnnotations>> annAfterTrim;
            reader.personalAnnotations(&req, ++rev, singleRecordings[0], Track{}, [&](auto r) { annAfterTrim = std::move(r); });
            QTRY_VERIFY_WITH_TIMEOUT(annAfterTrim.has_value(), 10000);
            QVERIFY2(annAfterTrim->ok(), qPrintable(annAfterTrim->error.message));
            QCOMPARE(annAfterTrim->value->view->active.score, std::optional<unsigned>(80));
        }

        // Transient snapshot opens on an already-verified generation reuse the schema
        // verification cache without rescanning sqlite_master.
        perfTrace.reset();
        perfTrace.measure = true;
        {
            const auto snapCore = domain::CoreStore::open(corePath);
            QVERIFY(snapCore);
            const auto snapHistory = domain::HistoryStore::open(*historyPath);
            QVERIFY(snapHistory);
        }
        perfTrace.measure = false;
        QCOMPARE(perfTrace.schemaVerifications.load(), 0);

        QSignalSpy readerStopped(&reader, &LibraryReader::stopped);
        readerClosed = true;
        reader.stop();
        QTRY_COMPARE_WITH_TIMEOUT(readerStopped.size(), 1, 10000);

        bool ownerClosed = false;
        owner->close([&] { ownerClosed = true; });
        QTRY_VERIFY_WITH_TIMEOUT(ownerClosed, 10000);
        owner.reset();

        // Reopening DomainCoordinator on the same generation in the same process must succeed cleanly.
        ready.reset();
        owner = std::make_unique<domain::DomainCoordinator>(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY_WITH_TIMEOUT(ready.has_value(), 10000);
        QVERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail.c_str());
        ownerClosed = false;
        owner->close([&] { ownerClosed = true; });
        QTRY_VERIFY_WITH_TIMEOUT(ownerClosed, 10000);
        owner.reset();
    }

    // 6. Seed a valid schema-5 features.sqlite, populate a 20-track rated Core queue + saved snapshot,
    //    then restart and verify features.sqlite opens once and queue hydration batches personalViews.
    {
        const QString featPath = stores.features(false);
        QVERIFY(QDir().mkpath(QFileInfo(featPath).absolutePath()));
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(featPath).constData(), &raw,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr), SQLITE_OK);
        const QScopeGuard closeRaw([&] { sqlite3_close(raw); });
        QCOMPARE(sqlite3_exec(raw,
            "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
            "INSERT INTO meta VALUES('schema_version','5');"
            "CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
            " duration_ms INTEGER, decode_hash TEXT, chromaprint_fp BLOB, content_group_id INTEGER,"
            " analyzed_at INTEGER NOT NULL, status TEXT NOT NULL DEFAULT 'ok');"
            "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT);"
            "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
            " loudness_std_db REAL, spectral_centroid_mean_hz REAL, spectral_centroid_std_hz REAL,"
            " spectral_flatness_mean REAL, zero_crossing_rate REAL, onset_rate_hz REAL, energy REAL,"
            " extractor TEXT NOT NULL, version TEXT NOT NULL);"
            "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
            " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER);"
            "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
            " vector BLOB, PRIMARY KEY(content_group_id, generation_id));"
            "CREATE TABLE track_neighbors(content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER,"
            " cosine REAL, generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
            " PRIMARY KEY(content_group_id, generation_id, rank));",
            nullptr, nullptr, nullptr), SQLITE_OK);
    }

    QVector<int> expectedRatings;
    {
        const auto install = domain::CoreStore::open(corePath).and_then([](const auto &s) { return s.installation(); });
        QVERIFY(install);
        const auto listener = install->listener;
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QVector<Track> queueTracks;
        for (int i = 0; i < 16; ++i) {
            const int score = 10 + (i % 10) * 10;
            expectedRatings.push_back(score);
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> rated;
            desktop.client()->post([listener, rec = singleRecordings[i].toStdString(), score, i, &rated](AppCore &core) {
                QVERIFY(core.m_catalogueOwner->submit(&core,
                    domain::CoreCommand{mintId("edit").toStdString(),
                        domain::EditAnnotation{listener, rec, 2000 + i, domain::RatingEdit{static_cast<unsigned>(score)}}, {}},
                    [&rated](auto res) { rated = std::move(res); }));
            });
            QTRY_VERIFY_WITH_TIMEOUT(rated.has_value(), 10000);
            QVERIFY2(rated->has_value(), rated->has_value() ? "" : rated->error().detail.c_str());

            Track t;
            t.path = singlePaths[i];
            t.title = u"Solo Track %1"_s.arg(i, 2, 10, QLatin1Char('0'));
            t.artistName = u"Solo Artist %1"_s.arg(i, 2, 10, QLatin1Char('0'));
            t.albumTitle = u"Solo Album %1"_s.arg(i, 2, 10, QLatin1Char('0'));
            t.localCatalogue.emplace();
            t.localCatalogue->recording = singleRecordings[i];
            t.localCatalogue->observedRecording = singleRecordings[i];
            queueTracks.push_back(t);
        }
        // Duplicate all 16 recordings (32 total tracks) to exercise subject deduplication and batching.
        for (int i = 0; i < 16; ++i) {
            expectedRatings.push_back(expectedRatings[i]);
            queueTracks.push_back(queueTracks[i]);
        }
        desktop.client()->post([queueTracks](AppCore &core) {
            core.player()->resetQueue(queueTracks, 0, 1);
            core.queueSession()->saveQueueState();
            core.queueSession()->saveCurrentQueueAs(u"Batched Perf Queue"_s);
        });
        QVERIFY(desktop.drain());
        bool flushed = false;
        desktop.client()->post([&flushed](AppCore &core) {
            core.queueSession()->flushCoreQueue([&flushed](bool ok) { flushed = ok; });
        });
        QTRY_VERIFY_WITH_TIMEOUT(flushed, 10000);
        QVERIFY(desktop.shutdown());
    }

    {
        perfTrace.reset();
        perfTrace.measure = true;
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        QTRY_COMPARE_WITH_TIMEOUT(desktop.client()->snapshot().queue.tracks.size(), 32, 10000);
        perfTrace.measure = false;

        qInfo() << "Startup + 32-track queue load: coreMetaReads=" << perfTrace.coreMetaReads.load()
                << "runtimeCoreMetaReads=" << perfTrace.runtimeCoreMetaReads.load()
                << "runtimeFeatureConnections=" << perfTrace.runtimeFeatureConnections();
        QCOMPARE(perfTrace.runtimeFeatureConnections(), 1);
        // Unbatched hydration ran 1 core.installation() per track (>= 32 on runtime thread alone).
        QVERIFY2(perfTrace.runtimeCoreMetaReads.load() <= 12,
            qPrintable(u"Expected bounded runtime core_meta reads during startup+queue load, got %1"_s
                .arg(perfTrace.runtimeCoreMetaReads.load())));
        QVERIFY2(perfTrace.coreMetaReads.load() < 32,
            qPrintable(u"Expected startup+32-track queue load to avoid per-track core_meta reads, got %1"_s
                .arg(perfTrace.coreMetaReads.load())));

        const auto loaded = desktop.client()->snapshot().queue.tracks;
        QCOMPARE(loaded.size(), 32);
        for (int i = 0; i < 32; ++i) {
            QVERIFY(loaded[i].localFile.has_value());
            QVERIFY(loaded[i].localCatalogue.has_value());
            QVERIFY(loaded[i].hasUserRating);
            QCOMPARE(loaded[i].effectiveRating0To100, expectedRatings[i]);
        }

        // Verify restoreSnapshot() also batches hydration and preserves ratings & witnesses.
        QJsonObject savedSnap;
        QString savedKey;
        desktop.client()->post([&](AppCore &core) {
            const auto rootSnap = core.queueSession()->loadQueueSnapshotsRoot();
            const auto saved = rootSnap.value(u"saved"_s).toArray();
            if (!saved.isEmpty()) {
                savedSnap = saved.first().toObject();
                savedKey = savedSnap.value(u"id"_s).toString();
            }
        });
        QVERIFY(desktop.drain());
        QVERIFY(!savedSnap.isEmpty());

        perfTrace.reset();
        perfTrace.measure = true;
        desktop.client()->post([savedSnap, savedKey](AppCore &core) {
            core.player()->resetQueue({}, -1, -1);
            core.queueSession()->restoreSnapshot(savedSnap, savedKey, 0);
        });
        QVERIFY(desktop.drain());
        perfTrace.measure = false;
        qInfo() << "restoreSnapshot (32 tracks): coreMetaReads=" << perfTrace.coreMetaReads.load()
                << "runtimeCoreMetaReads=" << perfTrace.runtimeCoreMetaReads.load();
        QVERIFY2(perfTrace.runtimeCoreMetaReads.load() <= 5,
            qPrintable(u"Expected <= 5 runtime core_meta reads during 32-track restoreSnapshot, got %1"_s
                .arg(perfTrace.runtimeCoreMetaReads.load())));

        const auto restored = desktop.client()->snapshot().queue.tracks;
        QCOMPARE(restored.size(), 32);
        for (int i = 0; i < 32; ++i) {
            QVERIFY(restored[i].localFile.has_value());
            QVERIFY(restored[i].hasUserRating);
            QCOMPARE(restored[i].effectiveRating0To100, expectedRatings[i]);
        }
        QVERIFY(desktop.shutdown());
    }
}

void LocalFileExplorerTest::bulkRatingAndFlagPacingAndShutdownFlush()
{
    using domain::PersonalState;
    using domain::RadioAnnotation;

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] { qputenv("MUZAITEN_STATE_ROOT", priorRoot); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    constexpr int kTrackCount = 26;
    QStringList paths;
    paths.reserve(kTrackCount);
    for (int i = 0; i < kTrackCount; ++i) {
        const QString file = media.filePath(QStringLiteral("%1-bulk.wav").arg(i + 1, 2, 10, QLatin1Char('0')));
        const QByteArray title = QStringLiteral("Bulk Track %1").arg(i + 1, 2, 10, QLatin1Char('0')).toUtf8();
        const QByteArray pos = QStringLiteral("%1/%2").arg(i + 1).arg(kTrackCount).toUtf8();
        QVERIFY(taggedAudio(file, nullptr, title.constData(), pos.constData(), "1/1"));
        paths.push_back(file);
    }

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    {
        NavigationFixture setup(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(setup.start({}, 10000, &generation), qPrintable(setup.startupError()));
        setup.client()->post([&](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(media.path())));
        });
        QVERIFY(setup.drain());
        QVERIFY(awaitScan(setup, media.path()));
        QVERIFY(setup.shutdown());
    }

    std::vector<std::string> recordings;
    recordings.reserve(kTrackCount);
    QSet<QString> uniqueRecordings;
    for (const QString &path : paths) {
        const auto rec = pathRecording(*pair, path);
        QVERIFY(!rec.empty());
        uniqueRecordings.insert(QString::fromStdString(rec));
        recordings.push_back(rec);
    }
    QCOMPARE(uniqueRecordings.size(), kTrackCount);

    const auto held = [&](const std::string &subject) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto install = core->installation();
        const std::array subjects{subject};
        auto view = core->personalViews(install->listener, subjects);
        return std::move(view->front());
    };
    const auto coreFile = QDir(stores.profile().data).filePath(
        u"generations/%1/core.sqlite"_s.arg(QString::fromStdString(generation.text())));
    const auto countAnnotations = [&](const std::string &subject, const char *kind) {
        sqlite3 *db = nullptr;
        if (sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            return -1;
        }
        const QScopeGuard close([&] { sqlite3_close(db); });
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, R"(SELECT COUNT(*) FROM annotation a
                JOIN annotation_key k ON k.k=a.k JOIN identity s ON s.rid=k.subject_rid
                WHERE s.public_id=?1 AND k.kind=?2)", -1, &stmt, nullptr) != SQLITE_OK) return -1;
        const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
        sqlite3_bind_text(stmt, 1, subject.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_TRANSIENT);
        return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    };
    const auto coreFlag = [&](const std::string &subject, RadioAnnotation key) {
        const auto core = domain::CoreStore::open(pair->corePath());
        const auto install = core->installation();
        const auto grouped = core->groupedAnnotations(install->listener, subject,
            key == RadioAnnotation::NeverRadio ? "org.muzaiten.never-radio/1" : "org.muzaiten.no-learn/1");
        if (!grouped || grouped->heads.empty()) return false;
        const auto &head = grouped->heads.front();
        if (head.state != PersonalState::Set || !head.value) return false;
        const auto *flag = muzaiten::musicdata::get<bool>(&*head.value);
        return flag && *flag;
    };

    QVector<int> shutdownExpectedRatings(kTrackCount, Rating::unset);
    QVector<bool> shutdownExpectedNeverRadio(kTrackCount, false);

    {
        NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        desktop.window()->resize(1160, 760);
        desktop.window()->activateWindow();

        auto *sync = desktop.window()->findChild<RatingSyncController *>();
        auto *table = desktop.window()->findChild<TrackTable *>();
        auto *grid = desktop.window()->findChild<AlbumGrid *>();
        QVERIFY(sync && table && grid);

        QStringList statusMessages;
        QObject::connect(desktop.window()->statusBar(), &QStatusBar::messageChanged, desktop.window(),
            [&](const QString &msg) {
                if (!msg.isEmpty()) statusMessages.push_back(msg);
            });
        const auto queueOrSaveError = [&]() -> QString {
            for (const QString &msg : statusMessages) {
                if (msg.contains(u"Generation command queue is full"_s, Qt::CaseInsensitive)
                    || msg.contains(u"library is busy"_s, Qt::CaseInsensitive)
                    || msg.contains(u"could not be saved"_s, Qt::CaseInsensitive)
                    || msg.contains(u"Could not update taste control"_s, Qt::CaseInsensitive)) {
                    return msg;
                }
            }
            return {};
        };

        QTRY_COMPARE(grid->rowCount(), 1);
        grid->setCurrentRow(0);
        grid->activateCurrentAlbum();
        QTRY_COMPARE(table->rowCount(), kTrackCount);

        QVector<Track> tracks;
        tracks.reserve(kTrackCount);
        for (int i = 0; i < kTrackCount; ++i) tracks.push_back(panelTrack(table, i));
        for (int i = 0; i < kTrackCount; ++i) {
            QCOMPARE(tracks.at(i).path, paths.at(i));
            QVERIFY(tracks.at(i).localFile.has_value());
        }

        // 1. Fire 26 distinct track rating edits in a single tick with 0 ms debounce
        //    (well over DomainCoordinator::maxPending = 16).
        statusMessages.clear();
        sync->setEditDebounceMs(0);
        for (int i = 0; i < kTrackCount; ++i) {
            const int score = ((i % 5) + 1) * 20;
            emit table->trackRatingChanged(tracks.at(i), score);
        }
        // Immediate 0 ms optimistic UI across all 26 rows.
        for (int i = 0; i < kTrackCount; ++i) {
            const QString expectedTip = QStringLiteral("%1/100").arg(((i % 5) + 1) * 20);
            QCOMPARE(table->model()->index(i, 0).data(Qt::ToolTipRole).toString(), expectedTip);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 15000);
        QVERIFY2(queueOrSaveError().isEmpty(), qPrintable(queueOrSaveError()));
        for (int i = 0; i < kTrackCount; ++i) {
            QCOMPARE(held(recordings.at(i)).active.score, std::optional<unsigned>(((i % 5) + 1) * 20));
        }

        // 2. Burst with round-trip coalescing (zero Core writes for round-trip subject,
        //    one write for multi-step subject) across all 26 tracks in one tick.
        statusMessages.clear();
        const int beforeRoundTrip = countAnnotations(recordings.at(25), "rating/1");
        const int beforeMultiStep = countAnnotations(recordings.at(24), "rating/1");
        const int roundTripInitial = ((25 % 5) + 1) * 20;
        sync->setEditDebounceMs(80);
        for (int i = 0; i < 24; ++i) {
            emit table->trackRatingChanged(tracks.at(i), ((i % 5) + 1) * 10);
        }
        emit table->trackRatingChanged(tracks.at(24), 10);
        emit table->trackRatingChanged(tracks.at(24), 50);
        emit table->trackRatingChanged(tracks.at(25), 10);
        emit table->trackRatingChanged(tracks.at(25), roundTripInitial);
        // Immediate optimistic UI reflects coalesced targets.
        QCOMPARE(table->model()->index(24, 0).data(Qt::ToolTipRole).toString(), u"50/100"_s);
        QCOMPARE(table->model()->index(25, 0).data(Qt::ToolTipRole).toString(),
            QStringLiteral("%1/100").arg(roundTripInitial));
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 15000);
        QVERIFY2(queueOrSaveError().isEmpty(), qPrintable(queueOrSaveError()));
        for (int i = 0; i < 24; ++i) {
            QCOMPARE(held(recordings.at(i)).active.score, std::optional<unsigned>(((i % 5) + 1) * 10));
        }
        QCOMPARE(held(recordings.at(24)).active.score, std::optional<unsigned>(50));
        QCOMPARE(held(recordings.at(25)).active.score, std::optional<unsigned>(roundTripInitial));
        QCOMPARE(countAnnotations(recordings.at(24), "rating/1"), beforeMultiStep + 1);
        QCOMPARE(countAnnotations(recordings.at(25), "rating/1"), beforeRoundTrip);

        // 3. Multi-select Clear rating across all 26 tracks in a single tick.
        statusMessages.clear();
        sync->setEditDebounceMs(0);
        for (int i = 0; i < kTrackCount; ++i) {
            emit table->trackRatingChanged(tracks.at(i), Rating::unset);
        }
        for (int i = 0; i < kTrackCount; ++i) {
            QCOMPARE(panelTrack(table, i).effectiveRating0To100, Rating::unset);
            QCOMPARE(table->model()->index(i, 0).data(Qt::ToolTipRole).toString(), tracks.at(i).path);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 15000);
        QVERIFY2(queueOrSaveError().isEmpty(), qPrintable(queueOrSaveError()));
        for (int i = 0; i < kTrackCount; ++i) {
            QCOMPARE(held(recordings.at(i)).active.state, PersonalState::Cleared);
        }

        // 4. Bulk track-flag toggles: 26 distinct never_radio and 26 distinct no_learn
        //    toggles in a single tick, plus rapid flip-flops on overlapping tracks.
        statusMessages.clear();
        auto *queue = desktop.window()->findChild<QueueTable *>();
        QVERIFY(queue);
        auto *queueRows = queue->findChild<QTableView *>();
        QVERIFY(queueRows);
        desktop.client()->post([tracks](AppCore &core) {
            core.player()->resetQueue(tracks);
        });
        QTRY_COMPARE(queueRows->model()->rowCount(), kTrackCount);
        const auto inspectQueueFlag = [](QTableView *view, int row, const QString &label) {
            view->clearSelection();
            view->selectRow(row);
            view->scrollTo(view->model()->index(row, 1));
            QRect rect;
            for (int col = 0; col < view->model()->columnCount() && !rect.isValid(); ++col)
                rect = view->visualRect(view->model()->index(row, col));
            const auto checked = std::make_shared<bool>(false);
            QTimer::singleShot(0, view, [checked, label] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                for (auto *action : menu->actions()) {
                    if (action->text() != label) continue;
                    *checked = action->isChecked();
                    break;
                }
                menu->close();
            });
            view->customContextMenuRequested(rect.center());
            return *checked;
        };

        QVector<bool> expectedNeverRadio(kTrackCount, true);
        QVector<bool> expectedNoLearn(kTrackCount, true);
        for (int i = 0; i < kTrackCount; ++i) {
            emit table->trackFlagChanged(tracks.at(i), u"never_radio"_s, true);
            emit table->trackFlagChanged(tracks.at(i), u"no_learn"_s, true);
        }
        // Rapid flip-flop toggles on overlapping tracks in the same tick.
        for (int i = 0; i < 12; i += 2) {
            emit table->trackFlagChanged(tracks.at(i), u"never_radio"_s, false);
            emit table->trackFlagChanged(tracks.at(i), u"never_radio"_s, true);
            emit table->trackFlagChanged(tracks.at(i), u"never_radio"_s, false);
            expectedNeverRadio[i] = false;
        }
        for (int i = 1; i < 12; i += 2) {
            emit table->trackFlagChanged(tracks.at(i), u"no_learn"_s, false);
            emit table->trackFlagChanged(tracks.at(i), u"no_learn"_s, true);
            emit table->trackFlagChanged(tracks.at(i), u"no_learn"_s, false);
            expectedNoLearn[i] = false;
        }

        // Immediate optimistic UI reflects final flip-flop states.
        QVERIFY(!inspectQueueFlag(queueRows, 0, u"Never play on radio"_s));
        QVERIFY(inspectQueueFlag(queueRows, 1, u"Never play on radio"_s));
        QVERIFY(inspectQueueFlag(queueRows, 25, u"Never play on radio"_s));
        QVERIFY(inspectQueueFlag(queueRows, 0, u"Don't learn from this"_s));
        QVERIFY(!inspectQueueFlag(queueRows, 1, u"Don't learn from this"_s));
        QVERIFY(inspectQueueFlag(queueRows, 25, u"Don't learn from this"_s));

        QTRY_VERIFY_WITH_TIMEOUT(radioQuery(desktop, [&](AppCore &core) {
            for (int i = 0; i < kTrackCount; ++i) {
                if (core.trackFlag(tracks.at(i).path, u"never_radio"_s) != expectedNeverRadio.at(i)) return false;
                if (core.trackFlag(tracks.at(i).path, u"no_learn"_s) != expectedNoLearn.at(i)) return false;
            }
            return true;
        }), 15000);
        QVERIFY2(queueOrSaveError().isEmpty(), qPrintable(queueOrSaveError()));

        // Also exercise the real multi-select QueueTable context menu across all 26 rows.
        queueRows->selectAll();
        queueRows->scrollTo(queueRows->model()->index(0, 1));
        {
            QRect rect;
            for (int col = 0; col < queueRows->model()->columnCount() && !rect.isValid(); ++col)
                rect = queueRows->visualRect(queueRows->model()->index(0, col));
            QTimer::singleShot(0, queueRows, [] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                for (auto *action : menu->actions()) {
                    if (action->text() == u"Never play on radio"_s) {
                        action->trigger();
                        break;
                    }
                }
                menu->close();
            });
            queueRows->customContextMenuRequested(rect.center());
        }
        QTRY_VERIFY_WITH_TIMEOUT(radioQuery(desktop, [&](AppCore &core) {
            for (int i = 0; i < kTrackCount; ++i) {
                if (!core.trackFlag(tracks.at(i).path, u"never_radio"_s)) return false;
            }
            return true;
        }), 15000);
        QVERIFY2(queueOrSaveError().isEmpty(), qPrintable(queueOrSaveError()));

        // 4b. Verify neither local Core rating attempts nor track-flag batches retain
        //     their reply closures after completion or rejection.
        struct AsyncReplyState {
            QMutex mutex;
            bool done = false;
            bool ok = false;
            QString error;

            void complete(bool success, QString err = {})
            {
                QMutexLocker lock(&mutex);
                ok = success;
                error = std::move(err);
                done = true;
            }
            bool isDone()
            {
                QMutexLocker lock(&mutex);
                return done;
            }
            bool isOk()
            {
                QMutexLocker lock(&mutex);
                return ok;
            }
            QString errorText()
            {
                QMutexLocker lock(&mutex);
                return error;
            }
        };
        {
            auto ratingOkToken = std::make_shared<int>(1);
            const std::weak_ptr<int> weakRatingOk = ratingOkToken;
            auto ratingOkState = std::make_shared<AsyncReplyState>();
            desktop.client()->post([track = tracks.at(0), ratingOkToken = std::move(ratingOkToken),
                                    ratingOkState](AppCore &core) mutable {
                core.ratingSyncService()->applyIsolatedRating(track, 70,
                    [ratingOkToken = std::move(ratingOkToken), ratingOkState](RatingEditAck ack) {
                        const bool ok = ack.error.isEmpty();
                        ratingOkState->complete(ok, std::move(ack.error));
                    }, u"leak-check"_s);
            });
            QTRY_VERIFY_WITH_TIMEOUT(ratingOkState->isDone(), 10000);
            QVERIFY2(ratingOkState->isOk() && ratingOkState->errorText().isEmpty(), qPrintable(ratingOkState->errorText()));
            QTRY_VERIFY_WITH_TIMEOUT(weakRatingOk.expired(), 5000);

            auto ratingFailToken = std::make_shared<int>(2);
            const std::weak_ptr<int> weakRatingFail = ratingFailToken;
            auto ratingFailState = std::make_shared<AsyncReplyState>();
            desktop.client()->post([track = tracks.at(0), ratingFailToken = std::move(ratingFailToken),
                                    ratingFailState](AppCore &core) mutable {
                core.ratingSyncService()->applyIsolatedRating(track, 50,
                    [ratingFailToken = std::move(ratingFailToken), ratingFailState](RatingEditAck ack) {
                        const bool ok = ack.error.isEmpty();
                        ratingFailState->complete(ok, std::move(ack.error));
                    }, u"leak-check"_s, {}, std::vector<std::string>{"annotation_stale_head"});
            });
            QTRY_VERIFY_WITH_TIMEOUT(ratingFailState->isDone(), 10000);
            QVERIFY(!ratingFailState->isOk() && !ratingFailState->errorText().isEmpty());
            QTRY_VERIFY_WITH_TIMEOUT(weakRatingFail.expired(), 5000);

            // Clear track 0 rating back to Cleared so step 5's baseline matches.
            auto ratingClearState = std::make_shared<AsyncReplyState>();
            desktop.client()->post([track = tracks.at(0), ratingClearState](AppCore &core) {
                core.ratingSyncService()->applyIsolatedRating(track, Rating::unset,
                    [ratingClearState](RatingEditAck ack) {
                        const bool ok = ack.error.isEmpty();
                        ratingClearState->complete(ok, std::move(ack.error));
                    }, u"leak-check"_s);
            });
            QTRY_VERIFY_WITH_TIMEOUT(ratingClearState->isDone(), 10000);
            QVERIFY2(ratingClearState->isOk() && ratingClearState->errorText().isEmpty(), qPrintable(ratingClearState->errorText()));

            auto flagOkToken = std::make_shared<int>(3);
            const std::weak_ptr<int> weakFlagOk = flagOkToken;
            auto flagOkState = std::make_shared<AsyncReplyState>();
            desktop.client()->post([path = tracks.at(0).path, flagOkToken = std::move(flagOkToken),
                                    flagOkState](AppCore &core) mutable {
                core.setTrackFlagsForSongsAsync(u"no_learn"_s, {{path, true}},
                    [flagOkToken = std::move(flagOkToken), flagOkState](QVector<AppCore::TrackFlagEditResult> res) {
                        flagOkState->complete(res.size() == 1 && res.first().ok);
                    });
            });
            QTRY_VERIFY_WITH_TIMEOUT(flagOkState->isDone(), 10000);
            QVERIFY(flagOkState->isOk());
            QTRY_VERIFY_WITH_TIMEOUT(weakFlagOk.expired(), 5000);
        }

        // 5. Shutdown flush: queue 24 debouncing rating edits AND 22 pending flag toggles
        //    under a 5-second debounce, then shut down immediately.
        statusMessages.clear();
        sync->setEditDebounceMs(5000);
        for (int i = 0; i < 24; ++i) {
            const int score = ((i % 5) + 1) * 20;
            shutdownExpectedRatings[i] = score;
            emit table->trackRatingChanged(tracks.at(i), score);
        }
        for (int i = 0; i < kTrackCount; ++i) {
            shutdownExpectedNeverRadio[i] = (i >= 22) ? true : ((i % 2) == 0);
            if (i < 22) emit table->trackFlagChanged(tracks.at(i), u"never_radio"_s, shutdownExpectedNeverRadio.at(i));
        }
        QVERIFY(sync->hasPendingEdits());
        for (int i = 0; i < 24; ++i) {
            QCOMPARE(held(recordings.at(i)).active.state, PersonalState::Cleared);
        }
        QVERIFY(desktop.shutdown(15000));
        QVERIFY2(queueOrSaveError().isEmpty(), qPrintable(queueOrSaveError()));
    }

    // Verify all 24 shutdown-flushed ratings and all 26 flag states persisted cleanly in Core.
    for (int i = 0; i < 24; ++i) {
        QCOMPARE(held(recordings.at(i)).active.score, std::optional<unsigned>(shutdownExpectedRatings.at(i)));
    }
    for (int i = 24; i < kTrackCount; ++i) {
        QCOMPARE(held(recordings.at(i)).active.state, PersonalState::Cleared);
    }
    for (int i = 0; i < kTrackCount; ++i) {
        QCOMPARE(coreFlag(recordings.at(i), RadioAnnotation::NeverRadio), shutdownExpectedNeverRadio.at(i));
    }

    // 6. Failed shutdown rating/preference flush edits (stale expected heads and
    //    unresolvable target) must not silently report a clean shutdown drain,
    //    and expected-head conflict checks must remain intact.
    {
        const auto headIds = [](const domain::AnnotationView &group) {
            std::vector<std::string> ids;
            ids.reserve(group.heads.size());
            for (const auto &h : group.heads) ids.push_back(h.id);
            std::ranges::sort(ids);
            return ids;
        };
        const auto beforeAdvance = held(recordings.at(0));
        const auto staleRatingHeads = headIds(beforeAdvance.ratings);
        const auto stalePrefHeads = headIds(beforeAdvance.preference.group);

        RuntimeHost host(RuntimeHost::Mode::Threaded, factory);
        CoreClient client(host);
        bool hostStopped = false;
        bool hostClean = true;
        QObject::connect(&host, &RuntimeHost::stopped, &host, [&](bool clean) {
            hostStopped = true;
            hostClean = clean;
        });
        host.start(stores, generation);
        QTRY_VERIFY_WITH_TIMEOUT(client.isReady(), 10000);

        // Advance both rating and preference heads so the previously captured heads become stale.
        struct SyncFlag {
            QMutex mutex;
            bool done = false;
            bool ok = false;
            void complete(bool success)
            {
                QMutexLocker lock(&mutex);
                ok = success;
                done = true;
            }
            bool isDone()
            {
                QMutexLocker lock(&mutex);
                return done;
            }
            bool isOk()
            {
                QMutexLocker lock(&mutex);
                return ok;
            }
        };
        auto ratingAdvanceState = std::make_shared<SyncFlag>();
        auto prefAdvanceState = std::make_shared<SyncFlag>();
        client.post([rec = QString::fromStdString(recordings.at(0)), ratingAdvanceState, prefAdvanceState](AppCore &core) {
            core.ratingSyncService()->editPersonalAnnotation(rec, {}, 10, std::nullopt,
                [ratingAdvanceState](QString, QString err) { ratingAdvanceState->complete(err.isEmpty()); });
            core.ratingSyncService()->editPersonalAnnotation(rec, u"like"_s, -1, std::nullopt,
                [prefAdvanceState](QString, QString err) { prefAdvanceState->complete(err.isEmpty()); });
        });
        QTRY_VERIFY_WITH_TIMEOUT(ratingAdvanceState->isDone() && prefAdvanceState->isDone(), 10000);
        QVERIFY(ratingAdvanceState->isOk() && prefAdvanceState->isOk());
        QCOMPARE(held(recordings.at(0)).active.score, std::optional<unsigned>(10));
        QCOMPARE(held(recordings.at(0)).preference.value, std::optional<domain::Preference>(domain::Preference::Like));

        // Queue three shutdown flush edits that must fail: stale rating, stale preference, and unknown subject.
        std::vector<RatingSyncService::PendingFlushEdit> failingBatch;
        {
            RatingSyncService::PendingFlushEdit staleRating;
            staleRating.rawSubject = QString::fromStdString(recordings.at(0));
            staleRating.isPreference = false;
            staleRating.initialized = true;
            staleRating.hasExpectedHeads = true;
            staleRating.expectedHeads = staleRatingHeads;
            staleRating.rating = 90;
            failingBatch.push_back(std::move(staleRating));

            RatingSyncService::PendingFlushEdit stalePref;
            stalePref.rawSubject = QString::fromStdString(recordings.at(0));
            stalePref.isPreference = true;
            stalePref.initialized = true;
            stalePref.hasExpectedHeads = true;
            stalePref.expectedHeads = stalePrefHeads;
            stalePref.preference = u"dislike"_s;
            failingBatch.push_back(std::move(stalePref));

            RatingSyncService::PendingFlushEdit badSubject;
            badSubject.rawSubject = u"file:/missing/unresolvable.wav"_s;
            badSubject.isPreference = false;
            badSubject.initialized = false;
            badSubject.rating = 80;
            failingBatch.push_back(std::move(badSubject));
        }

        struct ServiceStopState {
            QMutex mutex;
            bool stopped = false;
            bool clean = true;
            std::size_t failedCount = 0;
        };
        auto serviceStopState = std::make_shared<ServiceStopState>();
        client.post([batch = std::move(failingBatch), serviceStopState](AppCore &core) mutable {
            auto *svc = core.ratingSyncService();
            QObject::connect(svc, &RatingSyncService::stopped, svc,
                [svc, serviceStopState](bool clean) {
                    QMutexLocker lock(&serviceStopState->mutex);
                    serviceStopState->stopped = true;
                    serviceStopState->clean = clean;
                    serviceStopState->failedCount = svc->failedFlushEdits().size();
                });
            svc->flushEdits(std::move(batch));
        });
        auto barrierDone = std::make_shared<bool>(false);
        client.barrier(&client, [barrierDone] { *barrierDone = true; });
        QTRY_VERIFY_WITH_TIMEOUT(*barrierDone, 10000);

        host.shutdown(std::chrono::milliseconds(10000));
        QTRY_VERIFY_WITH_TIMEOUT(hostStopped, 15000);

        {
            QMutexLocker lock(&serviceStopState->mutex);
            QVERIFY(serviceStopState->stopped);
            QVERIFY(!serviceStopState->clean);
            QCOMPARE(serviceStopState->failedCount, std::size_t{3});
        }
        QVERIFY(!hostClean);

        // Stale expected heads must NOT have overwritten the newer Core values.
        QCOMPARE(held(recordings.at(0)).active.score, std::optional<unsigned>(10));
        QCOMPARE(held(recordings.at(0)).preference.value, std::optional<domain::Preference>(domain::Preference::Like));
    }

    // 7. A rejected in-flight edit whose runtime reply completes before beginShutdown
    //    while its GUI acknowledgement is still queued at window release must carry
    //    its failure across the shutdown handoff (both local-file and Core annotation paths).
    for (const bool testReleaseAnnotation : {false, true}) {
        DesktopShell shell(RuntimeHost::Mode::Threaded, factory);
        shell.m_showWhenReady = false;
        bool shellReady = false;
        bool shellStopped = false;
        bool shellClean = true;
        QString startupError;
        QObject::connect(&shell, &DesktopShell::ready, &shell, [&] { shellReady = true; });
        QObject::connect(&shell, &DesktopShell::startupFailed, &shell,
            [&](const StartupStorage::Report &report) { startupError = report.summary(); });
        QObject::connect(&shell, &DesktopShell::stopped, &shell, [&](bool clean) {
            shellStopped = true;
            shellClean = clean;
        });
        const auto drainShell = [&]() {
            auto done = std::make_shared<bool>(false);
            shell.client()->barrier(shell.client(), [done] { *done = true; });
            return QTest::qWaitFor([done] { return *done; }, 10000);
        };
        shell.start(StoreGeneration::select(), generation);
        QVERIFY2(QTest::qWaitFor([&] { return shellReady || !startupError.isEmpty(); }, 10000) && shellReady,
            qPrintable(startupError));
        QVERIFY(drainShell());
        shell.showWindow();
        QVERIFY(drainShell());

        auto *sync = shell.window()->findChild<RatingSyncController *>();
        auto *table = shell.window()->findChild<TrackTable *>();
        auto *grid = shell.window()->findChild<AlbumGrid *>();
        QVERIFY(sync && table && grid);

        QTRY_COMPARE(grid->rowCount(), 1);
        grid->setCurrentRow(0);
        grid->activateCurrentAlbum();
        QTRY_COMPARE(table->rowCount(), kTrackCount);

        const Track targetTrack = panelTrack(table, 0);
        QVERIFY(targetTrack.localFile.has_value());
        QVERIFY(targetTrack.localCatalogue.has_value());
        const QString subject = testReleaseAnnotation
            ? targetTrack.localCatalogue->release
            : targetTrack.localCatalogue->recording;
        QVERIFY(!subject.isEmpty());

        struct StopWatch {
            QMutex mutex;
            bool stopped = false;
            bool clean = true;
            std::size_t failedCount = 0;
        };
        auto stopWatch = std::make_shared<StopWatch>();
        shell.client()->post([stopWatch](AppCore &core) {
            auto *svc = core.ratingSyncService();
            QObject::connect(svc, &RatingSyncService::stopped, svc, [svc, stopWatch](bool clean) {
                QMutexLocker lock(&stopWatch->mutex);
                stopWatch->stopped = true;
                stopWatch->clean = clean;
                stopWatch->failedCount = svc->failedFlushEdits().size();
            });
        });
        QVERIFY(drainShell());

        // Start a debounced edit so the controller initializes and caches the current
        // expected heads without dispatching yet.
        sync->setEditDebounceMs(5000);
        const int baselineChildren = sync->children().size();
        const int desiredScore = testReleaseAnnotation ? 70 : 60;
        const int concurrentScore = testReleaseAnnotation ? 20 : 30;
        if (testReleaseAnnotation) {
            sync->applyReleaseRating(subject, desiredScore);
        } else {
            emit table->trackRatingChanged(targetTrack, desiredScore);
        }
        QTRY_VERIFY_WITH_TIMEOUT(
            sync->hasPendingEdits() && sync->children().size() == baselineChildren + 1, 10000);

        // Advance the subject's rating head directly on the runtime thread so the
        // controller's cached expectedHeads become stale.
        struct AdvanceState {
            QMutex mutex;
            bool done = false;
            bool ok = false;
        };
        auto advanced = std::make_shared<AdvanceState>();
        shell.client()->post([subject, concurrentScore, advanced](AppCore &core) {
            core.ratingSyncService()->editPersonalAnnotation(subject, {}, concurrentScore, std::nullopt,
                [advanced](QString, QString err) {
                    QMutexLocker lock(&advanced->mutex);
                    advanced->ok = err.isEmpty();
                    advanced->done = true;
                });
        });
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            QMutexLocker lock(&advanced->mutex);
            return advanced->done;
        }(), 10000);
        {
            QMutexLocker lock(&advanced->mutex);
            QVERIFY(advanced->ok);
        }
        QCOMPARE(held(subject.toStdString()).active.score, std::optional<unsigned>(concurrentScore));

        // Dispatch the stale edit now, leaving entry.inFlight == true and
        // inFlightValue == desired on the GUI thread. Wait on a semaphore released
        // by the runtime thread once the rejected reply has finished (without
        // spinning the GUI event loop so the queued UI callback stays undelivered).
        sync->flushPendingEdits(false);
        auto runtimeSettled = std::make_shared<QSemaphore>(0);
        shell.client()->post([runtimeSettled](AppCore &core) {
            auto *svc = core.ratingSyncService();
            auto *poll = new QTimer(svc);
            poll->setInterval(5);
            QObject::connect(poll, &QTimer::timeout, svc, [svc, poll, runtimeSettled] {
                if (!svc->running()) {
                    poll->stop();
                    poll->deleteLater();
                    runtimeSettled->release();
                }
            });
            poll->start();
        });
        QVERIFY(runtimeSettled->tryAcquire(1, 15000));
        const bool pendingBeforeQuit = sync->hasPendingEdits();

        // Trigger desktop shutdown before the queued GUI reply runs.
        shell.quit();
        QTRY_VERIFY_WITH_TIMEOUT(shellStopped, 15000);
        {
            QMutexLocker lock(&stopWatch->mutex);
            QVERIFY2(!shellClean, qPrintable(QStringLiteral(
                "release=%1 pendingBeforeQuit=%2 stopWatch.stopped=%3 stopWatch.clean=%4 failedCount=%5 score=%6")
                .arg(int(testReleaseAnnotation))
                .arg(int(pendingBeforeQuit))
                .arg(int(stopWatch->stopped))
                .arg(int(stopWatch->clean))
                .arg(stopWatch->failedCount)
                .arg(held(subject.toStdString()).active.score.value_or(999))));
            QVERIFY(stopWatch->stopped);
            QVERIFY(!stopWatch->clean);
            QCOMPARE(stopWatch->failedCount, std::size_t{1});
        }
        QCOMPARE(held(subject.toStdString()).active.score, std::optional<unsigned>(concurrentScore));
    }

    // 8. Token bookkeeping must stay bounded and return to zero across repeated
    //    ordinary acknowledgements and close/reopen handoffs for already-finished
    //    successful and superseded edits.
    {
        DesktopShell shell(RuntimeHost::Mode::Threaded, factory);
        shell.m_showWhenReady = false;
        bool shellReady = false;
        bool shellStopped = false;
        bool shellClean = false;
        QString startupError;
        QObject::connect(&shell, &DesktopShell::ready, &shell, [&] { shellReady = true; });
        QObject::connect(&shell, &DesktopShell::startupFailed, &shell,
            [&](const StartupStorage::Report &report) { startupError = report.summary(); });
        QObject::connect(&shell, &DesktopShell::stopped, &shell, [&](bool clean) {
            shellStopped = true;
            shellClean = clean;
        });
        const auto drainShell = [&]() {
            auto done = std::make_shared<bool>(false);
            shell.client()->barrier(shell.client(), [done] { *done = true; });
            return QTest::qWaitFor([done] { return *done; }, 10000);
        };
        const auto readCounts = [&]() {
            struct CountsResult {
                QMutex mutex;
                bool done = false;
                RatingSyncService::TrackedTokenCounts counts;
                std::size_t failedCount = 0;
            };
            auto res = std::make_shared<CountsResult>();
            shell.client()->post([res](AppCore &core) {
                auto *svc = core.ratingSyncService();
                QMutexLocker lock(&res->mutex);
                res->counts = svc->trackedTokenCounts();
                res->failedCount = svc->failedFlushEdits().size();
                res->done = true;
            });
            const bool waited = QTest::qWaitFor([res] {
                QMutexLocker lock(&res->mutex);
                return res->done;
            }, 10000);
            QMutexLocker lock(&res->mutex);
            return std::tuple{waited, res->counts, res->failedCount};
        };

        shell.start(StoreGeneration::select(), generation);
        QVERIFY2(QTest::qWaitFor([&] { return shellReady || !startupError.isEmpty(); }, 10000) && shellReady,
            qPrintable(startupError));
        QVERIFY(drainShell());

        const QString recSubject = QString::fromStdString(recordings.at(0));

        // 8a. Repeated rejected tracked edits followed by GUI acknowledgements must
        //     retire both the map and order-list entries every time.
        struct BatchDone {
            QMutex mutex;
            int remaining = 0;
            int failures = 0;
        };
        auto batch = std::make_shared<BatchDone>();
        batch->remaining = 12;
        shell.client()->post([recSubject, batch](AppCore &core) {
            auto *svc = core.ratingSyncService();
            for (quint64 tok = 1001; tok <= 1012; ++tok) {
                svc->editPersonalAnnotation(recSubject, {}, 40,
                    std::vector<std::string>{"annotation_stale_head"},
                    [svc, tok, batch](QString, std::vector<std::string>, QString err) {
                        svc->acknowledgeEditFailure(tok);
                        QMutexLocker lock(&batch->mutex);
                        if (!err.isEmpty()) ++batch->failures;
                        --batch->remaining;
                    }, tok);
            }
        });
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            QMutexLocker lock(&batch->mutex);
            return batch->remaining == 0;
        }(), 10000);
        {
            QMutexLocker lock(&batch->mutex);
            QCOMPARE(batch->failures, 12);
        }
        auto [okA, countsA, failedA] = readCounts();
        QVERIFY(okA);
        QCOMPARE(countsA.active, std::size_t{0});
        QCOMPARE(countsA.unackedFailures, std::size_t{0});
        QCOMPARE(countsA.unackedOrder, std::size_t{0});
        QCOMPARE(countsA.watched, std::size_t{0});
        QCOMPARE(countsA.superseded, std::size_t{0});
        QCOMPARE(failedA, std::size_t{0});

        // 8b. Window close/reopen handoffs for already-succeeded, superseded-succeeded,
        //     and superseded-rejected edits must leave zero retained tokens and a clean service.
        for (int cycle = 0; cycle < 3; ++cycle) {
            shell.showWindow();
            QVERIFY(drainShell());
            const quint64 okTok = 2000 + static_cast<quint64>(cycle * 3 + 1);
            const quint64 supOkTok = 2000 + static_cast<quint64>(cycle * 3 + 2);
            const quint64 supFailTok = 2000 + static_cast<quint64>(cycle * 3 + 3);
            auto handoff = std::make_shared<BatchDone>();
            handoff->remaining = 3;
            shell.client()->post([recSubject, okTok, supOkTok, supFailTok, handoff](AppCore &core) {
                auto *svc = core.ratingSyncService();
                const auto finishOne = [svc, okTok, supOkTok, supFailTok, handoff]() {
                    bool last = false;
                    {
                        QMutexLocker lock(&handoff->mutex);
                        last = (--handoff->remaining == 0);
                    }
                    if (last) {
                        svc->flushEdits({}, {okTok}, {supOkTok, supFailTok});
                    }
                };
                svc->editPersonalAnnotation(recSubject, {}, 50, std::nullopt,
                    [finishOne](QString, std::vector<std::string>, QString) { finishOne(); }, okTok);
                svc->editPersonalAnnotation(recSubject, {}, 60, std::nullopt,
                    [finishOne](QString, std::vector<std::string>, QString) { finishOne(); }, supOkTok);
                svc->editPersonalAnnotation(recSubject, {}, 70,
                    std::vector<std::string>{"annotation_stale_head"},
                    [finishOne](QString, std::vector<std::string>, QString) { finishOne(); }, supFailTok);
            });
            QTRY_VERIFY_WITH_TIMEOUT([&] {
                QMutexLocker lock(&handoff->mutex);
                return handoff->remaining == 0;
            }(), 10000);
            QVERIFY(drainShell());
            shell.releaseWindow();
            QVERIFY(drainShell());
        }
        auto [okB, countsB, failedB] = readCounts();
        QVERIFY(okB);
        QCOMPARE(countsB.active, std::size_t{0});
        QCOMPARE(countsB.unackedFailures, std::size_t{0});
        QCOMPARE(countsB.unackedOrder, std::size_t{0});
        QCOMPARE(countsB.watched, std::size_t{0});
        QCOMPARE(countsB.superseded, std::size_t{0});
        QCOMPARE(failedB, std::size_t{0});

        shell.quit();
        QTRY_VERIFY_WITH_TIMEOUT(shellStopped, 15000);
        QVERIFY(shellClean);
    }
}

void LocalFileExplorerTest::coreAlbumRatingsAndSorting()
{
    using Page = LibraryReader::CatalogueQuery::Page;
    using Reply = Async::Result<LibraryReader::CatalogueRows>;
    using domain::PersonalState;

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] { qputenv("MUZAITEN_STATE_ROOT", priorRoot); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    const auto writeTaggedWav = [](const QString &path, const char *artist, const char *album,
        const char *title, const char *trackPos, const char *date, const char *ratingTag, const char *fmpsTag) -> bool {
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
        tags.insert("ARTIST", TagLib::String(artist));
        tags.insert("ALBUMARTIST", TagLib::String(artist));
        tags.insert("ALBUM", TagLib::String(album));
        tags.insert("TRACKNUMBER", TagLib::String(trackPos));
        tags.insert("DISCNUMBER", TagLib::String("1/1"));
        tags.insert("DATE", TagLib::String(date));
        if (ratingTag && *ratingTag) tags.insert("RATING", TagLib::String(ratingTag));
        if (fmpsTag && *fmpsTag) tags.insert("FMPS_RATING", TagLib::String(fmpsTag));
        return file.file()->setProperties(tags).isEmpty() && file.file()->save();
    };

    const auto root = media.filePath(u"Library"_s);
    // Display albums (core-obs-album/*) under one artist:
    const auto obs1Track1 = root + u"/ObsOne/01.wav"_s;
    const auto obs1Track2 = root + u"/ObsOne/02.wav"_s;
    const auto obs1Track3 = root + u"/ObsOne/03.wav"_s;
    const auto obs2Track1 = root + u"/ObsTwo/01.wav"_s;
    const auto obs2Track2 = root + u"/ObsTwo/02.wav"_s;
    QVERIFY(writeTaggedWav(obs1Track1, "Obs Artist", "First Obs", "Obs 1 Track 1", "1/3", "2020", "80", nullptr));
    QVERIFY(writeTaggedWav(obs1Track2, "Obs Artist", "First Obs", "Obs 1 Track 2", "2/3", "2020", "90", nullptr));
    QVERIFY(writeTaggedWav(obs1Track3, "Obs Artist", "First Obs", "Obs 1 Track 3", "3/3", "2020", "100", nullptr));
    QVERIFY(writeTaggedWav(obs2Track1, "Obs Artist", "Second Obs", "Obs 2 Track 1", "1/2", "2019", nullptr, "0.80"));
    QVERIFY(writeTaggedWav(obs2Track2, "Obs Artist", "Second Obs", "Obs 2 Track 2", "2/2", "2019", nullptr, nullptr));

    // Concrete held release_* edition with duplicate file copies on slot 1:
    EditionFixture heldEdition;
    heldEdition.firstCopies = {root + u"/Held/01-copy-a.wav"_s, root + u"/Held/01-copy-b.wav"_s};
    heldEdition.second = root + u"/Held/02.wav"_s;
    for (const auto &copyPath : heldEdition.firstCopies)
        QVERIFY(taggedAudio(copyPath, "", "Held Opening", "1/2", "1/1"));
    QVERIFY(taggedAudio(heldEdition.second, "", "Held Second", "2/2", "1/1"));
    QVERIFY(seedEditions(stores.profile(), generation, root, {heldEdition}));

    const auto factory = [] { return new RuntimeTest::InertPlayback; };
    NavigationFixture desktop(factory, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    desktop.client()->post([root](AppCore &core) { QVERIFY(core.database()->saveScanRoot(scanRoot(root))); });
    QVERIFY(desktop.drain());
    desktop.showWindow();
    desktop.window()->resize(1160, 760);
    QVERIFY(awaitScan(desktop, root));

    const auto submitCore = [&](domain::CoreCommand command) -> bool {
        auto done = std::make_shared<std::atomic_bool>(false);
        auto ok = std::make_shared<std::atomic_bool>(false);
        desktop.client()->post([command = std::move(command), done, ok](AppCore &core) mutable {
            const auto sent = core.m_catalogueOwner->submit(&core, std::move(command),
                [done, ok](domain::CoreResult<domain::CoreCommandOutcome> result) {
                    ok->store(result.has_value());
                    done->store(true);
                });
            if (!sent) done->store(true);
        });
        return QTest::qWaitFor([&] { return done->load(); }, 5000) && ok->load();
    };
    const auto readCatalogue = [&](LibraryReader::CatalogueQuery query) -> Reply {
        QObject req;
        auto reply = std::make_shared<std::optional<Reply>>();
        desktop.reader()->localCatalogue(&req, 1, std::move(query), [reply](auto r) { *reply = std::move(r); });
        if (!QTest::qWaitFor([&] { return reply->has_value(); }, 10000))
            return Reply{.error = {u"timeout"_s, u"Catalogue read timed out"_s}};
        return std::move(**reply);
    };

    const auto artistsReply = readCatalogue({Page::Artists});
    QVERIFY2(artistsReply.ok(), qPrintable(artistsReply.error.message));
    QString obsArtistKey;
    QString heldArtistKey;
    for (const auto &artist : artistsReply.value->artists) {
        if (artist.name == u"Obs Artist"_s) obsArtistKey = artist.browseId;
        if (artist.browseId == u"core-artist/"_s + heldEdition.artist) heldArtistKey = artist.browseId;
    }
    QVERIFY(!obsArtistKey.isEmpty());
    QVERIFY(!heldArtistKey.isEmpty());

    const auto installation = *domain::CoreStore::open(pair->corePath())->installation();
    const auto obsTracksReply = readCatalogue({Page::Tracks, obsArtistKey});
    QVERIFY2(obsTracksReply.ok(), qPrintable(obsTracksReply.error.message));
    QString obs1Track2Rec;
    QString obs1Track3Rec;
    for (const auto &track : obsTracksReply.value->tracks) {
        if (track.path == obs1Track2) obs1Track2Rec = track.localCatalogue->recording;
        if (track.path == obs1Track3) obs1Track3Rec = track.localCatalogue->recording;
    }
    QVERIFY(!obs1Track2Rec.isEmpty());
    QVERIFY(!obs1Track3Rec.isEmpty());

    // Set Core rating=40 on obs1Track2 (overrides file tag 90) and explicitly Clear obs1Track3 (must not resurrect tag 100).
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, obs1Track2Rec.toStdString(), 100, domain::RatingEdit{40}}, {}}));
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, obs1Track3Rec.toStdString(), 101, domain::RatingEdit{std::nullopt}}, {}}));

    // 1. Verify Page::Albums track-average calculation on core-obs-album/* display albums.
    {
        const auto albumsReply = readCatalogue({Page::Albums, obsArtistKey});
        QVERIFY2(albumsReply.ok(), qPrintable(albumsReply.error.message));
        QCOMPARE(albumsReply.value->albums.size(), 2);
        const Album *firstObs = nullptr;
        const Album *secondObs = nullptr;
        for (const auto &album : albumsReply.value->albums) {
            QVERIFY2(album.browseId.startsWith(u"core-obs-album/"_s), qPrintable(album.browseId));
            if (album.title == u"First Obs"_s) firstObs = &album;
            if (album.title == u"Second Obs"_s) secondObs = &album;
        }
        QVERIFY(firstObs && secondObs);
        QCOMPARE(firstObs->knownRatingCount, 2);
        QCOMPARE(firstObs->averageRating0To100, 60);
        QCOMPARE(firstObs->effectiveRating0To100, 60);
        QVERIFY(!firstObs->hasUserRating);

        QCOMPARE(secondObs->knownRatingCount, 1);
        QCOMPARE(secondObs->averageRating0To100, 80);
        QCOMPARE(secondObs->effectiveRating0To100, 80);
        QVERIFY(!secondObs->hasUserRating);
    }

    // 2. Verify concrete release_* precedence (Unobserved -> track average, Set -> explicit, Cleared -> unset)
    //    and multi-copy slot deduplication.
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, heldEdition.recording1.toStdString(), 110, domain::RatingEdit{100}}, {}}));
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, heldEdition.recording2.toStdString(), 111, domain::RatingEdit{40}}, {}}));
    {
        const auto heldAlbums = readCatalogue({Page::Albums, heldArtistKey});
        QVERIFY2(heldAlbums.ok(), qPrintable(heldAlbums.error.message));
        QCOMPARE(heldAlbums.value->albums.size(), 1);
        const auto &album = heldAlbums.value->albums.first();
        QCOMPARE(album.browseId, heldEdition.release);
        QCOMPARE(album.trackCount, 2);
        QCOMPARE(album.knownRatingCount, 2);
        QCOMPARE(album.averageRating0To100, 70);
        QCOMPARE(album.effectiveRating0To100, 70);
        QVERIFY(!album.hasUserRating);
    }
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, heldEdition.release.toStdString(), 120, domain::RatingEdit{90}}, {}}));
    {
        const auto heldAlbums = readCatalogue({Page::Albums, heldArtistKey});
        QVERIFY2(heldAlbums.ok(), qPrintable(heldAlbums.error.message));
        const auto &album = heldAlbums.value->albums.first();
        QCOMPARE(album.averageRating0To100, 70);
        QCOMPARE(album.effectiveRating0To100, 90);
        QVERIFY(album.hasUserRating);
    }
    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, heldEdition.release.toStdString(), 121, domain::RatingEdit{std::nullopt}}, {}}));
    {
        const auto heldAlbums = readCatalogue({Page::Albums, heldArtistKey});
        QVERIFY2(heldAlbums.ok(), qPrintable(heldAlbums.error.message));
        const auto &album = heldAlbums.value->albums.first();
        QCOMPARE(album.averageRating0To100, 70);
        QCOMPARE(album.effectiveRating0To100, Rating::unset);
        QVERIFY(!album.hasUserRating);
    }

    // 3. Verify AlbumGrid sorting by Rating and live refresh in AlbumGrid + MusicExplorerView without collapsing.
    auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
    auto *grid = desktop.window()->findChild<AlbumGrid *>();
    auto *sync = desktop.window()->findChild<RatingSyncController *>();
    QVERIFY(sidebar && grid && sync);
    sync->setEditDebounceMs(0);

    grid->applyViewSettingsJson(uR"({"sortField":"rating","sortDescending":true})"_s);
    QTRY_VERIFY(sidebar->selectArtist(obsArtistKey));
    sidebar->activateCurrentArtist();
    QTRY_COMPARE(grid->rowCount(), 2);

    QTRY_COMPARE(grid->model()->index(0, 0).data(Qt::UserRole).toString(), u"Second Obs"_s);
    QCOMPARE(grid->model()->index(1, 0).data(Qt::UserRole).toString(), u"First Obs"_s);
    QCOMPARE(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), 80);
    QCOMPARE(grid->model()->index(1, 0).data(Qt::UserRole + 2).toInt(), 60);
    QVERIFY(grid->model()->index(0, 0).data(Qt::ToolTipRole).toString().contains(u"80/100"_s));
    QVERIFY(grid->model()->index(1, 0).data(Qt::ToolTipRole).toString().contains(u"60/100"_s));

    QVERIFY(triggerShortcut(desktop.window(), u"2"_s));
    QTRY_VERIFY(desktop.window()->findChild<MusicExplorerView *>());
    auto *explorer = desktop.window()->findChild<MusicExplorerView *>();
    QTRY_COMPARE(explorer->rowCount(), 2);

    QString firstObsKey;
    for (int row = 0; row < grid->rowCount(); ++row) {
        if (grid->model()->index(row, 0).data(Qt::UserRole).toString() == u"First Obs"_s) {
            firstObsKey = grid->model()->index(row, 0).data(Qt::UserRole + 15).toString();
            break;
        }
    }
    QVERIFY(!firstObsKey.isEmpty());
    explorer->selectAlbumTitle(firstObsKey, true);
    QTRY_COMPARE(explorer->expandedPanelCountForTests(), 1);
    QTRY_COMPARE(explorer->expandedAlbumKey(), firstObsKey);
    QTRY_COMPARE(explorer->trackRowCount(), 3);

    Track targetTrack;
    int targetRow = -1;
    for (int row = 0; row < explorer->trackRowCount(); ++row) {
        const Track candidate = panelTrack(explorer->inlineTrackTableForTests(), row);
        if (candidate.path == obs1Track2) {
            targetTrack = candidate;
            targetRow = row;
            break;
        }
    }
    QVERIFY(targetRow >= 0);
    explorer->inlineTrackTableForTests()->setCurrentRow(targetRow);
    QCOMPARE(explorer->inlineTrackTableForTests()->currentRow(), targetRow);

    // Rate track 2 from 40 to 100; First Obs average becomes (80 + 100) / 2 = 90.
    emit explorer->inlineTrackTableForTests()->trackRatingChanged(targetTrack, 100);
    QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);

    // Verify AlbumGrid re-sorts First Obs (90) above Second Obs (80) and MusicExplorerView updates live without collapsing.
    QTRY_COMPARE_WITH_TIMEOUT(grid->model()->index(0, 0).data(Qt::UserRole + 15).toString(), firstObsKey, 5000);
    QCOMPARE(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), 90);
    QVERIFY(grid->model()->index(0, 0).data(Qt::ToolTipRole).toString().contains(u"90/100"_s));
    QTRY_VERIFY_WITH_TIMEOUT([&] {
        for (int row = 0; row < explorer->rowCount(); ++row) {
            auto *card = explorer->cardWidgetForTests(row);
            if (card && card->toolTip().contains(u"3 tracks"_s) && card->toolTip().contains(u"90/100"_s))
                return true;
        }
        return false;
    }(), 5000);
    QCOMPARE(explorer->expandedPanelCountForTests(), 1);
    QCOMPARE(explorer->expandedAlbumKey(), firstObsKey);
    const int afterRow = explorer->inlineTrackTableForTests()->currentRow();
    QVERIFY(afterRow >= 0);
    const Track currentAfter = panelTrack(explorer->inlineTrackTableForTests(), afterRow);
    QCOMPARE(currentAfter.path, obs1Track2);
    QCOMPARE(currentAfter.effectiveRating0To100, 100);

    // 4. Direct committed EditAnnotation and EditLocalRating commands live-refresh
    //    the already-open AlbumGrid and MusicExplorerView (including expanded inline
    //    track rows even when album sort order stays unchanged).
    explorer->applyAlbumGridViewSettingsJson(uR"({"sortField":"title","sortDescending":false})"_s);
    QCOMPARE(explorer->expandedPanelCountForTests(), 1);
    QCOMPARE(explorer->expandedAlbumKey(), firstObsKey);
    QTRY_COMPARE_WITH_TIMEOUT(panelTrack(explorer->inlineTrackTableForTests(),
        explorer->inlineTrackTableForTests()->currentRow()).path, obs1Track2, 5000);
    QCOMPARE(panelTrack(explorer->inlineTrackTableForTests(),
        explorer->inlineTrackTableForTests()->currentRow()).effectiveRating0To100, 100);

    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, obs1Track2Rec.toStdString(), 150, domain::RatingEdit{20}}, {}}));
    QTRY_COMPARE_WITH_TIMEOUT(grid->model()->index(0, 0).data(Qt::UserRole).toString(), u"Second Obs"_s, 5000);
    QCOMPARE(grid->model()->index(1, 0).data(Qt::UserRole + 15).toString(), firstObsKey);
    QCOMPARE(grid->model()->index(1, 0).data(Qt::UserRole + 2).toInt(), 50);
    QTRY_VERIFY_WITH_TIMEOUT([&] {
        for (int row = 0; row < explorer->rowCount(); ++row) {
            auto *card = explorer->cardWidgetForTests(row);
            if (card && card->toolTip().contains(u"3 tracks"_s) && card->toolTip().contains(u"50/100"_s))
                return true;
        }
        return false;
    }(), 5000);
    QCOMPARE(explorer->expandedPanelCountForTests(), 1);
    QCOMPARE(explorer->expandedAlbumKey(), firstObsKey);
    QTRY_COMPARE_WITH_TIMEOUT([&] {
        const int row = explorer->inlineTrackTableForTests()->currentRow();
        return row >= 0 ? panelTrack(explorer->inlineTrackTableForTests(), row).effectiveRating0To100 : -2;
    }(), 20, 5000);
    QCOMPARE(panelTrack(explorer->inlineTrackTableForTests(),
        explorer->inlineTrackTableForTests()->currentRow()).path, obs1Track2);

    explorer->applyAlbumGridViewSettingsJson(uR"({"sortField":"rating","sortDescending":true})"_s);
    {
        const auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core);
        const auto nativePath = QFile::encodeName(obs1Track2).toStdString();
        auto selection = core->ratingSelection(nativePath);
        QVERIFY(selection && *selection);
        const auto witness = scanPathWitness(nativePath);
        QVERIFY(witness);
        (*selection)->selectedSource = *witness;
        QVERIFY(submitCore({md::TypeId::mint("edit").format(),
            domain::EditLocalRating{**selection, 160, domain::RatingEdit{100}}, {}}));
    }
    QTRY_COMPARE_WITH_TIMEOUT(grid->model()->index(0, 0).data(Qt::UserRole + 15).toString(), firstObsKey, 5000);
    QCOMPARE(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), 90);
    QTRY_VERIFY_WITH_TIMEOUT([&] {
        for (int row = 0; row < explorer->rowCount(); ++row) {
            auto *card = explorer->cardWidgetForTests(row);
            if (card && card->toolTip().contains(u"3 tracks"_s) && card->toolTip().contains(u"90/100"_s))
                return true;
        }
        return false;
    }(), 5000);
    QCOMPARE(explorer->expandedPanelCountForTests(), 1);
    QCOMPARE(explorer->expandedAlbumKey(), firstObsKey);
    QTRY_COMPARE_WITH_TIMEOUT([&] {
        const int row = explorer->inlineTrackTableForTests()->currentRow();
        return row >= 0 ? panelTrack(explorer->inlineTrackTableForTests(), row).effectiveRating0To100 : -2;
    }(), 100, 5000);
    QCOMPARE(panelTrack(explorer->inlineTrackTableForTests(),
        explorer->inlineTrackTableForTests()->currentRow()).path, obs1Track2);

    // 5. A rejected pending release edit must reconcile against a concurrent direct
    //    Core commit rather than reverting open album views to the stale pre-edit state.
    QTRY_VERIFY(sidebar->selectArtist(heldArtistKey));
    sidebar->activateCurrentArtist();
    QTRY_COMPARE(grid->rowCount(), 1);
    QTRY_COMPARE(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), Rating::unset);
    QTRY_COMPARE(explorer->rowCount(), 1);

    sync->setEditDebounceMs(5000);
    sync->applyReleaseRating(heldEdition.release, 70);
    QTRY_COMPARE(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), 70);
    QVERIFY(sync->hasPendingEdits());
    // Fence the reader lane so personalAnnotations initialization captures the Cleared head before the direct write.
    QVERIFY(readCatalogue({Page::Albums, heldArtistKey}).ok());
    QTest::qWait(50);

    QVERIFY(submitCore({md::TypeId::mint("edit").format(),
        domain::EditAnnotation{installation.listener, heldEdition.release.toStdString(), 170, domain::RatingEdit{20}}, {}}));
    QVERIFY(desktop.drain());
    QCOMPARE(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), 70);

    desktop.window()->statusBar()->clearMessage();
    sync->flushPendingEdits(false);
    QTRY_VERIFY_WITH_TIMEOUT(!sync->hasPendingEdits(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(desktop.window()->statusBar()->currentMessage().contains(u"could not be saved"_s), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(grid->model()->index(0, 0).data(Qt::UserRole + 2).toInt(), 20, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(explorer->cardWidgetForTests(0)->toolTip().contains(u"20/100"_s), 5000);

    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::unknownAndAlbumlessGrouping()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const auto writeWavWithTags = [](const QString &path, const TagLib::PropertyMap &tags) {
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
        if (tags.isEmpty()) return true;
        const auto native = QFile::encodeName(path);
        TagLib::FileRef ref(native.constData(), false);
        return !ref.isNull() && ref.file()->setProperties(tags).isEmpty() && ref.file()->save();
    };

    const auto root = media.filePath(u"Library"_s);
    // 1. Two untagged folders (2 tracks each) -> 1 Unknown artist, 2 directory-grouped Unknown release cards.
    QVERIFY(writeWavWithTags(root + u"/UntaggedA/01.wav"_s, {}));
    QVERIFY(writeWavWithTags(root + u"/UntaggedA/02.wav"_s, {}));
    QVERIFY(writeWavWithTags(root + u"/UntaggedB/01.wav"_s, {}));
    QVERIFY(writeWavWithTags(root + u"/UntaggedB/02.wav"_s, {}));

    // 2. Folder with ALBUM tag only (no ARTIST/ALBUMARTIST) -> same Unknown artist row, 1 titled card.
    TagLib::PropertyMap ost1;
    ost1.insert("ALBUM", TagLib::String("Artistless OST"));
    ost1.insert("TITLE", TagLib::String("Track One"));
    TagLib::PropertyMap ost2;
    ost2.insert("ALBUM", TagLib::String("Artistless OST"));
    ost2.insert("TITLE", TagLib::String("Track Two"));
    QVERIFY(writeWavWithTags(root + u"/ArtistlessOst/01.wav"_s, ost1));
    QVERIFY(writeWavWithTags(root + u"/ArtistlessOst/02.wav"_s, ost2));

    // 3. Artist with a tagged album AND two albumless singles -> 1 artist row (zero duplicates).
    TagLib::PropertyMap alb1;
    alb1.insert("ARTIST", TagLib::String("VEiiLA"));
    alb1.insert("ALBUMARTIST", TagLib::String("VEiiLA"));
    alb1.insert("ALBUM", TagLib::String("Dive"));
    alb1.insert("TITLE", TagLib::String("Dive"));
    alb1.insert("TRACKNUMBER", TagLib::String("1/2"));
    alb1.insert("DISCNUMBER", TagLib::String("1/1"));
    TagLib::PropertyMap alb2 = alb1;
    alb2.replace("TITLE", TagLib::String("No Cry"));
    alb2.replace("TRACKNUMBER", TagLib::String("2/2"));
    QVERIFY(writeWavWithTags(root + u"/VEiiLA/Dive/01.wav"_s, alb1));
    QVERIFY(writeWavWithTags(root + u"/VEiiLA/Dive/02.wav"_s, alb2));

    TagLib::PropertyMap single1;
    single1.insert("ARTIST", TagLib::String("VEiiLA"));
    single1.insert("TITLE", TagLib::String("Don't Fool Yourself (single)"));
    TagLib::PropertyMap single2;
    single2.insert("ARTIST", TagLib::String("VEiiLA"));
    single2.insert("TITLE", TagLib::String("Push The Pedal (single)"));
    QVERIFY(writeWavWithTags(root + u"/VEiiLA/Singles/01.wav"_s, single1));
    QVERIFY(writeWavWithTags(root + u"/VEiiLA/Singles/02.wav"_s, single2));

    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    desktop.client()->post([root](AppCore &core) { QVERIFY(core.database()->saveScanRoot(scanRoot(root))); });
    QVERIFY(desktop.drain());
    desktop.showWindow();
    QVERIFY(awaitScan(desktop, root));

    using Page = LibraryReader::CatalogueQuery::Page;
    const auto readCatalogue = [&](LibraryReader::CatalogueQuery query) {
        QObject ctx;
        std::optional<Async::Result<LibraryReader::CatalogueRows>> out;
        desktop.reader()->localCatalogue(&ctx, 1, std::move(query), [&](auto res) { out = std::move(res); });
        const bool ready = QTest::qWaitFor([&] { return out.has_value(); }, 10000);
        Q_ASSERT(ready);
        return out.value();
    };

    const auto artistsRes = readCatalogue({Page::Artists});
    QVERIFY(artistsRes.ok());
    QCOMPARE(artistsRes.value->artists.size(), 2);

    QString unknownKey, veiilaKey;
    for (const auto &artist : artistsRes.value->artists) {
        if (artist.name == u"Unknown artist"_s) {
            unknownKey = artist.browseId;
            QCOMPARE(artist.browseId, u"core-unknown-artist"_s);
            QCOMPARE(artist.albumCount, 3);
        } else if (artist.name == u"VEiiLA"_s) {
            veiilaKey = artist.browseId;
            QCOMPARE(artist.browseId, u"core-obs-artist/veiila"_s);
            QCOMPARE(artist.albumCount, 2);
        }
    }
    QVERIFY(!unknownKey.isEmpty() && !veiilaKey.isEmpty());

    const auto unknownAlbums = readCatalogue({Page::Albums, unknownKey});
    QVERIFY(unknownAlbums.ok());
    QCOMPARE(unknownAlbums.value->albums.size(), 3);
    int unknownReleaseCards = 0, ostCards = 0;
    QString untaggedAlbumKey;
    for (const auto &album : unknownAlbums.value->albums) {
        QVERIFY(album.browseId.startsWith(u"core-obs-album/"_s));
        QCOMPARE(album.trackCount, 2);
        if (album.title == u"Unknown release"_s) {
            ++unknownReleaseCards;
            QVERIFY(album.browseDetail == root + u"/UntaggedA"_s || album.browseDetail == root + u"/UntaggedB"_s);
            if (album.browseDetail == root + u"/UntaggedA"_s) untaggedAlbumKey = album.browseId;
        } else if (album.title == u"Artistless OST"_s) {
            ++ostCards;
        }
    }
    QCOMPARE(unknownReleaseCards, 2);
    QCOMPARE(ostCards, 1);
    QVERIFY(!untaggedAlbumKey.isEmpty());

    const auto untaggedTracks = readCatalogue({Page::Tracks, unknownKey, {untaggedAlbumKey}});
    QVERIFY(untaggedTracks.ok());
    QCOMPARE(untaggedTracks.value->tracks.size(), 2);
    QCOMPARE(untaggedTracks.value->tracks.at(0).path, root + u"/UntaggedA/01.wav"_s);
    QCOMPARE(untaggedTracks.value->tracks.at(1).path, root + u"/UntaggedA/02.wav"_s);

    const auto veiilaAlbums = readCatalogue({Page::Albums, veiilaKey});
    QVERIFY(veiilaAlbums.ok());
    QCOMPARE(veiilaAlbums.value->albums.size(), 2);
    QString singlesAlbumKey;
    for (const auto &album : veiilaAlbums.value->albums) {
        QVERIFY(album.browseId.startsWith(u"core-obs-album/"_s));
        QCOMPARE(album.trackCount, 2);
        if (album.title == u"Unknown release"_s) singlesAlbumKey = album.browseId;
    }
    QVERIFY(!singlesAlbumKey.isEmpty());

    // Verify playing an albumless single from the merged artist row works end to end.
    auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
    auto *grid = desktop.window()->findChild<AlbumGrid *>();
    auto *table = desktop.window()->findChild<TrackTable *>();
    QVERIFY(sidebar && grid && table);
    QTRY_COMPARE(sidebar->rowCount(), 2);
    QVERIFY(sidebar->selectArtist(veiilaKey));
    sidebar->activateCurrentArtist();
    QTRY_COMPARE(grid->rowCount(), 2);
    for (int row = 0; row < grid->rowCount(); ++row) {
        grid->setCurrentRow(row);
        if (grid->currentAlbumKey() == singlesAlbumKey) break;
    }
    QCOMPARE(grid->currentAlbumKey(), singlesAlbumKey);
    grid->activateCurrentAlbum();
    QTRY_COMPARE(table->rowCount(), 2);
    table->setCurrentRow(0);
    table->activateCurrentTrack();
    QTRY_COMPARE(desktop.client()->player()->queue().size(), 1);
    QCOMPARE(desktop.client()->player()->currentTrack().path, root + u"/VEiiLA/Singles/01.wav"_s);

    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::multiArtistSplitAndSidebarGrouping()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([previous] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));

    const auto writeWavWithTags = [](const QString &path, const TagLib::PropertyMap &tags) {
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
        TagLib::FileRef ref(native.constData(), false);
        return !ref.isNull() && ref.file()->setProperties(tags).isEmpty() && ref.file()->save();
    };

    const auto root = media.filePath(u"Library"_s);
    // 1. Collaborative release with two album artists (multi-valued tag, no explicit join phrase)
    // and two tracks with different track artists, genres, and composers.
    TagLib::PropertyMap collab1;
    collab1.insert("ALBUMARTIST", TagLib::StringList{"ACCVSED", "The Narrator"});
    collab1.insert("ARTIST", TagLib::StringList{"ACCVSED", "Guest Alpha"});
    collab1.insert("ALBUM", TagLib::String("Split Signal"));
    collab1.insert("TITLE", TagLib::String("Signal One"));
    collab1.insert("GENRE", TagLib::String("Metalcore"));
    collab1.insert("DATE", TagLib::String("2025-04-01"));
    collab1.insert("COMPOSER", TagLib::String("Composer A"));
    collab1.insert("TRACKNUMBER", TagLib::String("1/2"));
    collab1.insert("DISCNUMBER", TagLib::String("1/1"));

    TagLib::PropertyMap collab2;
    collab2.insert("ALBUMARTIST", TagLib::StringList{"ACCVSED", "The Narrator"});
    collab2.insert("ARTIST", TagLib::String("The Narrator"));
    collab2.insert("ALBUM", TagLib::String("Split Signal"));
    collab2.insert("TITLE", TagLib::String("Signal Two"));
    collab2.insert("GENRE", TagLib::String("Post-Hardcore"));
    collab2.insert("DATE", TagLib::String("2025-04-01"));
    collab2.insert("COMPOSER", TagLib::String("Composer B"));
    collab2.insert("TRACKNUMBER", TagLib::String("2/2"));
    collab2.insert("DISCNUMBER", TagLib::String("1/1"));

    // 2. Solo release by ACCVSED from an earlier year.
    TagLib::PropertyMap solo;
    solo.insert("ALBUMARTIST", TagLib::String("ACCVSED"));
    solo.insert("ARTIST", TagLib::String("ACCVSED"));
    solo.insert("ALBUM", TagLib::String("Solo Horizon"));
    solo.insert("TITLE", TagLib::String("Horizon"));
    solo.insert("GENRE", TagLib::String("Metalcore"));
    solo.insert("DATE", TagLib::String("2022"));
    solo.insert("COMPOSER", TagLib::String("Composer A"));
    solo.insert("TRACKNUMBER", TagLib::String("1/1"));
    solo.insert("DISCNUMBER", TagLib::String("1/1"));

    QVERIFY(writeWavWithTags(root + u"/Collab/01.wav"_s, collab1));
    QVERIFY(writeWavWithTags(root + u"/Collab/02.wav"_s, collab2));
    QVERIFY(writeWavWithTags(root + u"/Solo/01.wav"_s, solo));

    NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
    QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
    desktop.client()->post([root](AppCore &core) { QVERIFY(core.database()->saveScanRoot(scanRoot(root))); });
    QVERIFY(desktop.drain());
    desktop.showWindow();
    QVERIFY(awaitScan(desktop, root));

    using Page = LibraryReader::CatalogueQuery::Page;
    const auto readCatalogue = [&](LibraryReader::CatalogueQuery query) {
        QObject ctx;
        std::optional<Async::Result<LibraryReader::CatalogueRows>> out;
        desktop.reader()->localCatalogue(&ctx, 1, std::move(query), [&](auto res) { out = std::move(res); });
        const bool ready = QTest::qWaitFor([&] { return out.has_value(); }, 10000);
        Q_ASSERT(ready);
        return out.value();
    };

    // Default mode (AlbumArtist): ACCVSED (2 albums) and The Narrator (1 album), no combined row.
    const auto splitArtists = readCatalogue({Page::Artists, {}, {}, false, {}, true, false, BrowseGroupMode::AlbumArtist});
    QVERIFY(splitArtists.ok());
    QCOMPARE(splitArtists.value->artists.size(), 2);
    QString accvsedKey, narratorKey;
    for (const auto &artist : splitArtists.value->artists) {
        if (artist.name == u"ACCVSED"_s) {
            accvsedKey = artist.browseId;
            QCOMPARE(artist.albumCount, 2);
        } else if (artist.name == u"The Narrator"_s) {
            narratorKey = artist.browseId;
            QCOMPARE(artist.albumCount, 1);
        }
    }
    QVERIFY(!accvsedKey.isEmpty() && !narratorKey.isEmpty());

    // Collaborative album appears under both artists with full "; "-separated credit (never " / ").
    const auto narratorAlbums = readCatalogue({Page::Albums, narratorKey, {}, false, {}, true, false, BrowseGroupMode::AlbumArtist});
    QVERIFY(narratorAlbums.ok());
    QCOMPARE(narratorAlbums.value->albums.size(), 1);
    const Album collabCard = narratorAlbums.value->albums.first();
    QCOMPARE(collabCard.title, u"Split Signal"_s);
    QCOMPARE(collabCard.albumArtistName, u"ACCVSED; The Narrator"_s);
    QCOMPARE(collabCard.trackCount, 2);

    const auto accvsedAlbums = readCatalogue({Page::Albums, accvsedKey, {}, false, {}, true, false, BrowseGroupMode::AlbumArtist});
    QVERIFY(accvsedAlbums.ok());
    QCOMPARE(accvsedAlbums.value->albums.size(), 2);
    bool foundCollabUnderAccvsed = false;
    for (const auto &album : accvsedAlbums.value->albums) {
        if (album.browseId == collabCard.browseId) {
            foundCollabUnderAccvsed = true;
            QCOMPARE(album.albumArtistName, u"ACCVSED; The Narrator"_s);
        }
    }
    QVERIFY(foundCollabUnderAccvsed);

    // Track artist credit uses "; " (never " / ") when multiple values have no explicit join phrase.
    const auto collabTracks = readCatalogue({Page::Tracks, narratorKey, {collabCard.browseId}, false, {}, true, false, BrowseGroupMode::AlbumArtist});
    QVERIFY(collabTracks.ok());
    QCOMPARE(collabTracks.value->tracks.size(), 2);
    QCOMPARE(collabTracks.value->tracks.at(0).artistName, u"ACCVSED; Guest Alpha"_s);
    QCOMPARE(collabTracks.value->tracks.at(0).albumArtistName, u"ACCVSED; The Narrator"_s);

    // Search index must not duplicate collaborative albums.
    {
        const auto selectedPath = domain::CorePath::checked(stores.profile(), generation);
        QVERIFY(selectedPath);
        auto core = domain::CoreStore::open(*selectedPath);
        QVERIFY(core);
        const auto rev = core->localCatalogueRevision();
        QVERIFY(rev);
        const auto browse = LocalCatalogue::makeBrowseIndex(*core, *rev, std::vector<std::string>{root.toStdString()}, true, [] { return false; });
        QCOMPARE(browse.albums.size(), 2);
    }

    // AlbumArtistCombined mode keeps the full credit as a distinct sidebar row.
    const auto combinedArtists = readCatalogue({Page::Artists, {}, {}, false, {}, true, false, BrowseGroupMode::AlbumArtistCombined});
    QVERIFY(combinedArtists.ok());
    QCOMPARE(combinedArtists.value->artists.size(), 2);
    QStringList combinedNames;
    for (const auto &artist : combinedArtists.value->artists) combinedNames.push_back(artist.name);
    QVERIFY(combinedNames.contains(u"ACCVSED"_s));
    QVERIFY(combinedNames.contains(u"ACCVSED; The Narrator"_s));

    // TrackArtist mode includes Guest Alpha and narrows Split Signal to only the matching track.
    const auto trackArtists = readCatalogue({Page::Artists, {}, {}, false, {}, true, false, BrowseGroupMode::TrackArtist});
    QVERIFY(trackArtists.ok());
    QString guestKey;
    for (const auto &artist : trackArtists.value->artists) {
        if (artist.name == u"Guest Alpha"_s) {
            guestKey = artist.browseId;
            QCOMPARE(artist.albumCount, 1);
        }
    }
    QVERIFY(!guestKey.isEmpty());
    const auto guestAlbums = readCatalogue({Page::Albums, guestKey, {}, false, {}, true, false, BrowseGroupMode::TrackArtist});
    QVERIFY(guestAlbums.ok());
    QCOMPARE(guestAlbums.value->albums.size(), 1);
    QCOMPARE(guestAlbums.value->albums.first().trackCount, 1);
    const auto guestTracks = readCatalogue({Page::Tracks, guestKey, {}, false, {}, true, false, BrowseGroupMode::TrackArtist});
    QVERIFY(guestTracks.ok());
    QCOMPARE(guestTracks.value->tracks.size(), 1);
    QCOMPARE(guestTracks.value->tracks.first().title, u"Signal One"_s);

    // Genre mode filters album tracks to matching genre.
    const auto genres = readCatalogue({Page::Artists, {}, {}, false, {}, true, false, BrowseGroupMode::Genre});
    QVERIFY(genres.ok());
    QString postHardcoreKey;
    for (const auto &entry : genres.value->artists) {
        if (entry.name == u"Post-Hardcore"_s) {
            postHardcoreKey = entry.browseId;
            QCOMPARE(entry.albumCount, 1);
        }
    }
    QVERIFY(!postHardcoreKey.isEmpty());
    const auto genreTracks = readCatalogue({Page::Tracks, postHardcoreKey, {}, false, {}, true, false, BrowseGroupMode::Genre});
    QVERIFY(genreTracks.ok());
    QCOMPARE(genreTracks.value->tracks.size(), 1);
    QCOMPARE(genreTracks.value->tracks.first().title, u"Signal Two"_s);

    // Year mode sorts years descending (2025 before 2022).
    const auto years = readCatalogue({Page::Artists, {}, {}, false, {}, true, false, BrowseGroupMode::Year});
    QVERIFY(years.ok());
    QCOMPARE(years.value->artists.size(), 2);
    QCOMPARE(years.value->artists.at(0).name, u"2025"_s);
    QCOMPARE(years.value->artists.at(1).name, u"2022"_s);

    // Composer mode groups by work composer and narrows Split Signal tracks.
    const auto composers = readCatalogue({Page::Artists, {}, {}, false, {}, true, false, BrowseGroupMode::Composer});
    QVERIFY(composers.ok());
    QString composerBKey;
    for (const auto &entry : composers.value->artists) {
        if (entry.name == u"Composer B"_s) {
            composerBKey = entry.browseId;
            QCOMPARE(entry.albumCount, 1);
        }
    }
    QVERIFY(!composerBKey.isEmpty());
    const auto composerTracks = readCatalogue({Page::Tracks, composerBKey, {}, false, {}, true, false, BrowseGroupMode::Composer});
    QVERIFY(composerTracks.ok());
    QCOMPARE(composerTracks.value->tracks.size(), 1);
    QCOMPARE(composerTracks.value->tracks.first().title, u"Signal Two"_s);

    // UI wiring: ArtistSidebar top group button removed (grouping lives in context menu) + mode switching + settings JSON round-trip.
    auto *sidebar = desktop.window()->findChild<ArtistSidebar *>();
    auto *grid = desktop.window()->findChild<AlbumGrid *>();
    auto *table = desktop.window()->findChild<TrackTable *>();
    QVERIFY(sidebar && grid && table);
    auto *groupButton = sidebar->findChild<QToolButton *>(u"ArtistSidebarGroupButton"_s);
    QVERIFY(groupButton == nullptr);
    QCOMPARE(sidebar->groupMode(), BrowseGroupMode::AlbumArtist);
    QTRY_COMPARE(sidebar->rowCount(), 2);

    sidebar->setGroupMode(BrowseGroupMode::Year);
    QTRY_COMPARE(sidebar->rowCount(), 2);
    QTRY_COMPARE(sidebar->currentArtistName(), u"2025"_s);
    QVERIFY(sidebar->viewSettingsJson().contains(u"\"groupBy\":\"year\""_s));
    QTRY_COMPARE(grid->rowCount(), 1);
    QTRY_COMPARE(table->rowCount(), 2);

    sidebar->setGroupMode(BrowseGroupMode::Genre);
    QTRY_VERIFY(sidebar->selectArtist(postHardcoreKey));
    sidebar->activateCurrentArtist();
    QTRY_COMPARE(table->rowCount(), 1);
    QCOMPARE(panelTrack(table, 0).title, u"Signal Two"_s);

    sidebar->resetViewSettings();
    QCOMPARE(sidebar->groupMode(), BrowseGroupMode::AlbumArtist);
    QTRY_COMPARE(sidebar->rowCount(), 2);

    QVERIFY(desktop.shutdown());
}

void LocalFileExplorerTest::fileSummaryBackfillAndActiveRatingsParity()
{
    using domain::PersonalState;
    namespace md = muzaiten::musicdata;

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const QScopeGuard restore([priorRoot] { qputenv("MUZAITEN_STATE_ROOT", priorRoot); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    QVERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    const auto writeWav = [](const QString &path, const char *title, const char *artist,
        const char *album, const char *trackPos, const char *date, const char *fmpsTag) -> bool {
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
        tags.insert("ARTIST", TagLib::String(artist));
        tags.insert("ALBUMARTIST", TagLib::String("Summary Band"));
        tags.insert("ALBUM", TagLib::String(album));
        tags.insert("TRACKNUMBER", TagLib::String(trackPos));
        tags.insert("DISCNUMBER", TagLib::String("1/1"));
        tags.insert("DATE", TagLib::String(date));
        tags.insert("GENRE", TagLib::String("Synth-Pop; Indie Rock"));
        tags.insert("MEDIA", TagLib::String("Vinyl"));
        tags.insert("MUSICBRAINZ_TRACKID", TagLib::String("11111111-2222-3333-4444-555555555555"));
        tags.insert("MUSICBRAINZ_RELEASEGROUPID", TagLib::String("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));
        if (fmpsTag && *fmpsTag) tags.insert("FMPS_RATING", TagLib::String(fmpsTag));
        return file.file()->setProperties(tags).isEmpty() && file.file()->save();
    };

    const QString root = media.filePath(u"Library"_s);
    const QString path1 = root + u"/Album/01.wav"_s;
    const QString path2 = root + u"/Album/02.wav"_s;
    const QString path3 = root + u"/Album/03.wav"_s;
    const QString path4 = root + u"/Album/04.wav"_s;
    QVERIFY(writeWav(path1, "First Song", "Artist One", "Summary Album", "1/4", "2024", "0.8"));
    QVERIFY(writeWav(path2, "Second Song", "Artist Two", "Summary Album", "2/4", "2024", "0.6"));
    QVERIFY(writeWav(path3, "Third Song", "Artist Three", "Summary Album", "3/4", "2024", nullptr));
    QVERIFY(writeWav(path4, "Fourth Song", "Artist Four", "Summary Album", "4/4", "2024", "0.7"));

    std::string listener;
    std::string rec1, rec2, rec3, rec4;
    std::vector<domain::FilePlacementHandle> handles;
    QVector<Search::SearchRecord> withSummaries;

    {
        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.client()->post([root](AppCore &core) {
            QVERIFY(core.database()->saveScanRoot(scanRoot(root)));
        });
        QVERIFY(desktop.drain());
        QVERIFY(awaitScan(desktop, root));

        const auto submitCore = [&](domain::CoreCommand command) -> bool {
            auto done = std::make_shared<std::atomic_bool>(false);
            auto ok = std::make_shared<std::atomic_bool>(false);
            desktop.client()->post([command = std::move(command), done, ok](AppCore &core) mutable {
                const auto sent = core.m_catalogueOwner->submit(&core, std::move(command),
                    [done, ok](domain::CoreResult<domain::CoreCommandOutcome> result) {
                        ok->store(result.has_value());
                        done->store(true);
                    });
                if (!sent) done->store(true);
            });
            return QTest::qWaitFor([&] { return done->load(); }, 10000) && ok->load();
        };

        auto coreRo = domain::CoreStore::open(pair->corePath());
        QVERIFY(coreRo);
        listener = coreRo->installation()->listener;

        const auto scannedRoot = coreRo->fileRoot(QFile::encodeName(root).toStdString());
        QVERIFY(scannedRoot && *scannedRoot);
        const auto placements = coreRo->filePlacements((**scannedRoot).root, {}, 16);
        QVERIFY(placements && placements->size() == 4);
        for (const auto &placement : *placements) handles.push_back(placement.handle);

        rec1 = *coreRo->currentObservedRecordingForPath(QFile::encodeName(path1).toStdString());
        rec2 = *coreRo->currentObservedRecordingForPath(QFile::encodeName(path2).toStdString());
        rec3 = *coreRo->currentObservedRecordingForPath(QFile::encodeName(path3).toStdString());
        rec4 = *coreRo->currentObservedRecordingForPath(QFile::encodeName(path4).toStdString());
        QVERIFY(!rec1.empty() && !rec2.empty() && !rec3.empty() && !rec4.empty());

        // Set Core rating on rec1 (95, overrides file 80); Set then Clear rec2 (overrides file 60 -> unset).
        QVERIFY(submitCore({md::TypeId::mint("edit").format(),
            domain::EditAnnotation{listener, rec1, 100, domain::RatingEdit{95}}, {}}));
        QVERIFY(submitCore({md::TypeId::mint("edit").format(),
            domain::EditAnnotation{listener, rec2, 101, domain::RatingEdit{50}}, {}}));
        QVERIFY(submitCore({md::TypeId::mint("edit").format(),
            domain::EditAnnotation{listener, rec2, 102, domain::RatingEdit{std::nullopt}}, {}}));

        // Verify ops_file_summary was populated during capture and activeRatings/allActiveRatings match personalViews.
        coreRo = domain::CoreStore::open(pair->corePath());
        QVERIFY(coreRo);
        const std::vector<std::string> subjects{rec1, rec2, rec3, rec4};
        const auto personal = coreRo->personalViews(listener, subjects);
        const auto active = coreRo->activeRatings(listener, subjects);
        const auto allActive = coreRo->allActiveRatings(listener);
        QVERIFY(personal && active && allActive);
        QCOMPARE(active->size(), personal->size());
        for (std::size_t i = 0; i < subjects.size(); ++i) {
            QCOMPARE((*active)[i].state, (*personal)[i].active.state);
            QCOMPARE((*active)[i].score, (*personal)[i].active.score);
            QCOMPARE((*active)[i].revision, (*personal)[i].active.revision);
            QCOMPARE((*active)[i].reason, (*personal)[i].active.reason);
            const auto found = allActive->find(subjects[i]);
            if ((*personal)[i].active.state == PersonalState::Unobserved) {
                QVERIFY(found == allActive->end());
            } else {
                QVERIFY(found != allActive->end());
                QCOMPARE(found->second.state, (*personal)[i].active.state);
                QCOMPARE(found->second.score, (*personal)[i].active.score);
                QCOMPARE(found->second.revision, (*personal)[i].active.revision);
            }
        }
        QCOMPARE((*active)[0].state, PersonalState::Set);
        QCOMPARE((*active)[0].score, std::optional<unsigned>(95));
        QCOMPARE((*active)[1].state, PersonalState::Cleared);
        QCOMPARE((*active)[2].state, PersonalState::Unobserved);
        QCOMPARE((*active)[3].state, PersonalState::Unobserved);

        int summaryHits = 0, fallbackHits = 0;
        QVERIFY(coreRo->visitLocalFileRatings(handles,
            [&](std::size_t, int) { ++summaryHits; },
            [&](std::size_t, md::ByteView, std::int64_t) { ++fallbackHits; }).has_value());
        QCOMPARE(summaryHits, 4);
        QCOMPARE(fallbackHits, 0);

        int radioSummaryRows = 0;
        QVERIFY(coreRo->visitLocalFileSummaries(std::nullopt, [&](const domain::CoreStore::LocalFileSummaryRow &row) {
            QVERIFY(row.hasSummary);
            QVERIFY(row.hasRadioSummary);
            QCOMPARE(QString::fromUtf8(row.genres.data(), static_cast<qsizetype>(row.genres.size())),
                     u"synth-pop\x1findie rock"_s);
            QCOMPARE(QString::fromUtf8(row.mediaTags.data(), static_cast<qsizetype>(row.mediaTags.size())),
                     u"Vinyl"_s);
            QCOMPARE(QString::fromUtf8(row.mbRecordingId.data(), static_cast<qsizetype>(row.mbRecordingId.size())),
                     u"11111111-2222-3333-4444-555555555555"_s);
            QCOMPARE(QString::fromUtf8(row.mbReleaseGroupId.data(), static_cast<qsizetype>(row.mbReleaseGroupId.size())),
                     u"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"_s);
            ++radioSummaryRows;
        }).has_value());
        QCOMPARE(radioSummaryRows, 4);

        Database profileDb(u"summary-parity-with"_s);
        QVERIFY(profileDb.open(stores.library(false).path()));
        const Search::SelectedSearchSource source(profileDb, pair->corePath());
        withSummaries = source.read([] { return false; });
        QCOMPARE(withSummaries.size(), 4);
        QHash<QString, int> ratingsByPath;
        for (const auto &rec : withSummaries) ratingsByPath.insert(rec.path, rec.rating0To100);
        QCOMPARE(ratingsByPath.value(path1), 95);
        QCOMPARE(ratingsByPath.value(path2), Rating::unset);
        QCOMPARE(ratingsByPath.value(path3), Rating::unset);
        QCOMPARE(ratingsByPath.value(path4), 70);

        QVERIFY(desktop.shutdown());
    }

    // Clear ops_file_summary to simulate a pre-backfill v28 database and verify fallback parity + incremental backfill.
    const QString coreFile = AppPaths::dataDir(stores.profile(), false)
        + u"/generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s;
    {
        sqlite3 *rawDb = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &rawDb, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
        const QScopeGuard closeDb([&] { sqlite3_close(rawDb); });
        int persist = 1;
        QCOMPARE(sqlite3_file_control(rawDb, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
        QCOMPARE(sqlite3_exec(rawDb, "DELETE FROM ops_file_summary; PRAGMA wal_checkpoint(TRUNCATE);",
            nullptr, nullptr, nullptr), SQLITE_OK);
    }

    {
        auto coreRo = domain::CoreStore::open(pair->corePath());
        QVERIFY(coreRo);
        int summaryHits = 0, fallbackHits = 0;
        QVERIFY(coreRo->visitLocalFileRatings(handles,
            [&](std::size_t, int) { ++summaryHits; },
            [&](std::size_t, md::ByteView, std::int64_t) { ++fallbackHits; }).has_value());
        QCOMPARE(summaryHits, 0);
        QVERIFY(fallbackHits >= 3);

        Database profileDb(u"summary-parity-with"_s);
        QVERIFY(profileDb.open(stores.library(false).path()));
        const Search::SelectedSearchSource source(profileDb, pair->corePath());
        const auto withoutSummaries = source.read([] { return false; });
        QCOMPARE(withoutSummaries.size(), withSummaries.size());
        const auto byPath = [](const QVector<Search::SearchRecord> &rows) {
            QHash<QString, Search::SearchRecord> map;
            for (const auto &row : rows) map.insert(row.path, row);
            return map;
        };
        const auto beforeMap = byPath(withSummaries);
        const auto afterMap = byPath(withoutSummaries);
        for (const auto &path : {path1, path2, path3, path4}) {
            QVERIFY(beforeMap.contains(path) && afterMap.contains(path));
            const auto &a = beforeMap.value(path);
            const auto &b = afterMap.value(path);
            QCOMPARE(b.title, a.title);
            QCOMPARE(b.artistName, a.artistName);
            QCOMPARE(b.albumArtistName, a.albumArtistName);
            QCOMPARE(b.albumTitle, a.albumTitle);
            QCOMPARE(b.date, a.date);
            QCOMPARE(b.trackNumber, a.trackNumber);
            QCOMPARE(b.discNumber, a.discNumber);
            QCOMPARE(b.durationMs, a.durationMs);
            QCOMPARE(b.sampleRateHz, a.sampleRateHz);
            QCOMPARE(b.bitrateKbps, a.bitrateKbps);
            QCOMPARE(b.channels, a.channels);
            QCOMPARE(b.bitDepth, a.bitDepth);
            QCOMPARE(b.codec, a.codec);
            QCOMPARE(b.rating0To100, a.rating0To100);
            QCOMPARE(b.localFile, a.localFile);
        }
    }

    // Backfill in chunks of 2 via DomainCoordinator and verify summary path is restored.
    {
        bool ready = false, openOk = false;
        domain::DomainCoordinator owner(*pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            ready = true;
            openOk = res.has_value();
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000));
        QVERIFY(openOk);

        const auto pump = [&](unsigned limit) -> std::optional<std::size_t> {
            std::optional<domain::CoreResult<std::size_t>> out;
            owner.backfillFileSummaries(nullptr, limit, [&](auto res) { out = std::move(res); });
            if (!QTest::qWaitFor([&] { return out.has_value(); }, 10000) || !out->has_value()) return std::nullopt;
            return **out;
        };
        QCOMPARE(pump(2), std::optional<std::size_t>(2));
        QCOMPARE(pump(2), std::optional<std::size_t>(2));
        QCOMPARE(pump(2), std::optional<std::size_t>(0));

        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    }

    {
        auto coreRo = domain::CoreStore::open(pair->corePath());
        QVERIFY(coreRo);
        int summaryHits = 0, fallbackHits = 0;
        QVERIFY(coreRo->visitLocalFileRatings(handles,
            [&](std::size_t, int) { ++summaryHits; },
            [&](std::size_t, md::ByteView, std::int64_t) { ++fallbackHits; }).has_value());
        QCOMPARE(summaryHits, 4);
        QCOMPARE(fallbackHits, 0);

        int radioSummaryRows = 0;
        QVERIFY(coreRo->visitLocalFileSummaries(std::nullopt, [&](const domain::CoreStore::LocalFileSummaryRow &row) {
            QVERIFY(row.hasSummary);
            QVERIFY(row.hasRadioSummary);
            QCOMPARE(QString::fromUtf8(row.genres.data(), static_cast<qsizetype>(row.genres.size())),
                     u"synth-pop\x1findie rock"_s);
            QCOMPARE(QString::fromUtf8(row.mediaTags.data(), static_cast<qsizetype>(row.mediaTags.size())),
                     u"Vinyl"_s);
            QCOMPARE(QString::fromUtf8(row.mbRecordingId.data(), static_cast<qsizetype>(row.mbRecordingId.size())),
                     u"11111111-2222-3333-4444-555555555555"_s);
            QCOMPARE(QString::fromUtf8(row.mbReleaseGroupId.data(), static_cast<qsizetype>(row.mbReleaseGroupId.size())),
                     u"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"_s);
            ++radioSummaryRows;
        }).has_value());
        QCOMPARE(radioSummaryRows, 4);
    }
}

QTEST_MAIN(LocalFileExplorerTest)
#include "test_local_file_explorer.moc"
