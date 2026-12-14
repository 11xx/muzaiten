#include "NavigationFixture.h"
#include "StoreFixtureFile.h"
#include "app/RecoveryFolder.h"
#include "core/MediaRef.h"
#include "ui/QueueStore.h"
#include "ui/QueueTable.h"
#include "ui/TrackClipboard.h"
#include "ui/DenseTableDelegate.h"
#include "domain/PortableMatch.h"
#include "ui/CatalogueTrackTable.h"
#include "ui/ExtensionCatalogueView.h"
#include "ui/PlaylistView.h"
#include "ui/PlayerBar.h"
#include "ui/NavigationBar.h"
#include "ui/QueuePlaylistDiffDialog.h"
#include "ui/QueueScreen.h"
#include "ui/QueueSnapshotStore.h"
#include "ui/RightSidebar.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "player/PlayerCore.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/QueueSession.h"
#include "reco/RadioSession.h"
#include "scrobble/LastFmApi.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzScrobbler.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"
#include "domain/CheckpointRestore.h"
#include "domain/CoreSchema.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionLibrary.h"
#include "ipc/IpcServer.h"
#include "musicdata/Framing.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"

#include <QComboBox>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <fstream>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPushButton>
#include <QRegularExpression>
#include <QShortcut>
#include <QSignalSpy>
#include <QTableView>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QCryptographicHash>
#include <QFile>
#include <QImage>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMutex>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <array>
#include <iostream>
#include <semaphore>
#include <sys/resource.h>
#include <sqlite3.h>

using namespace Qt::StringLiterals;
using namespace ExtensionCatalogue;

namespace {
const QString id = u"fixture.catalogue"_s;

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

struct Replies {
    QVector<Async::Result<Result>> values;
    Reply receive() { return [this](auto result) { values.append(std::move(result)); }; }
    [[nodiscard]] bool ready() { return QTest::qWaitFor([this] { return !values.isEmpty(); }); }
    const Page *page() const
    {
        return values.size() == 1 && values[0].ok() ? std::get_if<Page>(&values[0].value->content) : nullptr;
    }
    const Item *item() const
    {
        return values.size() == 1 && values[0].ok() ? std::get_if<Item>(&values[0].value->content) : nullptr;
    }
    QString error() const { return values.size() == 1 ? values[0].error.code : u"unexpected terminal count"_s; }
};

class Fixture {
public:
    QTemporaryDir root;
    RuntimeFixture runtime;

    bool start(bool artwork = false, bool second = false, const muzaiten::domain::GenerationId *catalogue = nullptr, bool nativeActions = false)
    {
        const QDir files(qEnvironmentVariable("MUZAITEN_CATALOGUE_FIXTURES"));
        const auto e0 = readFile(files.filePath(u"service_exchange.py"_s));
        const auto driver = readFile(files.filePath(u"extension_catalogue_fixture.py"_s));
        const auto manifests = root.filePath(u"data/extensions"_s);
        if (e0.isEmpty() || driver.isEmpty() || !QDir().mkpath(manifests)) return false;
        QFile executable(root.filePath(u"catalogue-fixture"_s));
        const auto script = "#!/usr/bin/python3\n" + e0 + "\n" + driver;
        if (!executable.open(QIODevice::WriteOnly) || executable.write(script) != script.size()
            || !executable.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        executable.close();
        auto extensions = QStringList{id};
        if (second) extensions.append(id + u".other"_s);
        for (const auto &extension : extensions) {
            auto optional = QJsonArray{capability};
            if (artwork) optional.append(ExtensionArtwork::capability);
            QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extension}, {u"name"_s, u"Synthetic Catalogue"_s}, {u"version"_s, u"1"_s},
                {u"executable"_s, executable.fileName()}, {u"args"_s, QJsonArray{extension}}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s}}, {u"optional_capabilities"_s, optional},
            };
            if (nativeActions) {
                manifest.insert(u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s});
                optional.append(u"actions"_s);
                manifest.insert(u"optional_capabilities"_s, optional);
                const auto action = [](const QString &name) {
                    return QJsonObject{{u"id"_s, name}, {u"label"_s, name}, {u"placement"_s, u"extensions-menu"_s},
                        {u"input"_s, u"none"_s}};
                };
                auto message = action(u"catalogue-message"_s);
                message.insert(u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s},
                    {u"fields"_s, QJsonArray{QJsonObject{{u"id"_s, u"text"_s}, {u"label"_s, u"Text"_s}, {u"kind"_s, u"text"_s}}}}});
                auto enqueue = action(u"catalogue-enqueue"_s);
                enqueue.insert(u"catalogue"_s, QJsonObject{{u"outcome"_s, u"enqueue"_s}});
                manifest.insert(u"actions"_s, QJsonArray{message, enqueue, action(u"legacy"_s)});
            }
            const auto bytes = QJsonDocument(manifest).toJson();
            QFile file(QDir(manifests).filePath(extension + u".extension.json"_s));
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) return false;
            if (!artwork) continue;
            const auto path = root.filePath(u"state/extensions/"_s + extension);
            if (!QDir().mkpath(path)) return false;
            QImage cover(512, 512, QImage::Format_RGB32);
            cover.fill(QColor(214, 38, 63));
            for (int y = 16; y < cover.height(); ++y) {
                auto *row = reinterpret_cast<QRgb *>(cover.scanLine(y));
                for (int x = 0; x < cover.width(); ++x)
                    row[x] = qRgb((x * 7 + y * 23) % 256, (x * 31 + y * 3) % 256, (x * 5 + y * 29) % 256);
            }
            QImageWriter jpeg(QDir(path).filePath(u"cover.jpg"_s));
            jpeg.setQuality(90);
            if (!jpeg.write(cover)) return false;
            QImageWriter progressive(QDir(path).filePath(u"progressive.jpg"_s));
            progressive.setProgressiveScanWrite(true);
            if (!progressive.write(cover)) return false;
        }
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        return runtime.start({}, 10000, catalogue) && QTest::qWaitFor([this] {
            return statusJson().value(u"storage_ready"_s).toBool();
        });
    }
    ExtensionHost &host() { return *runtime.core().extensionHost(); }
    ExtensionStatus status(const QString &extensionId = id)
    {
        for (const auto &extension : host().extensions())
            if (extension.id == extensionId) return extension;
        return {};
    }
    QJsonObject statusJson() { return host().handleIpc(u"extensions-status"_s, {}); }
    std::optional<ExtensionConnectionRef> connection(const QString &extension = id)
    {
        for (const auto &connection : status(extension).connections)
            if (connection.connected && !connection.retired) return connection.ref;
        return {};
    }
    bool ready(const QString &extension = id, const QString &service = capability)
    {
        const auto active = connection(extension);
        return active && std::ranges::any_of(status(extension).readiness, [&](const auto &ready) {
            return ready.capability == service && ready.connection == active
                && ready.state == ExtensionReadiness::State::Ready;
        });
    }
    bool connectHelper(bool grant = true, bool art = false, const QString &extension = id)
    {
        auto grants = grant ? QStringList{capability} : QStringList{};
        if (art) grants.append(ExtensionArtwork::capability);
        if (!host().setEnabled(extension, true, false, grants)) return false;
        return host().handleIpc(u"extensions-connect"_s, {{u"id"_s, extension}}).value(u"ok"_s).toBool()
            && QTest::qWaitFor([&] { return grant ? ready(extension) && (!art || ready(extension, ExtensionArtwork::capability))
                                                 : connection(extension).has_value(); });
    }
    Async::RequestId request(QObject &owner, Query query, Replies &done, const QString &extension = id)
    {
        return host().requestCatalogue(owner, extension, connection(extension).value_or(ExtensionConnectionRef{}),
                                       std::move(query), done.receive());
    }
    QStringList checks()
    {
        return QString::fromUtf8(readFile(state(u"checks"_s))).split(u'\n', Qt::SkipEmptyParts);
    }
    qsizetype sent()
    {
        return std::ranges::count_if(checks(), [](const auto &line) { return line.startsWith(u"request:"_s); });
    }
    QString state(const QString &file) const
    {
        return root.filePath(u"state/extensions/"_s + id + u"/"_s + file);
    }
    bool cleanDiagnostics()
    {
        const auto log = readFile(root.filePath(u"cache/extensions/"_s + id + u"/host.log"_s));
        const auto status = QJsonDocument(statusJson()).toJson();
        return !log.contains("sentinel") && !status.contains("sentinel")
            && !status.contains(root.filePath(u"cache/extensions"_s).toUtf8());
    }
    bool stagedArtworkAbsent(const QString &extension = id)
    {
        const QDir cache(root.filePath(u"cache/extensions/"_s + extension));
        const QStringList staging{u"private-*-sentinel*"_s};
        const auto kinds = QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot;
        return cache.entryList(staging, kinds).isEmpty()
            && QDir(cache.filePath(u"images"_s)).entryList(staging, kinds).isEmpty()
            && QDir(cache.filePath(u"../retired-art-root"_s)).entryList(staging, kinds).isEmpty();
    }
};

struct ArtworkReplies {
    QVector<Async::Result<ExtensionArtwork::Result>> values;
    ExtensionArtwork::Reply receive() { return [this](auto result) { values.append(std::move(result)); }; }
    bool ready(int timeout = 5000) { return QTest::qWaitFor([this] { return !values.isEmpty(); }, timeout); }
    const ExtensionArtwork::Result *result() const
    {
        return values.size() == 1 && values[0].ok() ? &*values[0].value : nullptr;
    }
    QString error() const { return values.size() == 1 ? values[0].error.code : u"unexpected terminal count"_s; }
};

std::optional<std::pair<Session, Artwork>> descriptor(Fixture &fixture, QObject &owner, const QString &ref,
                                                      const QString &extension = id)
{
    Replies page;
    fixture.request(owner, ExtensionCatalogue::Search{u"art-"_s + ref, {}}, page, extension);
    if (!page.ready() || !page.page() || page.page()->items.size() != 1 || !page.page()->items.first().artwork)
        return {};
    return std::pair{page.values.first().value->session, *page.page()->items.first().artwork};
}

bool colorNear(QByteArrayView rgba, QColor color, int tolerance)
{
    return rgba.size() >= 4 && std::abs(int(uchar(rgba[0])) - color.red()) <= tolerance
        && std::abs(int(uchar(rgba[1])) - color.green()) <= tolerance
        && std::abs(int(uchar(rgba[2])) - color.blue()) <= tolerance && uchar(rgba[3]) == 255;
}

Detail detail(QString item, QString key, SubjectKind kind)
{
    return {{u"example"_s, std::move(item), std::move(key)}, kind};
}

struct RouteReplies {
    template<class Host>
    explicit RouteReplies(Host &host)
    {
        QObject::connect(&host, &Host::catalogueUpdated, &receiver, [this](Update update) {
            if (update.route == route && update.serial == serial) reply = std::move(update.reply);
        });
    }

    bool ready() { return QTest::qWaitFor([this] { return reply.has_value(); }) && reply->ok(); }
    quint64 next()
    {
        reply.reset();
        return ++serial;
    }
    const Page &page() const { return std::get<Page>(reply->value->content); }
    ObservationSelection select(std::optional<qsizetype> row) const
    {
        const auto &item = row ? page().items.at(*row) : std::get<Item>(reply->value->content);
        return {route, serial, reply->request, row, {item.source.ref, item.kind}};
    }
    ObservationSelection selectDetailChild(qsizetype row) const
    {
        const auto &item = reply->value->detailItems.at(row);
        return {route, serial, reply->request, row, {item.source.ref, item.kind}};
    }

    QObject receiver;
    QUuid route = QUuid::createUuid();
    quint64 serial = 0;
    std::optional<Async::Result<Result>> reply;
};

namespace md = muzaiten::musicdata;
namespace domain = muzaiten::domain;

std::atomic_bool refuseObservationReceipt{false};
std::atomic_bool refuseListingOwnerReads{false};
std::atomic_uint deniedListingOwnerReads{0};
std::atomic_uint64_t observationLookupCount{0}, observationLookupSteps{0}, observationFullscans{0};

int instrumentObservations(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    const int auth = sqlite3_set_authorizer(db, [](void *, int action, const char *table, const char *,
                                                   const char *, const char *) {
        if (action == SQLITE_READ && refuseListingOwnerReads.load()
            && std::string_view(table) == "ops_observation_identity") {
            ++deniedListingOwnerReads;
            return SQLITE_DENY;
        }
        if (action == SQLITE_INSERT && std::string_view(table) == "ops_command"
            && refuseObservationReceipt.exchange(false)) return SQLITE_DENY;
        return SQLITE_OK;
    }, nullptr);
    if (auth != SQLITE_OK) return auth;
    return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, [](unsigned, void *, void *statement, void *) {
        auto *sql = static_cast<sqlite3_stmt *>(statement);
        if (std::string_view(sqlite3_sql(sql)).starts_with("SELECT public_id FROM ops_observation_identity")) {
            ++observationLookupCount;
            observationLookupSteps += static_cast<unsigned>(sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_VM_STEP, 0));
            observationFullscans += static_cast<unsigned>(sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0));
        }
        return 0;
    }, nullptr);
}

// The fixture seeds older account coordinates and contradictory observations.
void insertListingOwner(domain::DomainCoordinator &owner, const domain::CorePath &corePath,
                        const std::string &lstId, const QString &extension, const QString &account, const char *keyStr)
{
    bool flushed = false;
    owner.flush(nullptr, [&](bool) { flushed = true; });
    QVERIFY(QTest::qWaitFor([&] { return flushed; }, 5000));
    sqlite3 *rawDb = nullptr;
    QCOMPARE(sqlite3_open_v2(corePath.filePath().toUtf8().constData(), &rawDb, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
    const auto closeRaw = qScopeGuard([&] { sqlite3_close(rawDb); });
    QCOMPARE(sqlite3_busy_timeout(rawDb, 5000), SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    QCOMPARE(sqlite3_prepare_v2(rawDb,
        "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
        "VALUES(1,?1,?2,'youtube-music','recording',?3,'listing',?4)", -1, &stmt, nullptr), SQLITE_OK);
    const auto extUtf8 = extension.toUtf8();
    const auto connUtf8 = account.toUtf8();
    QCOMPARE(sqlite3_bind_text(stmt, 1, extUtf8.constData(), extUtf8.size(), SQLITE_TRANSIENT), SQLITE_OK);
    QCOMPARE(sqlite3_bind_text(stmt, 2, connUtf8.constData(), connUtf8.size(), SQLITE_TRANSIENT), SQLITE_OK);
    QCOMPARE(sqlite3_bind_text(stmt, 3, keyStr, -1, SQLITE_TRANSIENT), SQLITE_OK);
    QCOMPARE(sqlite3_bind_text(stmt, 4, lstId.c_str(), static_cast<int>(lstId.size()), SQLITE_TRANSIENT), SQLITE_OK);
    QCOMPARE(sqlite3_step(stmt), SQLITE_DONE);
    sqlite3_finalize(stmt);
}

bool writeAccountRoutingHelper(const QTemporaryDir &root, const QString &extId,
                               const QString &manifestDir, const QString &resolveLogPath,
                               bool connected = true, bool reports = false, bool useStateDirLog = false)
{
    const QString binDir = root.filePath(u"bin"_s);
    if (!QDir().mkpath(manifestDir)) return false;
    if (!QDir().mkpath(binDir)) return false;

    const QString wavPath = root.filePath(u"sample.wav"_s);
    {
        QFile wav(wavPath);
        if (!wav.open(QIODevice::WriteOnly)) return false;
        wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
    }

    const QString scriptPath = binDir + u"/conn_iso_helper.py"_s;
    const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, os, pathlib, sys

wav_uri = pathlib.Path(%1).as_uri()
log_path = (pathlib.Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"]) / "resolves.jsonl") if %4 else pathlib.Path(%2)
log_path.parent.mkdir(parents=True, exist_ok=True)
next_req = 1
pending_switch = {}
binding = {}

def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

def open_account(account, on_req=None):
    global next_req
    rid = next_req
    next_req += 1
    if on_req is not None:
        pending_switch[rid] = on_req
    emit({"type": "request", "id": rid, "method": "connections.open",
          "params": {"account": account, "name": f"Account {account}"}, "deadline_ms": 4000})

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": %3, "version": "1.0"},
              "capabilities": msg["granted"]})
        if "connections" in msg["granted"]:
            open_account("acct-A")
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        rid = msg.get("id")
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "actions", "playlists.write", "radio"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
        if rid in pending_switch:
            caller_req = pending_switch.pop(rid)
            if "result" in msg:
                emit({"type": "reply", "id": caller_req,
                      "result": {**binding, "kind": "message", "text": "Switched"}})
            else:
                emit({"type": "reply", "id": caller_req,
                      "error": msg.get("error") or {"code": "switch_failed"}})
    elif t == "request":
        req_id = msg["id"]
        method = msg.get("method", "")
        params = msg.get("params") or {}
        if method == "media.resolve":
            with log_path.open("a", encoding="utf-8") as fh:
                fh.write(json.dumps({
                    "connection": params.get("connection", ""),
                    "generation": params.get("generation", 0),
                    "item": params.get("item", ""),
                    "listing": params.get("listing", ""),
                }) + "\n")
            emit({"type": "reply", "id": req_id,
                  "result": {**binding,
                             "handle": {"url": wav_uri, "expires_at_ms": 4102444800000,
                                        "report_context": {}}}})
        elif method in ("radio.start", "radio.next", "radio.tune", "playlists.list", "playlists.read", "playlists.apply_diff"):
            with log_path.with_suffix(".actions").open("a", encoding="utf-8") as fh:
                fh.write(json.dumps({"method": method, "params": params}) + "\n")
            result = {"radio.start": {"session_id": "radio", "next_cursor": "cursor",
                                  "tracks": [{"item": "radio-pick", "title": "Radio pick"}]},
                      "radio.next": {"session_id": "radio", "tracks": []},
                      "radio.tune": {"session_id": "radio", "tracks": []},
                      "playlists.list": {"playlists": []},
                      "playlists.read": {"playlist_id": "playlist", "title": "Test", "revision": "1", "items": []},
                      "playlists.apply_diff": {"playlist_id": "playlist", "revision": "2"}}[method]
            emit({"type": "reply", "id": req_id, "result": {**binding, **result}})
        elif method == "actions.invoke" and params.get("action") == "switch":
            account = (params.get("input") or {}).get("account", "acct-B")
            open_account(account, on_req=req_id)
        else:
            emit({"type": "reply", "id": req_id, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
      QString::fromUtf8(QJsonDocument(QJsonArray{resolveLogPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
      QString::fromUtf8(QJsonDocument(QJsonArray{extId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
      useStateDirLog ? u"True"_s : u"False"_s).toUtf8();
    {
        QFile py(scriptPath);
        if (!py.open(QIODevice::WriteOnly) || py.write(script) != script.size()) return false;
        py.close();
        if (!QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
    }

    QJsonArray capabilities{u"media.resolve"_s};
    if (connected) capabilities = {
        u"connections"_s, u"media.resolve"_s, u"actions"_s, u"playlists.write"_s, u"radio"_s, u"resource.fetch"_s};
    if (reports) capabilities.append(u"playback.report"_s);
    QJsonObject manifest{
        {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Connection Pin Fixture"_s},
        {u"version"_s, u"1.0"_s}, {u"executable"_s, scriptPath}, {u"args"_s, QJsonArray{}},
        {u"protocol_versions"_s, QJsonArray{1}},
        {u"capabilities"_s, capabilities},
        {u"services"_s, QJsonArray{u"youtube-music"_s}},
        {u"actions"_s, QJsonArray{QJsonObject{{u"id"_s, u"switch"_s}, {u"label"_s, u"Switch"_s},
            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}}}},
    };
    if (!connected) manifest.remove(u"actions"_s);
    {
        QFile mf(manifestDir + u"/"_s + extId + u".extension.json"_s);
        if (!mf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return mf.write(bytes) == bytes.size();
    }
}

struct HeldConnectionLoad {
    std::atomic_bool reading{false};
    std::binary_semaphore release{0};

    static int install(sqlite3 *db, char **, const sqlite3_api_routines *);
};

HeldConnectionLoad *heldConnectionLoad = nullptr;

int HeldConnectionLoad::install(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    const QString path = QString::fromUtf8(sqlite3_db_filename(db, "main"));
    if (!path.endsWith(u"/extensions.sqlite"_s)) return SQLITE_OK;
    return sqlite3_set_authorizer(db, [](void *context, int action, const char *table, const char *column,
                                       const char *, const char *) {
        auto &load = *static_cast<HeldConnectionLoad *>(context);
        if (action == SQLITE_READ && std::string_view(table) == "connections"
            && std::string_view(column) == "account_hash" && !load.reading.exchange(true)) {
            load.release.acquire();
        }
        return SQLITE_OK;
    }, heldConnectionLoad);
}

bool browseObservations(CoreClient &caller, RouteReplies &route)
{
    caller.openCatalogue(route.route, route.next(), id, u"library"_s);
    if (!route.ready()) return false;
    caller.queryCatalogue(route.route, route.next(), ExtensionCatalogue::Search{u"observation-admission"_s, {}});
    return route.ready();
}

int replayInNewProcess(const QStringList &arguments)
{
    const auto generation = domain::GenerationId::parse(arguments[2].toStdString());
    const QUuid act(arguments[3]);
    if (!generation || act.isNull()) return 1;
    RuntimeHost runtime(RuntimeHost::Mode::Threaded, [] { return new RuntimeTest::InertPlayback; });
    CoreClient client(runtime);
    std::optional<bool> stopped;
    QObject::connect(&runtime, &RuntimeHost::stopped, &client, [&](bool clean) { stopped = clean; });
    const auto close = qScopeGuard([&] {
        if (!stopped) {
            runtime.shutdown();
            (void)QTest::qWaitFor([&] { return stopped.has_value(); });
        }
    });
    runtime.start(StoreGeneration::select(), *generation);
    if (!QTest::qWaitFor([&] { return client.isReady(); })) return 2;
    RouteReplies route(client);
    if (!browseObservations(client, route)) return 3;
    std::optional<AdmissionResult> result;
    client.admitCatalogue(route.receiver, {route.select(0), act},
        [&](auto reply) { result = std::move(reply); });
    if (!QTest::qWaitFor([&] { return result.has_value(); }) || !*result || !(*result)->replayed
        || (*result)->acceptedFrontier != 1U || !(*result)->observation)
        return 4;
    const auto &observation = *(*result)->observation;
    if (observation.subject != arguments[4].toStdString() || observation.listing != arguments[5].toStdString()
        || observation.evidence != arguments[6].toStdString() || observation.artists.size() != 3)
        return 5;
    for (qsizetype index = 0; index < 3; ++index)
        if (observation.artists[static_cast<std::size_t>(index)] != arguments[7 + index].toStdString()) return 6;
    runtime.shutdown();
    return QTest::qWaitFor([&] { return stopped.has_value(); }) && *stopped ? 0 : 7;
}

using ObservationCounts = std::array<sqlite3_int64, 7>;

std::optional<ObservationCounts> observationCounts(const QString &file)
{
    sqlite3 *connection = nullptr;
    const int opened = sqlite3_open_v2(QFile::encodeName(file).constData(), &connection, SQLITE_OPEN_READONLY, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(connection, sqlite3_close);
    if (opened != SQLITE_OK) return {};
    sqlite3_stmt *query = nullptr;
    const int prepared = sqlite3_prepare_v2(db.get(), R"(SELECT frontier,
        (SELECT count(*) FROM ops_observation_identity), (SELECT count(*) FROM identity),
        (SELECT count(*) FROM record WHERE kind='recording'), (SELECT count(*) FROM evidence),
        (SELECT count(*) FROM ops_command),
        (SELECT count(*) FROM ops_pair_event) FROM core_meta)", -1, &query, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(query, sqlite3_finalize);
    if (prepared != SQLITE_OK || sqlite3_step(statement.get()) != SQLITE_ROW) return {};
    ObservationCounts result{};
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = sqlite3_column_int64(statement.get(), static_cast<int>(i));
    return result;
}

std::string fixtureId(std::string_view kind, std::uint8_t number)
{
    md::TypeId id{std::string(kind)};
    id.uuid.back() = number;
    return id.format();
}

void assign(const PreparedObservation &observation, ObservationAssignments &assignments)
{
    for (const auto &key : observation.requiredIdentities())
        if (!assignments.contains(key))
            assignments.insert(key, fixtureId(md::recordName(key.recordKind), static_cast<std::uint8_t>(assignments.size() + 1)));
}

void writeObservationDocuments(const std::vector<domain::CatalogueItem> &batch, const QDir &output)
{
    using enum md::RecordKind;
    const md::TransformOptions options;
    md::TransformContext context(options);
    using Order = std::pair<md::RecordKind, std::string>;
    std::vector<std::pair<Order, md::Bytes>> ordered;
    auto occurrence = md::object();
    for (const auto &record : batch) {
        auto body = md::decodeRecord(record.body);
        const auto id = md::textMember(body, "id");
        if (record.kind == Recording) md::setMember(occurrence, "recording", md::stringValue(id));
        ordered.emplace_back(Order{record.kind, std::string(id)}, md::encodeNamed(record.kind, body));
    }
    std::ranges::sort(ordered, {}, [](const auto &record) { return record.first; });
    md::TransformRecords records(&context.memory);
    for (const auto &[key, body] : ordered) records.emplace_back(key.first, body, &context.memory);
    auto mlb = md::parseRequestJson(R"({"format":"mlb","version":1,"draft":6,"profile":"private",)"
                                   R"("generation":"generation_00000000000000000000000001",)"
                                   R"("inventory":{"listeners":[],"histories":[],"playlists":[],"collections":[]},)"
                                   R"("coverage":{"current_state":"complete","causal_history":"complete"}})", &context.memory);
    const auto bundle = output.filePath(u"observation.mlb"_s).toStdString();
    md::writeCheckedDocument(md::Carrier::Mlb, mlb, records, bundle, context, true);
    md::dumpDocumentTwin(bundle, output.filePath(u"observation.jsonl"_s).toStdString(), std::cerr);

    auto mzt = md::parseRequestJson(R"({"format":"mzt","version":1,"draft":6,"profile":"private","kind":"playlist",)"
                                   R"("playlist":"playlist_00000000000000000000000001",)"
                                   R"("revision":"revision_00000000000000000000000001"})", &context.memory);
    md::setMember(occurrence, "id", md::stringValue(fixtureId("occurrence", 1)));
    md::setMember(occurrence, "status", md::stringValue("resolved"));
    md::setMember(occurrence, "display", md::object());
    records.emplace_back(Occurrence, md::encodeNamed(Occurrence, occurrence), &context.memory);
    const auto source = output.filePath(u"observation.mzt"_s).toStdString();
    md::writeCheckedDocument(md::Carrier::Mzt, mzt, records, source, context, true);
    const auto shared = output.filePath(u"observation-sharing.mzt"_s).toStdString();
    md::projectSharingDocument(source, shared, {true, true, true});
    md::dumpDocumentTwin(shared, output.filePath(u"observation-sharing.jsonl"_s).toStdString(), std::cerr);
}

QString querySqlStr(const QString &dbPath, const QString &sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        return {};
    const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.toUtf8().constData(), -1, &stmt, nullptr) != SQLITE_OK) return {};
    const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return {};
    const auto *txt = sqlite3_column_text(stmt, 0);
    return txt ? QString::fromUtf8(reinterpret_cast<const char *>(txt)) : QString{};
}

bool exportCoreRecordsAndVerifyMdcheck(const QString &coreDbPath, const QString &outMlbPath, QString *errorOut)
{
    using enum md::RecordKind;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(coreDbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (errorOut) *errorOut = u"Failed to open Core SQLite for MLB export"_s;
        return false;
    }
    const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });

    const md::TransformOptions options;
    md::TransformContext context(options);
    md::TransformRecords records(&context.memory);
    std::set<std::string> listeners;
    std::string originId;
    for (const auto kind : {Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File,
            Artwork, Collection, Member, History, Listen, Evidence, Link, Annotation, Ext}) {
        const auto name = md::recordName(kind);
        sqlite3_stmt *stmt = nullptr;
        const char *sql = "SELECT r.body FROM identity i JOIN record r USING(rid) WHERE r.kind=?1 ORDER BY i.public_id";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            if (errorOut) *errorOut = u"Failed to prepare Core record export query"_s;
            return false;
        }
        const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
        sqlite3_bind_text(stmt, 1, name.data(), static_cast<int>(name.size()), SQLITE_STATIC);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *blob = static_cast<const std::uint8_t *>(sqlite3_column_blob(stmt, 0));
            const int blobSize = sqlite3_column_bytes(stmt, 0);
            if (!blob || blobSize <= 0) continue;
            auto body = md::decodeRecord(std::span<const std::uint8_t>(blob, static_cast<size_t>(blobSize)));
            if (kind == Annotation) {
                if (const auto l = md::textMember(body, "listener"); !l.empty())
                    listeners.emplace(l);
            }
            if (originId.empty()) {
                if (const auto o = md::textMember(body, "origin"); !o.empty())
                    originId = std::string(o);
            }
            records.emplace_back(kind, md::encodeNamed(kind, body), &context.memory);
        }
    }
    if (records.empty()) {
        if (errorOut) *errorOut = u"Core store exported zero records"_s;
        return false;
    }
    try {
        auto header = md::object();
        md::setMember(header, "format", md::stringValue("mlb"));
        md::setMember(header, "version", md::Value{std::uint64_t{1}});
        md::setMember(header, "draft", md::Value{std::uint64_t{6}});
        md::setMember(header, "profile", md::stringValue("private"));
        md::setMember(header, "generation", md::stringValue(md::TypeId::mint("generation").format()));
        if (!originId.empty()) md::setMember(header, "origin", md::stringValue(originId));
        auto inv = md::object();
        md::Value::Array listenerArr;
        for (const auto &l : listeners) listenerArr.push_back(md::stringValue(l));
        md::setMember(inv, "listeners", md::Value{std::move(listenerArr)});
        md::setMember(inv, "histories", md::Value{md::Value::Array{}});
        md::setMember(inv, "playlists", md::Value{md::Value::Array{}});
        md::setMember(inv, "collections", md::Value{md::Value::Array{}});
        md::setMember(header, "inventory", std::move(inv));
        auto cov = md::object();
        md::setMember(cov, "current_state", md::stringValue("complete"));
        md::setMember(cov, "causal_history", md::stringValue("complete"));
        md::setMember(header, "coverage", std::move(cov));
        md::writeCheckedDocument(md::Carrier::Mlb, header, records, outMlbPath.toStdString(), context, true);
    } catch (const std::exception &ex) {
        if (errorOut) *errorOut = QString::fromUtf8(ex.what());
        return false;
    }

    const QString mdcheckBin = qEnvironmentVariable("MUZAITEN_MDCHECK").trimmed();
    const bool requireMdcheck = qEnvironmentVariableIntValue("MUZAITEN_REQUIRE_MDCHECK") != 0;
    if (mdcheckBin.isEmpty()) {
        if (requireMdcheck) {
            if (errorOut) *errorOut = u"MUZAITEN_REQUIRE_MDCHECK=1 but MUZAITEN_MDCHECK is not set"_s;
            return false;
        }
        return true;
    }
    if (!QFileInfo::exists(mdcheckBin)) {
        if (errorOut) *errorOut = u"MUZAITEN_MDCHECK binary does not exist: "_s + mdcheckBin;
        return false;
    }
    const auto runTool = [&](const QStringList &args, QByteArray &out, QByteArray &err) {
        QProcess proc;
        proc.start(mdcheckBin, args);
        if (!proc.waitForFinished(15000)) return false;
        out = proc.readAllStandardOutput();
        err = proc.readAllStandardError();
        return proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
    };
    QByteArray checkOut, checkErr;
    if (!runTool({u"check"_s, outMlbPath}, checkOut, checkErr)) {
        if (errorOut) *errorOut = u"mdcheck check failed: "_s + QString::fromUtf8(checkOut + checkErr);
        return false;
    }
    QByteArray lintOut, lintErr;
    if (!runTool({u"lint"_s, outMlbPath}, lintOut, lintErr)) {
        if (errorOut) *errorOut = u"mdcheck lint failed: "_s + QString::fromUtf8(lintOut + lintErr);
        return false;
    }
    QJsonParseError jerr{};
    const auto lintDoc = QJsonDocument::fromJson(lintOut, &jerr);
    if (jerr.error != QJsonParseError::NoError || !lintDoc.isArray() || !lintDoc.array().isEmpty()) {
        if (errorOut) *errorOut = u"mdcheck lint reported advisories: "_s + QString::fromUtf8(lintOut);
        return false;
    }
    return true;
}

AdmissionResult admitCatalogueSync(CoreClient &client, const ObservationSelection &sel, QUuid act = QUuid::createUuid())
{
    std::optional<AdmissionResult> out;
    QEventLoop loop;
    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
    client.admitCatalogue(client, {sel, act}, [&](AdmissionResult r) {
        out = std::move(r);
        loop.quit();
    });
    loop.exec();
    if (!out) return std::unexpected(domain::CoreError{domain::CoreErrorCode::Cancelled, "admitCatalogue timed out"});
    return std::move(*out);
}

bool initializeIsolatedGeneration(const domain::GenerationId &gen, std::optional<domain::CorePath> &corePathOut,
                                  std::optional<domain::HistoryPath> &historyPathOut)
{
    const auto stores = StoreGeneration::select();
    const auto cp = domain::CorePath::checked(stores.profile(), gen);
    const auto hp = domain::HistoryPath::checked(stores.profile(), gen);
    if (!cp || !hp) return false;
    corePathOut = *cp;
    historyPathOut = *hp;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator seed(*historyPathOut, domain::DomainOpen::InitializePair,
        [&](auto r) { ready = std::move(r); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }) || !*ready) return false;
    bool closed = false;
    seed.close([&] { closed = true; });
    return QTest::qWaitFor([&] { return closed; });
}
}

class ExtensionCatalogueTest final : public QObject {
    Q_OBJECT
    QByteArray savedRoot;

private slots:
    void init() { savedRoot = qgetenv("MUZAITEN_STATE_ROOT"); }
    void cleanup() { qputenv("MUZAITEN_STATE_ROOT", savedRoot); }

    // Selections identify one issued reply and the exact subject in that reply.
    void observationSelection()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        auto &host = f.host();
        RouteReplies page(host);
        host.openCatalogueRoute(page.route, page.next(), id, u"library"_s);
        QVERIFY(page.ready());
        host.queryCatalogueRoute(page.route, page.next(), ExtensionCatalogue::Search{u"observations"_s, {}});
        QVERIFY(page.ready());
        const auto initial = page.select(0);
        const auto account = page.reply->value->session.connection;
        const auto generation = page.reply->value->session.processGeneration;
        const auto prepared = host.prepareCatalogueObservation(initial);
        QVERIFY(prepared);
        QCOMPARE(prepared->checkedItem().source.reportedScope, ReportedScope::Public);
        auto forged = initial;
        forged.row = 1;
        auto refused = host.prepareCatalogueObservation(forged);
        QVERIFY(!refused && refused.error().code == ObservationError::SubjectMismatch);
        forged.row = 0;
        forged.expected.kind = SubjectKind::Release;
        refused = host.prepareCatalogueObservation(forged);
        QVERIFY(!refused && refused.error().code == ObservationError::SubjectMismatch);
        auto standaloneTrack = host.prepareCatalogueObservation(page.select(4));
        QVERIFY(standaloneTrack);
        QCOMPARE(standaloneTrack->subjectIdentity().recordKind, md::RecordKind::Recording);
        QVERIFY(standaloneTrack->hasListing() && standaloneTrack->emitsListingOf());
        refused = host.prepareCatalogueObservation(page.select(5));
        QVERIFY(!refused && refused.error().code == ObservationError::BrowseOnly);
        auto secondService = host.prepareCatalogueObservation(page.select(1));
        auto album = host.prepareCatalogueObservation(page.select(2));
        auto release = host.prepareCatalogueObservation(page.select(3));
        QVERIFY(secondService && album && release);
        QCOMPARE(prepared->requiredIdentities()[0].ref.key, secondService->requiredIdentities()[0].ref.key);
        QVERIFY(prepared->requiredIdentities()[0] != secondService->requiredIdentities()[0]);
        QCOMPARE(album->requiredIdentities()[0].ref.key, release->requiredIdentities()[0].ref.key);
        QVERIFY(album->requiredIdentities()[0] != release->requiredIdentities()[0]);
        QCOMPARE(album->requiredIdentities().size(), 1);
        QCOMPARE(release->requiredIdentities().size(), 1);
        QVERIFY(!album->hasListing() && !release->hasListing());

        // Reuse the frontend serial to show that the actual reply is also fenced.
        const auto cursor = page.page().next;
        const auto offset = page.page().items.size();
        page.reply.reset();
        host.queryCatalogueRoute(page.route, page.serial, ExtensionCatalogue::Search{u"observations"_s, cursor});
        refused = host.prepareCatalogueObservation(initial);
        QVERIFY(!refused && refused.error().code == ObservationError::StaleSelection);
        QVERIFY(page.ready());
        refused = host.prepareCatalogueObservation(initial);
        QVERIFY(!refused && refused.error().code == ObservationError::StaleSelection);
        auto lastPage = page.select(0);
        lastPage.row = offset;
        host.queryCatalogueRoute(page.route, page.next(), lastPage.expected);
        QVERIFY(page.ready());
        const auto openedDetail = page.select({});
        QVERIFY(host.prepareCatalogueObservation(openedDetail));
        QVERIFY(host.prepareCatalogueObservation(lastPage));
        host.closeCatalogueDetail(page.route);
        refused = host.prepareCatalogueObservation(openedDetail);
        QVERIFY(!refused && refused.error().code == ObservationError::StaleSelection);

        QObject owner;
        Replies crash;
        f.request(owner, ExtensionCatalogue::Search{u"die"_s, {}}, crash);
        QVERIFY(crash.ready());
        refused = host.prepareCatalogueObservation(lastPage);
        QVERIFY(!refused && refused.error().code == ObservationError::StaleSelection);
        QVERIFY(host.setEnabled(id, false));
        QVERIFY(f.connectHelper());
        host.openCatalogueRoute(page.route, page.next(), id, u"library"_s);
        QVERIFY(page.ready());
        host.queryCatalogueRoute(page.route, page.next(), ExtensionCatalogue::Search{u"observations"_s, {}});
        QVERIFY(page.ready());
        const auto afterRestart = page.select(0);
        QVERIFY(page.reply->value->session.processGeneration != generation);
        QCOMPARE(page.reply->value->session.connection.id, account.id);
        const auto reopened = host.prepareCatalogueObservation(afterRestart);
        QVERIFY(reopened);
        QVERIFY(reopened->requiredIdentities() == prepared->requiredIdentities());

        Replies replacement;
        f.request(owner, ExtensionCatalogue::Search{u"switch"_s, {}}, replacement);
        QVERIFY(replacement.ready());
        QTRY_VERIFY(f.ready() && f.connection()->id != account.id);
        refused = host.prepareCatalogueObservation(afterRestart);
        QVERIFY(!refused && refused.error().code == ObservationError::StaleSelection);
        host.openCatalogueRoute(page.route, page.next(), id, u"library"_s);
        QVERIFY(page.ready());
        host.queryCatalogueRoute(page.route, page.next(), ExtensionCatalogue::Search{u"observations"_s, {}});
        QVERIFY(page.ready());
        const auto afterSwitch = page.select(0);
        const auto current = host.prepareCatalogueObservation(afterSwitch);
        QVERIFY(current);
        QCOMPARE(current->requiredIdentities()[0].ref, prepared->requiredIdentities()[0].ref);
        QVERIFY(current->requiredIdentities()[0].account != prepared->requiredIdentities()[0].account);
        QVERIFY(host.setEnabled(id, false));
        refused = host.prepareCatalogueObservation(afterSwitch);
        QVERIFY(!refused && refused.error().code == ObservationError::StaleSelection);
    }

    // Browsing leaves Core alone. An explicitly prepared batch goes through
    // the coordinator and reopens as private evidence with all its source facts.
    void observationAdmission()
    {
        using enum md::RecordKind;
        Fixture f;
        QVERIFY(f.start(true, true));
        QVERIFY(f.connectHelper(true, true));
        const auto other = id + u".other"_s;
        QVERIFY(f.connectHelper(true, true, other));
        auto &host = f.host();
        QTemporaryDir stores;
        QVERIFY(stores.isValid());
        const AppPaths::Profile profile{stores.path(), stores.filePath(u"data"_s), stores.filePath(u"state"_s),
                                        stores.filePath(u"cache"_s), stores.filePath(u"config"_s)};
        const auto generation = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator coordinator(*historyPath, domain::DomainOpen::InitializePair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready.has_value());
        QVERIFY(*ready);
        const auto installation = [&] {
            auto snapshot = domain::CoreStore::open(*corePath);
            return snapshot ? snapshot->installation() : std::unexpected(snapshot.error());
        };
        const auto starting = installation();
        QVERIFY(starting);

        RouteReplies page(host), collision(host);
        const auto browse = [&](RouteReplies &target, const QString &helper) {
            host.openCatalogueRoute(target.route, target.next(), helper, u"library"_s);
            if (!target.ready()) return false;
            host.queryCatalogueRoute(target.route, target.next(), ExtensionCatalogue::Search{u"observations"_s, {}});
            return target.ready();
        };
        QVERIFY(browse(page, id) && browse(collision, other));
        const auto firstSelection = page.select(0);
        const auto first = host.prepareCatalogueObservation(firstSelection);
        const auto separate = host.prepareCatalogueObservation(collision.select(0));
        QVERIFY(first && separate && first->checkedItem().artwork);
        QVERIFY(!first->checkedItem().artwork->handle.isNull());
        QCOMPARE(separate->requiredIdentities()[0].ref, first->requiredIdentities()[0].ref);
        QVERIFY(separate->requiredIdentities()[0].account != first->requiredIdentities()[0].account);
        QVERIFY(separate->requiredIdentities()[0].extension != first->requiredIdentities()[0].extension);
        const auto beforeRestart = page.reply->value->session;
        QObject owner;
        Replies restart;
        f.request(owner, ExtensionCatalogue::Search{u"die"_s, {}}, restart);
        QVERIFY(restart.ready());
        QVERIFY(host.setEnabled(id, false));
        QVERIFY(f.connectHelper(true, true));
        QVERIFY(browse(page, id));
        QVERIFY(page.reply->value->session.processGeneration != beforeRestart.processGeneration);
        const auto studioSelection = page.select(0);
        const auto studio = host.prepareCatalogueObservation(studioSelection);
        QVERIFY(studio && studio->requiredIdentities() == first->requiredIdentities());

        QCOMPARE(studio->requiredIdentities().size(), 5);
        const auto &keys = studio->requiredIdentities();
        QCOMPARE(keys[2].ref.item, u"performer"_s);
        QCOMPARE(keys[3].ref.item, u"artist"_s);
        QCOMPARE(keys[2].ref.key, keys[3].ref.key);
        QCOMPARE(keys[4].ref.service, u"example.other"_s);

        ObservationAssignments ids;
        assign(*studio, ids);
        const ObservationFact firstFact{fixtureId("evidence", 1), starting->writerOrigin, -125};
        auto missing = ids;
        missing.remove(keys[3]);
        auto rejected = studio->materialize(missing, firstFact);
        QVERIFY(!rejected && rejected.error().code == ObservationError::MissingAssignment);
        QVERIFY(rejected.error().identity == keys[3]);
        auto wrong = ids;
        wrong.insert(keys[3], ids.value(keys[0]));
        rejected = studio->materialize(wrong, firstFact);
        QVERIFY(!rejected && rejected.error().code == ObservationError::InvalidAssignment);
        wrong.insert(keys[3], ids.value(keys[2]));
        rejected = studio->materialize(wrong, firstFact);
        QVERIFY(!rejected && rejected.error().code == ObservationError::ConflictingAssignment);
        const auto passive = installation();
        QVERIFY(passive);
        QCOMPARE(passive->frontier, starting->frontier);
        std::optional<AdmissionResult> darkReply;
        f.runtime.client().admitCatalogue(owner, {studioSelection, QUuid::createUuid()},
            [&](auto result) { darkReply = std::move(result); });
        QTRY_VERIFY(darkReply.has_value());
        QVERIFY(!*darkReply && darkReply->error().code == domain::CoreErrorCode::Unopened);
        QDirIterator darkStores(f.root.path(), {u"core.sqlite"_s}, QDir::Files, QDirIterator::Subdirectories);
        QVERIFY(!darkStores.hasNext());
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        {
            const auto snapshot = domain::CoreStore::open(*corePath);
            QVERIFY(snapshot);
            const auto absent = snapshot->find(ids.value(keys[0]));
            QVERIFY(absent && !*absent);
        }

        auto studioBatch = studio->materialize(ids, firstFact);
        QVERIFY(studioBatch);
        QCOMPARE(studioBatch->records.size(), 6U);
        const auto studioRecords = studioBatch->records;
        const auto submit = [&](domain::AdmitCatalogue batch, std::string command, std::uint64_t frontier) {
            QObject requester;
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> outcome;
            const auto request = coordinator.submit(&requester, {std::move(command), std::move(batch), frontier},
                [&](auto result) { outcome = std::move(result); });
            if (!request || !QTest::qWaitFor([&] { return outcome.has_value(); })) return false;
            return *outcome && (*outcome)->changed && (*outcome)->acceptedFrontier == frontier + 1;
        };
        QVERIFY(host.prepareCatalogueObservation(studioSelection));
        QVERIFY(submit(std::move(*studioBatch), "selected-studio", starting->frontier));

        const auto cursor = page.page().next;
        const auto offset = page.page().items.size();
        host.queryCatalogueRoute(page.route, page.next(), ExtensionCatalogue::Search{u"observations"_s, cursor});
        QVERIFY(page.ready());
        auto deluxeSelection = page.select(0);
        deluxeSelection.row = offset;
        const auto deluxe = host.prepareCatalogueObservation(deluxeSelection);
        QVERIFY(deluxe);
        for (qsizetype i = 2; i < keys.size(); ++i)
            QVERIFY(deluxe->requiredIdentities()[i] == keys[i]);
        assign(*deluxe, ids);
        const ObservationFact secondFact{fixtureId("evidence", 2), starting->writerOrigin, 150};
        auto deluxeBatch = deluxe->materialize(ids, secondFact);
        QVERIFY(deluxeBatch);
        const auto deluxeRecords = deluxeBatch->records;
        QVERIFY(host.prepareCatalogueObservation(deluxeSelection));
        QVERIFY(submit(std::move(*deluxeBatch), "selected-deluxe", starting->frontier + 1));

        const ObservationFact otherFact{fixtureId("evidence", 3), starting->writerOrigin, 175};
        rejected = separate->materialize(ids, otherFact);
        QVERIFY(!rejected && rejected.error().code == ObservationError::MissingAssignment);
        assign(*separate, ids);
        auto otherBatch = separate->materialize(ids, otherFact);
        QVERIFY(otherBatch);
        const auto otherRecords = otherBatch->records;
        QVERIFY(host.prepareCatalogueObservation(collision.select(0)));
        QVERIFY(submit(std::move(*otherBatch), "selected-other-account", starting->frontier + 2));
        bool closed = false;
        coordinator.close([&] { closed = true; });
        QTRY_VERIFY(closed);

        const auto snapshot = domain::CoreStore::open(*corePath);
        QVERIFY(snapshot);
        const auto opened = snapshot->installation();
        QVERIFY(opened);
        QCOMPARE(opened->frontier, starting->frontier + 3);
        const auto otherRecording = ids.value(separate->requiredIdentities()[0]);
        QVERIFY(otherRecording != ids.value(keys[0]));
        for (const auto &record : otherRecords) {
            const auto body = md::decodeRecord(record.body);
            const auto held = snapshot->find(md::textMember(body, "id"));
            QVERIFY(held && *held && (*held)->body == record.body);
            if (record.kind == Listing) {
                QCOMPARE(md::textMember(body, "scope"), "account");
                QCOMPARE(md::textMember(body, "service"), "example");
                QCOMPARE(md::textMember(body, "key"), "private-studio");
                const auto instance = other + u"/"_s + separate->requiredIdentities()[0].account + u"/recording/recording"_s;
                QCOMPARE(md::textMember(body, "instance"), instance.toStdString());
            }
        }
        const auto otherEvidence = snapshot->evidenceFor(otherRecording, "private-metadata/1", 4);
        QVERIFY(otherEvidence && otherEvidence->size() == 1);
        QCOMPARE(otherEvidence->front().id, otherFact.evidence);
        const domain::CoreViewOptions all{.trust = {.scope = domain::AssertionTrust::Scope::All}};
        for (const bool second : {false, true}) {
            const auto &records = second ? deluxeRecords : studioRecords;
            const auto &fact = second ? secondFact : firstFact;
            const auto &selection = second ? *deluxe : *studio;
            const auto subject = ids.value(selection.requiredIdentities()[0]);
            const auto listing = ids.value(selection.requiredIdentities()[1]);
            for (const auto &record : records) {
                const auto body = md::decodeRecord(record.body);
                const auto held = snapshot->find(md::textMember(body, "id"));
                QVERIFY(held && *held);
                QVERIFY((*held)->body == record.body);
                if (record.kind == Artist || record.kind == Recording)
                    QCOMPARE(std::get<md::Value::Map>(body.data).size(), 1U);
                if (record.kind == Listing) {
                    QCOMPARE(md::textMember(body, "scope"), "account");
                    QCOMPARE(md::textMember(body, "service"), "example");
                    QCOMPARE(md::textMember(body, "key"), second ? "private-deluxe" : "private-studio");
                    const auto instance = id + u"/"_s + keys[0].account + u"/recording/recording"_s;
                    QCOMPARE(md::textMember(body, "instance"), instance.toStdString());
                    const auto *quality = md::member(body, "quality");
                    QVERIFY(quality);
                    if (second) {
                        QVERIFY(md::isWithheld(*md::member(body, "form")));
                        QVERIFY(std::holds_alternative<std::monostate>(quality->data));
                    } else {
                        QCOMPARE(md::textMember(body, "form"), "audio-track");
                        const auto &rendition = std::get<md::Value::Array>(quality->data).at(0);
                        QCOMPARE(md::dumpTwinRecord(md::encodeRecord(rendition)),
                                 "{\"codec\":\"flac\",\"channels\":2,\"bit_depth\":24,\"bitrate_kbps\":3500,\"sample_rate_hz\":96000}\n");
                    }
                }
            }
            const auto evidence = snapshot->evidenceFor(subject, "private-metadata/1", 4);
            QVERIFY(evidence && evidence->size() == 1);
            QCOMPARE(evidence->front().id, fact.evidence);
            const auto body = md::decodeRecord(evidence->front().body);
            QCOMPARE(md::textMember(body, "class"), "private");
            QCOMPARE(md::textMember(body, "origin"), fact.origin);
            QCOMPARE(md::dumpTwinRecord(md::encodeRecord(*md::member(body, "at"))), std::to_string(fact.at) + "\n");
            const auto &attribution = *md::member(body, "attribution");
            QCOMPARE(md::textMember(attribution, "scope"), "private");
            if (second)
                QVERIFY(std::holds_alternative<std::monostate>(md::member(attribution, "label")->data));
            else
                QCOMPARE(md::textMember(attribution, "label"), "Independent supplier");

            const auto view = snapshot->metadataView(subject, {}, all);
            QVERIFY(view && view->observations.size() == 1);
            const auto &observation = view->observations.front();
            QCOMPARE(observation.id, fact.evidence);
            QCOMPARE(std::get<domain::ListingMetadataSource>(observation.source).id, listing);
            const auto field = [&](std::string_view name) -> const md::Value * {
                const auto it = std::ranges::find(observation.fields, name, &domain::ObservedMetadataField::name);
                return it == observation.fields.end() ? nullptr : &it->value;
            };
            const auto fieldJson = [&](std::string_view name) {
                const auto *entry = field(name);
                return entry ? md::dumpTwinRecord(md::encodeRecord(*entry)) : std::string{};
            };
            QCOMPARE(fieldJson("title"), "\"Same title\"\n");
            QCOMPARE(fieldJson("version"), second ? "\"Deluxe\"\n" : "\"Studio\"\n");
            QCOMPARE(fieldJson("duration_ms"), second ? "123456\n" : "0\n");
            QCOMPARE(fieldJson("explicit"), second ? "" : "false\n");
            QCOMPARE(fieldJson("original_released"), "null\n");
            QCOMPARE(fieldJson("copyright"), "{\"$withheld\":\"personal\"}\n");
            QCOMPARE(fieldJson("labels"), "[]\n");
            QCOMPARE(fieldJson("released"), "\"2024-02-29\"\n");
            QCOMPARE(fieldJson("replaygain"), "{\"peak\":\"0.00\",\"gain_db\":\"-7.10\"}\n");
            QCOMPARE(fieldJson("language"), "\"fra\"\n");
            QCOMPARE(fieldJson("alternates"),
                     "[{\"kind\":\"transliteration\",\"text\":\"Édition\",\"locale\":\"fr-CA\",\"script\":\"Latn\"}]\n");
            const auto *creditField = field("credits");
            QVERIFY(creditField);
            const auto &credits = std::get<md::Value::Array>(creditField->data);
            QCOMPARE(credits.size(), 3U);
            QCOMPARE(md::textMember(credits[0], "artist"), ids.value(keys[2]));
            QCOMPARE(md::textMember(credits[1], "artist"), ids.value(keys[3]));
            QCOMPARE(md::textMember(credits[2], "artist"), ids.value(keys[2]));
            QCOMPARE(md::textMember(credits[0], "name"), second ? "North Quartet" : "North");
            QCOMPARE(md::textMember(credits[1], "name"), "North");
            QCOMPARE(md::textMember(credits[0], "join"), " feat. ");
            QVERIFY(md::member(credits[1], "join"));
            QCOMPARE(md::textMember(credits[1], "join"), second ? "" : " & ");
            QVERIFY(!md::member(credits[2], "join"));
            const auto *contributorField = field("contributors");
            QVERIFY(contributorField);
            const auto &contributors = std::get<md::Value::Array>(contributorField->data);
            QCOMPARE(contributors.size(), 2U);
            QCOMPARE(md::textMember(contributors[0], "artist"), ids.value(keys[4]));
            QCOMPARE(md::textMember(contributors[1], "name"), "Studio desk");
            QVERIFY(!md::member(contributors[1], "artist"));
            QCOMPARE(md::dumpTwinRecord(md::encodeRecord(*md::member(contributors[0], "roles"))),
                     "[{\"role\":\"producer\",\"text\":\"Production\"},{\"text\":\"Programming\"}]\n");
            const auto identifiers = snapshot->subjectIdentifiers(subject, all);
            QVERIFY(identifiers && identifiers->accepted.empty() && identifiers->candidates.empty());
            QCOMPARE(identifiers->stated.size(), second ? 0U : 2U);
            if (!second) QCOMPARE(identifiers->stated.front().ids.front(), fact.evidence);
            const auto sources = snapshot->recordingSources(subject, all);
            QVERIFY(sources && sources->empty());
        }

        const auto output = QDir(qEnvironmentVariable("MUZAITEN_OBSERVATION_WITNESSES", stores.path()));
        writeObservationDocuments(studioRecords, output);
        const auto privateTwin = readFile(output.filePath(u"observation.jsonl"_s));
        QVERIFY(privateTwin.contains("private-studio"));
        QVERIFY(!privateTwin.contains("raw-payload-sentinel") && !privateTwin.contains("00000000000000000000000099"));
        QVERIFY(!privateTwin.contains("\"artwork\"") && !privateTwin.contains("\"playable\""));
        const auto sharedTwin = readFile(output.filePath(u"observation-sharing.jsonl"_s));
        QVERIFY(sharedTwin.contains("\"profile\":\"sharing\""));
        QVERIFY(!sharedTwin.contains("private-studio") && !sharedTwin.contains(keys[0].account.toUtf8()));
        QVERIFY(!sharedTwin.contains("private-metadata/1") && !sharedTwin.contains("Same title"));
        QVERIFY(!sharedTwin.contains("GBABC2500001") && !sharedTwin.contains("Independent supplier"));
    }

    // The runtime commits an explicit act at the live route boundary. Browsing,
    // stale acts and an aborted Core transaction leave the generation unchanged.
    void durableObservationAdmission()
    {
        const auto instrument = reinterpret_cast<void (*)()>(instrumentObservations);
        QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
        const auto uninstall = qScopeGuard([instrument] { sqlite3_cancel_auto_extension(instrument); });
        using Code = domain::CoreErrorCode;
        Fixture f;
        const auto generation = domain::GenerationId::mint();
        qputenv("MUZAITEN_STATE_ROOT", f.root.path().toUtf8());
        const auto profile = AppPaths::resolveProfile();
        const auto path = domain::HistoryPath::checked(profile, generation);
        const auto corePath = domain::CorePath::checked(profile, generation);
        QVERIFY(path && corePath);
        const auto database = QDir(profile.data).filePath(u"generations/"_s + QString::fromStdString(generation.text())
            + u"/core.sqlite"_s);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*path, domain::DomainOpen::InitializePair,
                [&](auto result) { ready = std::move(result); });
            QTRY_VERIFY(ready && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QTRY_VERIFY(closed);
        }
        QVERIFY(f.start(true, false, &generation));
        QVERIFY(f.connectHelper(true, true));
        auto &client = f.runtime.client();
        RouteReplies first(client), second(client);
        const auto open = [](CoreClient &caller, RouteReplies &route) {
            caller.openCatalogue(route.route, route.next(), id, u"library"_s);
            return route.ready();
        };
        const auto search = [](CoreClient &caller, RouteReplies &route, QString query) {
            caller.queryCatalogue(route.route, route.next(), ExtensionCatalogue::Search{std::move(query), {}});
            return route.ready();
        };
        QObject requester;
        const auto invoke = [&](CoreClient &caller, const ObservationSelection &selection, QUuid act = QUuid::createUuid(),
                                qint64 *elapsed = nullptr) -> AdmissionResult {
            std::optional<AdmissionResult> result;
            QObject context;
            QElapsedTimer timer;
            QEventLoop loop;
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            timer.start();
            caller.admitCatalogue(context, {selection, act}, [&](auto reply) {
                if (elapsed) *elapsed = timer.nsecsElapsed();
                result = std::move(reply);
                loop.quit();
            });
            loop.exec();
            if (!result) return std::unexpected(domain::CoreError{Code::Cancelled, "Admission callback timed out"});
            return std::move(*result);
        };
        const auto empty = observationCounts(database);
        QVERIFY(empty);
        QVERIFY(open(client, first) && open(client, second));
        QVERIFY(search(client, first, u"observation-admission"_s) && search(client, second, u"observation-admission"_s));
        const auto studio = first.select(0);
        const auto deluxe = second.select(2);
        const auto crossService = second.select(1);
        QCOMPARE(observationCounts(database), empty);
        {
            QObject closing;
            client.admitCatalogue(closing, {studio, QUuid::createUuid()}, [](auto) {
                QFAIL("A closed requester received an admission reply");
            });
        }
        QVERIFY(f.runtime.drain());
        QCOMPARE(observationCounts(database), empty);
        auto stale = studio;
        ++stale.request;
        auto rejected = invoke(client, stale);
        QVERIFY(!rejected && rejected.error().code == Code::StaleRevision);
        rejected = invoke(client, studio, {});
        QVERIFY(!rejected && rejected.error().code == Code::Rejected);
        const auto studioAct = QUuid::createUuid();
        const auto witnessBeforeFault = readFile(database + u".accepted"_s);
        QVERIFY(!witnessBeforeFault.isEmpty());
        refuseObservationReceipt = true;
        rejected = invoke(client, studio, studioAct);
        QVERIFY(!rejected && rejected.error().code == Code::Storage && !refuseObservationReceipt);
        QCOMPARE(observationCounts(database), empty);
        QCOMPARE(readFile(database + u".accepted"_s), witnessBeforeFault);

        // Both windows reach the same writer with a previously unassigned artist.
        const auto deluxeAct = QUuid::createUuid();
        std::optional<AdmissionResult> one, two;
        QElapsedTimer coldTimer;
        QEventLoop windowReplies;
        QTimer::singleShot(5000, &windowReplies, &QEventLoop::quit);
        coldTimer.start();
        qint64 coldNs = 0;
        client.admitCatalogue(first.receiver, {studio, studioAct}, [&](auto result) {
            coldNs = coldTimer.nsecsElapsed();
            one = std::move(result);
            if (two) windowReplies.quit();
        });
        client.admitCatalogue(second.receiver, {deluxe, deluxeAct}, [&](auto result) {
            two = std::move(result);
            if (one) windowReplies.quit();
        });
        windowReplies.exec();
        QVERIFY(one && two);
        QVERIFY(*one && *two && (*one)->observation && (*two)->observation);
        const auto initial = *(*one)->observation;
        const auto edition = *(*two)->observation;
        QCOMPARE((*one)->acceptedFrontier, 1U);
        QCOMPARE((*two)->acceptedFrontier, 2U);
        QCOMPARE(initial.artists.size(), 3U);
        QCOMPARE(initial.artists, edition.artists);
        QVERIFY(initial.artists[0] != initial.artists[1] && initial.artists[0] != initial.artists[2]);
        QVERIFY(initial.subject != edition.subject && initial.listing != edition.listing);
        // The admission and reported playability cannot serve as a recording match.
        namespace runtime = muzaiten::runtime;
        std::optional<Async::Result<runtime::SourceDecisions>> decisions;
        const auto sourceAccount = f.connection();
        QVERIFY(sourceAccount);
        const auto connection = sourceAccount->id.toStdString();
        const auto service = studio.expected.ref.service.toStdString();
        const auto instance = QStringList{id, sourceAccount->id, studio.expected.ref.item, u"recording"_s}
            .join(u'/').toStdString();
        client.queryValue(&client, [initial, connection, service, instance](AppCore &core) {
            const runtime::SourceWindow window{runtime::SourceOccurrence{"selected", initial.subject,
                runtime::OccurrenceSource{initial.listing, connection, {}}, {}}, {}, {}};
            runtime::SourceAvailability availability;
            availability.listings[initial.listing].bound.emplace(connection, runtime::ListingRoute{
                connection, service, true, instance});
            return core.playbackSources(window, availability, {});
        }, [&](auto result) { decisions = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return decisions.has_value(); }));
        QVERIFY(decisions->ok());
        const auto &selection = decisions->value->front();
        QVERIFY(selection && selection->reason == runtime::SourceReason::Original
            && selection->actual && selection->actual->accepted.id == initial.listing);
        const auto initialCounts = observationCounts(database);
        QVERIFY(initialCounts);
        QCOMPARE((*initialCounts)[1], 7);
        QCOMPARE((*initialCounts)[3], 2);
        QCOMPARE((*initialCounts)[4], 2);
        const auto lookups = observationLookupCount.load();
        const auto replay = invoke(client, second.select(0), studioAct);
        QVERIFY(replay && replay->replayed && replay->observation == initial && replay->acceptedFrontier == 1U);
        QCOMPARE(observationLookupCount.load(), lookups);
        QCOMPARE(observationCounts(database), initialCounts);

        const auto otherService = invoke(client, crossService);
        QVERIFY(otherService && otherService->observation);
        QVERIFY(otherService->observation->subject != initial.subject);
        QVERIFY(otherService->observation->listing != initial.listing);
        QCOMPARE(otherService->observation->artists, initial.artists);

        QVERIFY(search(client, first, u"observation-updated"_s));
        const auto updated = first.select(0);
        rejected = invoke(client, updated, studioAct);
        QVERIFY(!rejected && rejected.error().detail == "CORE-COMMAND-ID-REUSED");
        const auto updatedAct = QUuid::createUuid();
        auto lost = std::make_unique<QObject>();
        bool delivered = false;
        client.admitCatalogue(*lost, {updated, updatedAct}, [&](auto) { delivered = true; });
        client.post([&](AppCore &core) {
            lost.reset();
            core.extensionHost()->closeCatalogueRoute(first.route);
        });
        QVERIFY(f.runtime.drain());
        QVERIFY(!lost && !delivered);
        rejected = invoke(client, updated, updatedAct);
        QVERIFY(!rejected && rejected.error().code == Code::StaleRevision);
        QVERIFY(open(client, first) && search(client, first, u"observation-updated"_s));
        const auto updatedReplay = invoke(client, first.select(0), updatedAct);
        QVERIFY(updatedReplay && updatedReplay->replayed && updatedReplay->observation);
        QCOMPARE(updatedReplay->acceptedFrontier, 4U);
        const auto later = *updatedReplay->observation;
        QCOMPARE(later.subject, initial.subject);
        QCOMPARE(later.listing, initial.listing);
        QCOMPARE(later.artists, initial.artists);
        QVERIFY(later.evidence != initial.evidence);
        const auto updatedCounts = observationCounts(database);
        QVERIFY(updatedCounts);
        QCOMPARE((*updatedCounts)[1], 9);
        QCOMPARE((*updatedCounts)[3], 3);
        QCOMPARE((*updatedCounts)[4], 4);

        QVERIFY(!search(client, first, u"observation-too-large"_s));
        QVERIFY(first.reply.has_value());
        QCOMPARE(observationCounts(database), updatedCounts);
        auto &host = f.host();
        const auto account = f.connection();
        QVERIFY(account);
        QVERIFY(host.setEnabled(id, false));
        rejected = invoke(client, deluxe, deluxeAct);
        QVERIFY(!rejected && rejected.error().code == Code::StaleRevision);
        QVERIFY(f.connectHelper(true, true));
        QVERIFY(browseObservations(client, first));
        const auto beforeDisconnect = first.select(0);
        Replies crash;
        f.request(requester, ExtensionCatalogue::Search{u"die"_s, {}}, crash);
        QVERIFY(crash.ready());
        rejected = invoke(client, beforeDisconnect, studioAct);
        QVERIFY(!rejected && rejected.error().code == Code::StaleRevision);
        QCOMPARE(observationCounts(database), updatedCounts);
        QVERIFY(host.setEnabled(id, false));
        QVERIFY(f.connectHelper(true, true));
        QCOMPARE(f.connection()->id, account->id);
        QVERIFY(f.runtime.shutdown());
        QProcess process;
        QStringList arguments{u"--replay-observation"_s, QString::fromStdString(generation.text()),
                              studioAct.toString(), QString::fromStdString(initial.subject),
                              QString::fromStdString(initial.listing), QString::fromStdString(initial.evidence)};
        for (const auto &artist : initial.artists) arguments.append(QString::fromStdString(artist));
        process.start(QCoreApplication::applicationFilePath(), arguments);
        QVERIFY(process.waitForFinished(20000));
        QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(process.exitCode(), 0);
        QCOMPARE(observationCounts(database), updatedCounts);

        RuntimeFixture restarted;
        QVERIFY(restarted.start({}, 10000, &generation));
        auto &current = restarted.client();
        RouteReplies reopened(current);
        QVERIFY(open(current, reopened) && search(current, reopened, u"observation-admission"_s));
        QCOMPARE(reopened.reply->value->session.connection.id, account->id);
        const auto afterRestart = invoke(current, reopened.select(0), studioAct);
        QVERIFY(afterRestart && afterRestart->replayed && afterRestart->observation == initial);
        QCOMPARE(observationCounts(database), updatedCounts);

        if (qEnvironmentVariableIsSet("MUZAITEN_ADMISSION_MEASURE")) {
            const auto narrow = [&](qsizetype expectedRecords) {
                const auto steps = observationLookupSteps.load();
                const auto count = observationLookupCount.load();
                qint64 warmNs = 0;
                const auto result = invoke(current, reopened.select(0), QUuid::createUuid(), &warmNs);
                const auto state = observationCounts(database);
                if (!result || !result->observation || !state || (*state)[1] != expectedRecords
                    || result->observation->subject != initial.subject)
                    return std::uint64_t(0);
                qInfo().nospace() << "observation keys=" << expectedRecords << " cold first commit ns=" << coldNs
                    << " warm new observation ns=" << warmNs << " lookup statements=" << observationLookupCount.load() - count
                    << " lookup VM steps=" << observationLookupSteps.load() - steps;
                return observationLookupSteps.load() - steps;
            };
            const auto small = narrow(9);
            QVERIFY(small > 0);
            RouteReplies growth(current);
            QVERIFY(open(current, growth) && search(current, growth, u"observation-growth"_s));
            QCOMPARE(growth.page().items.size(), 128);
            for (qsizetype row = 0; row < growth.page().items.size(); ++row)
                QVERIFY(invoke(current, growth.select(row)));
            QCOMPARE(narrow(265), small);
            QCOMPARE(observationFullscans.load(), 0U);
        }

        auto &newHost = *restarted.core().extensionHost();
        QVERIFY(newHost.handleIpc(u"extensions-connect"_s, {{u"id"_s, id}}).value(u"ok"_s).toBool());
        const auto priorAccount = reopened.reply->value->session.connection;
        Replies replacement;
        newHost.requestCatalogue(requester, id, priorAccount, ExtensionCatalogue::Search{u"switch"_s, {}}, replacement.receive());
        QVERIFY(replacement.ready());
        const auto replacementReady = [&] {
            for (const auto &extension : newHost.extensions()) {
                if (extension.id != id) continue;
                return std::ranges::any_of(extension.readiness, [&](const auto &service) {
                    return service.capability == capability && service.state == ExtensionReadiness::State::Ready
                        && service.connection && service.connection->id != priorAccount.id;
                });
            }
            return false;
        };
        QTRY_VERIFY(replacementReady());
        QVERIFY(browseObservations(current, reopened));
        QVERIFY(reopened.reply->value->session.connection.id != priorAccount.id);
        rejected = invoke(current, reopened.select(0), studioAct);
        QVERIFY(!rejected && rejected.error().detail == "CORE-COMMAND-ID-REUSED");
        const auto replaced = invoke(current, reopened.select(0));
        QVERIFY(replaced && replaced->observation);
        QVERIFY(replaced->observation->subject != initial.subject && replaced->observation->listing != initial.listing);
        QCOMPARE(replaced->observation->artists.size(), initial.artists.size());
        for (const auto &artist : replaced->observation->artists)
            QVERIFY(std::ranges::find(initial.artists, artist) == initial.artists.end());
        QVERIFY(restarted.shutdown());

        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator reader(*path, domain::DomainOpen::ExistingPair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready && *ready);
        std::optional<domain::CoreResult<domain::PairedCut>> cut;
        QVERIFY(reader.readPair(&requester, {}, [&](auto result) { cut = std::move(result); }));
        QTRY_VERIFY(cut && *cut);
        QCOMPARE((*cut)->coreFrontier, *replaced->acceptedFrontier);
        QCOMPARE((*cut)->historyFrontier, 0U);
        QVERIFY((*cut)->complete());
        const auto snapshot = domain::CoreStore::open(*corePath);
        QVERIFY(snapshot);
        const auto oldEvidence = snapshot->find(initial.evidence);
        const auto newEvidence = snapshot->find(later.evidence);
        QVERIFY(oldEvidence && *oldEvidence && newEvidence && *newEvidence);
        const auto before = md::decodeRecord((*oldEvidence)->body);
        const auto after = md::decodeRecord((*newEvidence)->body);
        const auto *beforeFields = md::member(md::member(before, "value"), "fields");
        const auto *afterFields = md::member(md::member(after, "value"), "fields");
        QVERIFY(beforeFields && afterFields);
        QCOMPARE(md::textMember(*beforeFields, "title"), "Same title");
        QCOMPARE(md::textMember(*afterFields, "title"), "Corrected title");
        const auto *originalDuration = md::get<std::uint64_t>(md::member(*beforeFields, "duration_ms"));
        const auto *correctedDuration = md::get<std::uint64_t>(md::member(*afterFields, "duration_ms"));
        QVERIFY(originalDuration && correctedDuration);
        QCOMPARE(*originalDuration, 0U);
        QCOMPARE(*correctedDuration, (1ULL << 53) - 1);
        QCOMPARE(md::textMember(md::items(md::member(*afterFields, "credits")).front(), "name"), "Updated credit");
        const auto sources = snapshot->recordingSources(initial.subject);
        QVERIFY(sources && sources->size() == 1 && sources->front().id == initial.listing);
        const auto identifiers = snapshot->subjectIdentifiers(initial.subject);
        QVERIFY(identifiers && identifiers->accepted.empty() && identifiers->candidates.empty());
        const auto witnessRoot = qEnvironmentVariable("MUZAITEN_ADMISSION_WITNESSES", f.root.path());
        std::vector<domain::CatalogueItem> records;
        for (const auto &recordId : {initial.subject, initial.listing, initial.evidence, later.evidence,
                                    initial.artists[0], initial.artists[1], initial.artists[2]}) {
            const auto record = snapshot->find(recordId);
            QVERIFY(record && *record);
            records.push_back({md::recordKind((*record)->kind), (*record)->body});
        }
        const QDir witness(witnessRoot);
        writeObservationDocuments(records, witness);
        const auto sharing = readFile(witness.filePath(u"observation-sharing.jsonl"_s));
        QVERIFY(sharing.contains("\"profile\":\"sharing\""));
        QVERIFY(!sharing.contains("private-studio") && !sharing.contains("Updated credit"));
        QVERIFY(!sharing.contains("private-metadata/1") && !sharing.contains(account->id.toUtf8()));
        QVERIFY(!sharing.contains("Act|") && !sharing.contains("ops_observation_identity"));
    }

    // A witnessed Core 5 pair recovers its pending work and accepts an observation on the same generation.
    void observationAdmissionAfterUpgrade()
    {
        Fixture f;
        qputenv("MUZAITEN_STATE_ROOT", f.root.path().toUtf8());
        const auto profile = AppPaths::resolveProfile();
        const QDir fixtures(QDir(qEnvironmentVariable("MUZAITEN_CATALOGUE_FIXTURES"))
                                .filePath(u"../domain/fixtures"_s));
        const auto meta = QJsonDocument::fromJson(readFile(fixtures.filePath(u"pair-r5-v5.json"_s))).object();
        const auto generation = domain::GenerationId::parse(meta.value(u"generation"_s).toString().toStdString());
        QVERIFY(generation);
        const auto root = QDir(profile.data).filePath(u"generations/"_s + QString::fromStdString(generation->text()));
        QVERIFY(QDir().mkpath(root));
        const QDir target(root);
        const auto save = [&](const QString &name, const QByteArray &payload) {
            QFile file(target.filePath(name));
            return !payload.isEmpty() && file.open(QIODevice::WriteOnly)
                && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner) && file.write(payload) == payload.size();
        };
        for (const auto &name : {u"core.sqlite"_s, u"history.sqlite"_s}) {
            QVERIFY(save(name, qUncompress(readFile(fixtures.filePath(name + u".r5-v5.qz"_s)))));
            const auto witness = name + u".accepted"_s;
            QVERIFY(save(witness, meta.value(u"files"_s).toObject().value(witness).toString().toUtf8()));
        }
        {
            QTemporaryDir outside;
            const auto external = outside.filePath(u"library.sqlite"_s);
            QFile file(external);
            QVERIFY(file.open(QIODevice::WriteOnly));
            const QByteArray sentinel("outside the isolated profile");
            QCOMPARE(file.write(sentinel), sentinel.size());
            file.close();
            const auto alias = QDir(profile.data).filePath(u"library.sqlite"_s);
            QVERIFY(QFile::link(external, alias));
            RuntimeFixture blocked;
            QVERIFY(!blocked.start({}, 10000, &*generation));
            QVERIFY(blocked.startupError().contains(u"Store path escapes the isolated state root"_s));
            QVERIFY(blocked.shutdown());
            QCOMPARE(readFile(external), sentinel);
            QVERIFY(QFile::remove(alias));
        }
        QVERIFY(f.start(false, false, &*generation));
        QVERIFY(f.connectHelper());
        auto &client = f.runtime.client();
        RouteReplies route(client);
        QVERIFY(browseObservations(client, route));
        std::optional<AdmissionResult> accepted;
        client.admitCatalogue(route.receiver, {route.select(0), QUuid::createUuid()},
            [&](auto result) { accepted = std::move(result); });
        QTRY_VERIFY(accepted && *accepted && (*accepted)->observation);
        QCOMPARE((*accepted)->acceptedFrontier, 5U);
        const auto recording = (*accepted)->observation->subject;
        QVERIFY(f.runtime.shutdown());

        const auto path = domain::HistoryPath::checked(profile, *generation);
        QVERIFY(path);
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*path, domain::DomainOpen::ExistingPair,
            [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready && *ready);
        const auto origin = fixtureId("origin", 5);
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> receipt;
        QVERIFY(owner.submit(&route.receiver, domain::CoreCommand{"old-grant",
            domain::SetOriginTrust{origin, domain::UserTrust::Grant}, {}},
            [&](auto result) { receipt = std::move(result); }));
        QTRY_VERIFY(receipt && *receipt);
        QVERIFY((*receipt)->replayed);
        QCOMPARE((*receipt)->acceptedFrontier, 2U);

        std::optional<domain::CoreResult<domain::PairedCut>> cut;
        QVERIFY(owner.readPair(&route.receiver, [recording](const domain::PairedRead &pair, const auto &)
                -> domain::CoreResult<void> {
            const auto old = pair.operation(1);
            const auto quarantine = pair.operation(3);
            const auto recovered = pair.operation(4);
            const auto found = pair.core.find(recording);
            if (!old || !*old || (*old)->disposition != domain::PairDisposition::Completed
                || !quarantine || !*quarantine || (*quarantine)->disposition != domain::PairDisposition::Quarantined
                || !recovered || !*recovered || (*recovered)->disposition != domain::PairDisposition::Completed
                || !found || !*found)
                return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Missing migrated result"});
            return {};
        }, [&](auto result) { cut = std::move(result); }));
        QTRY_VERIFY(cut && *cut);
        QCOMPARE((*cut)->coreFrontier, 5U);
        QCOMPARE((*cut)->historyFrontier, 3U);
        QCOMPARE((*cut)->admitted, (*cut)->settled);
        QCOMPARE((*cut)->applied, (*cut)->settled);
        QCOMPARE((*cut)->quarantined, 1U);
    }

    void observationPreparationCost_data()
    {
        QTest::addColumn<bool>("maximum");
        QTest::newRow("representative") << false;
        QTest::newRow("maximum") << true;
    }

    void observationPreparationCost()
    {
        QFETCH(bool, maximum);
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        auto &host = f.host();
        RouteReplies page(host);
        host.openCatalogueRoute(page.route, page.next(), id, u"library"_s);
        QVERIFY(page.ready());
        const auto query = maximum ? u"observation-maximum"_s : u"observation-representative"_s;
        host.queryCatalogueRoute(page.route, page.next(), ExtensionCatalogue::Search{query, {}});
        QVERIFY(page.ready());
        const auto selection = page.select(0);
        const auto charged = page.reply->value->retainedBytes;
        if (maximum) {
            QCOMPARE(page.page().items.size(), 1);
            QVERIFY(charged > 2'000'000 && charged <= 2 * 1024 * 1024);
        }
        // Keep independent preparations of the same checked item alive to
        // measure their incremental working set without another wire decode.
        constexpr int repetitions = 512;
        std::vector<PreparedObservation> retained;
        retained.reserve(repetitions);
        std::array<qint64, repetitions> durations;
        rusage before{}, after{}, encoded{};
        QVERIFY(getrusage(RUSAGE_SELF, &before) == 0);
        for (auto &duration : durations) {
            QElapsedTimer timer;
            timer.start();
            auto observation = host.prepareCatalogueObservation(selection);
            duration = timer.nsecsElapsed();
            QVERIFY(observation);
            retained.push_back(std::move(*observation));
        }
        QVERIFY(getrusage(RUSAGE_SELF, &after) == 0);
        const auto &prepared = retained.front();
        QCOMPARE(prepared.requiredIdentities().size(), maximum ? 60 : 5);
        ObservationAssignments assignments;
        assign(prepared, assignments);
        QElapsedTimer timer;
        timer.start();
        const auto batch = prepared.materialize(assignments, {fixtureId("evidence", 1), fixtureId("origin", 1), 0});
        const auto materializeNs = timer.nsecsElapsed();
        QVERIFY(batch);
        QVERIFY(getrusage(RUSAGE_SELF, &encoded) == 0);
        std::ranges::sort(durations);
        std::size_t bytes = 0;
        for (const auto &record : batch->records) bytes += record.body.size();
        qInfo() << "Observation cost: checked reply charge bytes" << charged << "required IDs" << assignments.size()
                << "prepare median/max ns" << durations[repetitions / 2] << durations.back()
                << "materialize ns/CBOR bytes" << materializeNs << bytes
                << "peak RSS KiB before/512 prepared/encoded" << before.ru_maxrss << after.ru_maxrss << encoded.ru_maxrss;
    }

    void importedRecordingMatchDesktop()
    {
        using enum md::RecordKind;
        Fixture f;
        const auto oldRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const QScopeGuard restore([oldRoot] { qputenv("MUZAITEN_STATE_ROOT", oldRoot); });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(f.root.path()));
        const auto generation = domain::GenerationId::mint();
        const auto path = domain::HistoryPath::checked(AppPaths::resolveProfile(), generation);
        QVERIFY(path);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*path, domain::DomainOpen::InitializePair,
                [&](auto result) { ready = std::move(result); });
            QTRY_VERIFY(ready && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QTRY_VERIFY(closed);
        }
        QVERIFY(f.start(false, false, &generation));
        QVERIFY(f.connectHelper());
        RouteReplies route(f.runtime.client());
        QVERIFY(browseObservations(f.runtime.client(), route));
        const auto admit = [&](int row) -> std::optional<domain::ObservationAdmission> {
            std::optional<AdmissionResult> result;
            f.runtime.client().admitCatalogue(route.receiver, {route.select(row), QUuid::createUuid()},
                [&](auto reply) { result = std::move(reply); });
            if (!QTest::qWaitFor([&] { return result.has_value(); }) || !*result) return {};
            return (*result)->observation;
        };
        const auto studio = admit(0), deluxe = admit(2);
        QVERIFY(studio && deluxe && studio->subject != deluxe->subject);
        const auto firstAccount = f.connection();
        QVERIFY(firstAccount);
        Replies switching;
        f.request(route.receiver, ExtensionCatalogue::Search{u"switch"_s, {}}, switching);
        QTRY_VERIFY(f.connection() && f.connection()->id != firstAccount->id && f.ready());
        QVERIFY(browseObservations(f.runtime.client(), route));
        const auto otherAccount = admit(0);
        QVERIFY(otherAccount && otherAccount->subject != studio->subject);

        auto core = domain::CoreStore::open(path->corePath());
        QVERIFY(core);
        const auto installation = core->installation();
        QVERIFY(installation);
        const auto heldListing = core->find(studio->listing);
        QVERIFY(heldListing && *heldListing);
        const auto listing = md::decodeRecord((*heldListing)->body);
        const auto service = std::string(md::textMember(listing, "service"));
        const auto instance = std::string(md::textMember(listing, "instance"));
        const auto key = std::string(md::textMember(listing, "key"));
        QVERIFY(!instance.empty() && !key.empty());
        core = std::unexpected(domain::CoreError{});
        QVERIFY(f.runtime.shutdown());

        const auto donor = fixtureId("origin", 99), imported = fixtureId("recording", 100);
        const auto importedListing = fixtureId("listing", 100), occurrence = fixtureId("occurrence", 100);
        const auto playlist = fixtureId("playlist", 100);
        const auto donorLink = fixtureId("link", 100);
        const auto sourceLink = [&](std::string_view id, std::string_view listingId, std::string_view recording,
                                    std::string_view origin) {
            auto body = md::object();
            md::setMember(body, "id", md::stringValue(id));
            md::setMember(body, "from", md::stringValue(listingId));
            md::setMember(body, "to", md::stringValue(recording));
            md::setMember(body, "relation", md::stringValue("listing-of"));
            md::setMember(body, "state", md::stringValue("accepted"));
            md::setMember(body, "supersedes", md::Value{md::Value::Array{}});
            md::setMember(body, "at", md::Value{std::uint64_t{1000}});
            md::setMember(body, "origin", md::stringValue(origin));
            return body;
        };

        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator owner(*path, domain::DomainOpen::ExistingPair,
                [&](auto result) { ready = std::move(result); });
            QTRY_VERIFY(ready && *ready);
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> receipt;
            const auto submit = [&](domain::CoreCommand command) {
                receipt.reset();
                const auto submitted = owner.submit(this, std::move(command), [&](auto result) { receipt = std::move(result); });
                if (!submitted) qWarning() << QString::fromStdString(submitted.error().detail);
                if (!submitted || !QTest::qWaitFor([&] { return receipt.has_value(); })) return false;
                if (!*receipt) qWarning() << QString::fromStdString(receipt->error().detail);
                return receipt->has_value();
            };
            QVERIFY(submit({"portable-test-trust", domain::SetOriginTrust{donor, domain::UserTrust::Grant}, {}}));
            domain::AdmitCatalogue batch;
            batch.origin = installation->writerOrigin;
            std::uint8_t ordinal = 1;
            for (const auto *observation : {&*studio, &*deluxe, &*otherAccount}) {
                const auto link = sourceLink(fixtureId("link", ordinal++), observation->listing,
                    observation->subject, installation->writerOrigin);
                batch.records.push_back({Link, md::encodeRecord(link)});
            }
            QVERIFY(submit({"portable-test-source-links", std::move(batch), {}}));
            bool closed = false;
            owner.close([&] { closed = true; });
            QTRY_VERIFY(closed);
        }

        md::TransformOptions options;
        md::TransformContext transform(options);
        md::TransformRecords rows(&transform.memory);
        const auto add = [&](md::RecordKind kind, md::Value body) {
            rows.emplace_back(kind, md::encodeNamed(kind, body), &transform.memory);
        };
        auto header = md::object();
        md::setMember(header, "format", md::stringValue("mzt"));
        md::setMember(header, "version", md::Value{std::uint64_t{1}});
        md::setMember(header, "draft", md::Value{std::uint64_t{6}});
        md::setMember(header, "profile", md::stringValue("private"));
        md::setMember(header, "kind", md::stringValue("playlist"));
        md::setMember(header, "name", md::stringValue("Imported match"));
        md::setMember(header, "playlist", md::stringValue(playlist));
        md::setMember(header, "origin", md::stringValue(donor));
        md::setMember(header, "revision", md::stringValue(fixtureId("revision", 100)));
        auto recording = md::object();
        md::setMember(recording, "id", md::stringValue(imported));
        md::setMember(recording, "title", md::stringValue("Imported match"));
        add(Recording, std::move(recording));
        auto donorSource = md::object();
        md::setMember(donorSource, "id", md::stringValue(importedListing));
        md::setMember(donorSource, "scope", md::stringValue("account"));
        md::setMember(donorSource, "service", md::stringValue(service));
        md::setMember(donorSource, "instance", md::stringValue(instance));
        md::setMember(donorSource, "key", md::stringValue(key));
        add(Listing, std::move(donorSource));
        add(Link, sourceLink(donorLink, importedListing, imported, donor));
        auto position = md::object(), display = md::object();
        md::setMember(display, "title", md::stringValue("Imported match"));
        md::setMember(position, "id", md::stringValue(occurrence));
        md::setMember(position, "recording", md::stringValue(imported));
        md::setMember(position, "status", md::stringValue("resolved"));
        md::setMember(position, "display", std::move(display));
        add(Occurrence, std::move(position));
        const auto file = QFile::encodeName(f.root.filePath(u"match.mzt"_s)).toStdString();
        md::writeCheckedDocument(md::Carrier::Mzt, header, rows, file, transform, false);

        NavigationFixture desktop({}, RuntimeHost::Mode::Threaded);
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        desktop.showWindow();
        const auto shortcuts = desktop.window()->findChildren<QShortcut *>();
        const auto shortcut = std::ranges::find_if(shortcuts, [](const auto *shortcut) {
            return shortcut->key() == QKeySequence(u"3"_s) && shortcut->isEnabled();
        });
        QVERIFY(shortcut != shortcuts.end());
        (*shortcut)->activated();
        auto *view = desktop.window()->findChild<PlaylistView *>();
        QVERIFY(view);
        auto *list = view->findChild<QListWidget *>(u"PlaylistList"_s);
        auto *table = view->findChild<QTableView *>(u"PlaylistItemTable"_s);
        QVERIFY(list && table);
        std::optional<QJsonObject> receipt;
        desktop.client()->importPortable(view, {file, {}}, [&](const auto &result) { receipt = result; });
        QTRY_VERIFY(receipt);
        QVERIFY2(!receipt->contains(u"error"_s), qPrintable(receipt->value(u"error"_s).toString()));
        QTRY_VERIFY(list->item(0));
        list->setCurrentRow(0);
        QTRY_COMPARE(table->model()->rowCount(), 1);
        const auto fromImported = domain::portableMatches(path->corePath(), imported);
        const auto fromLocal = domain::portableMatches(path->corePath(), studio->subject);
        QVERIFY(fromImported && fromLocal);
        QCOMPARE(fromImported->size(), 1U);
        QCOMPARE(fromLocal->size(), 1U);
        QCOMPARE(fromImported->front().other, studio->subject);
        QCOMPARE(fromLocal->front().basis, fromImported->front().basis);
        QVERIFY(fromImported->front().label.ends_with(key));
        for (const auto *control : {&*deluxe, &*otherAccount}) {
            const auto distinct = domain::portableMatches(path->corePath(), control->subject);
            QVERIFY(distinct && distinct->empty());
        }
        const auto database = QDir(f.root.path()).filePath(u"data/generations/"_s
            + QString::fromStdString(std::string(generation.text())) + u"/core.sqlite"_s);
        const auto before = observationCounts(database);
        QVERIFY(before);
        QSignalSpy notices(view, &PlaylistView::playlistNotice);
        const auto launch = [&](bool confirm, bool withdraw) {
            QString option;
            bool action = false;
            QTimer interaction;
            interaction.setInterval(10);
            connect(&interaction, &QTimer::timeout, this, [&] {
                if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                    if (dialog->windowTitle() != u"Recording matches"_s) return;
                    if (const auto *combo = dialog->findChild<QComboBox *>(); combo && combo->count() == 1)
                        option = combo->currentText();
                    interaction.stop();
                    if (confirm) dialog->accept();
                    else dialog->reject();
                } else if (!action) {
                    auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                    if (!menu) return;
                    for (auto *item : menu->actions()) {
                        if (item->text() != u"Inspect recording matches…"_s) continue;
                        action = true;
                        item->trigger();
                        menu->close();
                        break;
                    }
                }
            });
            interaction.start();
            QTimer::singleShot(2500, &interaction, [&] {
                if (auto *menu = QApplication::activePopupWidget()) menu->close();
                if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) dialog->reject();
                interaction.stop();
            });
            table->customContextMenuRequested(table->visualRect(table->model()->index(0, 0)).center());
            return QTest::qWaitFor([&] { return !interaction.isActive(); }, 3000) && action
                && option.startsWith(withdraw ? u"Withdraw match with "_s : u"Accept match with "_s)
                && option.contains(QString::fromStdString(studio->subject))
                && (withdraw || option.contains(QString::fromStdString(key)));
        };
        QVERIFY(launch(false, false));
        QVERIFY(notices.isEmpty());
        QCOMPARE(observationCounts(database), before);
        QVERIFY(launch(true, false));
        QTRY_VERIFY(!notices.isEmpty());
        QCOMPARE(notices.takeLast().front().toString(), u"Recording match accepted"_s);
        const auto accepted = domain::portableMatches(path->corePath(), imported);
        QVERIFY(accepted && accepted->size() == 1 && accepted->front().withdraw);
        const auto acceptedId = accepted->front().basis;
        QVERIFY(launch(true, true));
        QTRY_VERIFY(!notices.isEmpty());
        QCOMPARE(notices.takeLast().front().toString(), u"Recording match withdrawn"_s);
        QVERIFY(desktop.shutdown());

        const auto reopened = domain::CoreStore::open(path->corePath());
        QVERIFY(reopened);
        const auto order = reopened->playlistOccurrences(playlist);
        QVERIFY(order && order->size() == 1);
        QCOMPARE(md::textMember(order->front().body, "id"), occurrence);
        QCOMPARE(md::textMember(order->front().body, "recording"), imported);
        for (const auto &id : {studio->subject, imported, importedListing, donorLink, acceptedId}) {
            const auto found = reopened->find(id);
            QVERIFY(found && *found);
        }
        const auto final = reopened->find(donorLink);
        QCOMPARE(md::textMember(md::decodeRecord((*final)->body), "origin"), donor);
        const auto again = domain::portableMatches(path->corePath(), imported);
        QVERIFY(again && again->size() == 1 && !again->front().withdraw);
    }

    void nativeActions()
    {
        Fixture f;
        const auto generation = domain::GenerationId::mint();
        qputenv("MUZAITEN_STATE_ROOT", f.root.path().toUtf8());
        const auto path = domain::HistoryPath::checked(AppPaths::resolveProfile(), generation);
        QVERIFY(path);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*path, domain::DomainOpen::InitializePair,
                [&](auto result) { ready = std::move(result); });
            QTRY_VERIFY(ready && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QTRY_VERIFY(closed);
        }
        QVERIFY(f.start(true, false, &generation, true));
        QVERIFY(f.connectHelper(true, true));
        auto &core = f.runtime.core();
        auto &client = f.runtime.client();
        RouteReplies route(client);
        const auto search = [&] {
            client.queryCatalogue(route.route, route.next(), ExtensionCatalogue::Search{u"native-actions"_s, {}});
            return route.ready();
        };
        client.openCatalogue(route.route, route.next(), id, u"library"_s);
        QVERIFY(route.ready() && search());
        QCOMPARE(route.reply->value->presentation.components.size(), 9);
        const auto invokes = [&] {
            return std::ranges::count_if(f.checks(), [](const auto &line) { return line.startsWith(u"invoke:"_s); });
        };
        const auto frontier = [&]() -> qulonglong {
            const auto core = domain::CoreStore::open(path->corePath());
            if (!core) return 0;
            const auto installation = core->installation();
            return installation ? installation->frontier : 0;
        };
        const auto count = frontier();
        QVERIFY(search());
        const auto item = route.page().items.first();
        QVERIFY(item.artwork);
        const auto key = ExtensionArtwork::cacheKey(route.reply->value->session, *item.artwork, ExtensionArtwork::Size::Row);
        QVERIFY(key);
        std::optional<ExtensionArtwork::RouteImage> image;
        connect(&f.host(), &ExtensionHost::catalogueArtworkUpdated, &route.receiver,
            [&](ExtensionArtwork::RouteImage pixels) { image = std::move(pixels); });
        f.host().requestCatalogueArtwork({route.route, item.artwork->handle, route.serial, 1, false,
            ExtensionArtwork::Size::Row, ExtensionArtwork::CachedRendition{*key, QByteArray(32 * 32 * 4, 'x')}});
        QVERIFY(image && image->rgba.size() == 32 * 32 * 4);
        (void)f.statusJson();
        QCOMPARE(invokes(), 0);
        QCOMPARE(frontier(), count);
        QVERIFY(core.player()->queue().isEmpty());

        const auto select = [&](int index) {
            const auto subject = route.select(0);
            return ActionSelection{route.route, subject.serial, false, route.reply->value->session, index,
                subject.expected.ref, core.player()->queueRevision()};
        };
        const auto submit = [&](ActionSelection selection, const QJsonObject &input = {},
                                AppCore::PlayIntent intent = AppCore::PlayIntent::Default) {
            const auto reply = std::make_shared<std::optional<QJsonObject>>();
            core.submitCatalogueAction(selection, input, [reply](auto result) { *reply = std::move(result); }, intent);
            if (!QTest::qWaitFor([reply] { return reply->has_value(); }))
                return QJsonObject{{u"error"_s, u"Action did not return a receipt"_s}};
            return **reply;
        };
        const auto denied = [&](ActionSelection action, const QJsonObject &input = {}) {
            return submit(action, input).contains(u"error"_s);
        };

        QVERIFY(denied(select(6), {{u"text"_s, u"withheld grant"_s}}));
        QCOMPARE(invokes(), 0);
        QVERIFY(f.host().setEnabled(id, true, false, {u"actions"_s}));
        QVERIFY(f.connectHelper(true, true));
        client.openCatalogue(route.route, route.next(), id, u"library"_s);
        QVERIFY(route.ready() && search());

        QVERIFY(denied(select(4))); // The visible subject has not been admitted to Core.
        QVERIFY(denied(select(8))); // An action-only declaration has no native outcome.
        QVERIFY(denied(select(9)));
        auto wrongSubject = select(1);
        wrongSubject.subject.key = u"another-subject"_s;
        QVERIFY(denied(wrongSubject));
        auto staleRevision = select(1);
        --staleRevision.revision;
        QVERIFY(denied(staleRevision));
        const auto oldPage = select(6);
        QVERIFY(search());
        QVERIFY(denied(oldPage, {{u"text"_s, u"hello"_s}}));
        QVERIFY(denied(select(6), {{u"password"_s, u"example"_s}}));
        QVERIFY(denied(select(6), {{u"text"_s, QString(1025, u'a')}}));
        QCOMPARE(invokes(), 0);
        QVERIFY(denied(select(6), {{u"text"_s, u"wrong-outcome"_s}}));
        QVERIFY(denied(select(6), {{u"text"_s, u"wrong-subject"_s}}));
        const auto message = submit(select(6), {{u"text"_s, u"hello"_s}});
        QVERIFY2(!message.contains(u"error"_s), qPrintable(message.value(u"error"_s).toString()));
        QCOMPARE(message.value(u"message"_s).toString(), u"Native reply"_s);
        QVERIFY(core.player()->queue().isEmpty());

        std::optional<AdmissionResult> admission;
        f.host().admitCatalogue({route.select(0), QUuid::createUuid()}, [&](auto result) { admission = std::move(result); });
        QTRY_VERIFY(admission && *admission);
        const auto recording = QString::fromStdString((*admission)->observation->subject);
        QCOMPARE(submit(select(4)).value(u"ratingEdit"_s).toObject().value(u"value"_s).toInt(), 73);
        const auto preference = submit(select(5)).value(u"preferenceEdit"_s).toObject();
        QCOMPARE(preference.value(u"subject"_s).toString(), recording);
        QCOMPARE(preference.value(u"value"_s).toString(), u"dislike"_s);

        for (const int index : {1, 7, 2}) {
            const auto before = core.player()->queue().size();
            QVERIFY(submit(select(index)).contains(u"revision"_s));
            QCOMPARE(core.player()->queue().size(), before + 1);
        }
        // Default PlayNow on an already-queued recording jumps without replacing; explicit Replace resets queue to 1.
        QVERIFY(submit(select(3)).contains(u"revision"_s));
        QCOMPARE(core.player()->queue().size(), 3);
        QVERIFY(submit(select(3), {}, AppCore::PlayIntent::Replace).contains(u"revision"_s));
        QCOMPARE(core.player()->queue().size(), 1);
        // A playlist subject cannot use direct single-track enqueue, but a manifest-declared
        // catalogue invoke action returning an items list queues all returned tracks.
        client.queryCatalogue(route.route, route.next(), ExtensionCatalogue::Search{u"native-collection"_s, {}});
        QVERIFY(route.ready());
        QVERIFY(denied(select(1)));
        const auto beforeCollection = core.player()->queue().size();
        const auto collectionReceipt = submit(select(2));
        QVERIFY2(collectionReceipt.contains(u"revision"_s), qPrintable(collectionReceipt.value(u"error"_s).toString()));
        QCOMPARE(core.player()->queue().size(), beforeCollection + 2);
        QCOMPARE(core.player()->queue().at(beforeCollection).title, u"Mix Track A"_s);
        QCOMPARE(core.player()->queue().at(beforeCollection + 1).title, u"Mix Track B"_s);
        QVERIFY(search());
        std::optional<Async::Result<ActionResult>> legacy;
        f.host().invokeAction(id, u"legacy"_s, {}, [&](auto result) { legacy = std::move(result); });
        QTRY_VERIFY(legacy && legacy->ok());
        QCOMPARE(legacy->value->message, u"Legacy reply"_s);

        // Capture the approval coordinates before the input sheet opens.
        const auto prompting = select(6);
        const auto previous = f.connection();
        QVERIFY(previous);
        const auto before = invokes();
        QObject owner;
        Replies switching;
        f.request(owner, ExtensionCatalogue::Search{u"switch"_s, {}}, switching);
        QTRY_VERIFY(f.connection() && f.connection()->id != previous->id);
        QVERIFY(denied(prompting, {{u"text"_s, u"accepted after replacement"_s}}));
        QCOMPARE(invokes(), before);
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(denied(prompting, {{u"text"_s, u"accepted after disable"_s}}));
        QCOMPARE(invokes(), before);
    }

    void presentationBounds()
    {
        const auto row = QJsonObject{
            {u"ref"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"release"_s}, {u"key"_s, u"1"_s}}},
            {u"subject_kind"_s, u"release"_s}, {u"fields"_s, QJsonObject{{u"title"_s, u"Test release"_s}}}};
        const auto checked = [&](QJsonArray components) {
            return Wire::decode({{u"items"_s, QJsonArray{row}}, {u"next"_s, QJsonValue::Null},
                {u"presentation"_s, QJsonObject{{u"pm_version"_s, 1}, {u"components"_s, components}}}},
                Browse{u"library"_s, {}});
        };
        QVERIFY(!Wire::invocation(QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s,
            QJsonArray{QJsonObject{{u"id"_s, u"password"_s}, {u"label"_s, u"Password"_s}, {u"kind"_s, u"secret"_s}}}}}));
        const auto grid = QJsonObject{{u"type"_s, u"grid"_s}, {u"rows"_s, QJsonArray{0}}};
        QJsonArray level{grid};
        for (int i = 0; i < 3; ++i) level = {QJsonObject{{u"type"_s, u"group"_s}, {u"components"_s, level}}};
        auto decoded = checked(level);
        QVERIFY(decoded);
        QCOMPARE(decoded->presentation.mode, Presentation::Mode::Layout);
        decoded = checked({QJsonObject{{u"type"_s, u"group"_s}, {u"components"_s, level}}});
        QVERIFY(decoded);
        QCOMPARE(decoded->presentation.mode, Presentation::Mode::Fallback);
        for (const QJsonArray &components : {
            QJsonArray{grid, grid},
            QJsonArray{QJsonObject{{u"type"_s, u"list"_s}, {u"rows"_s, QJsonArray{1}}}},
            QJsonArray{QJsonObject{{u"type"_s, u"text"_s}, {u"text"_s, QString(1025, u'x')}}},
        }) {
            decoded = checked(components);
            QVERIFY(decoded);
            QCOMPARE(decoded->presentation.mode, Presentation::Mode::Fallback);
            QCOMPARE(std::get<Page>(decoded->content).items.size(), 1);
        }
    }

    // A native caller at normal AppCore startup can follow both page and
    // query continuations. The returned observations keep exact subject and
    // credit identities and distinguish missing, null, withheld and zero.
    void typedPagesSearchAndDetail()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject browse, search, details;
        Replies first, second, search1, search2, track, album, unknown, empty;
        f.runtime.client().post([&](AppCore &core) {
            core.extensionHost()->requestCatalogue(browse, id, *f.connection(), Browse{u"library"_s, {}}, first.receive());
        });
        QVERIFY(first.ready());
        QVERIFY(first.page());
        QCOMPARE(first.page()->items.size(), 1);
        QVERIFY(!first.page()->next.isNull());
        const auto &item = first.page()->items.first();
        QCOMPARE(item.source.ref, (Reference{u"example"_s, u"track"_s, u"1"_s}));
        QCOMPARE(item.source.reportedScope, ReportedScope::Public);
        QCOMPARE(first.values.first().value->session.connection, *f.connection());
        QVERIFY(!first.values.first().value->session.fingerprint.isEmpty());
        QCOMPARE(item.kind, SubjectKind::Track);
        QVERIFY(item.listing.has_value());
        QCOMPARE(item.playability(), Playability::Playable);
        QCOMPARE(std::get<QString>(item.fields.title), u"Track 1"_s);
        QCOMPARE(std::get<QString>(item.fields.released), u"2024-02-29"_s);
        QCOMPARE(std::get<ReplayGain>(item.fields.replayGain).gainDb, u"-7.10"_s);
        QVERIFY(std::holds_alternative<Null>(item.fields.version));
        QVERIFY(std::holds_alternative<Absent>(item.fields.originalReleased));
        QCOMPARE(std::get<PrivacyClass>(item.fields.copyright), PrivacyClass::Private);
        const auto *duration = std::get_if<quint64>(&item.fields.durationMs);
        QVERIFY(duration);
        QCOMPARE(*duration, 0U);
        QCOMPARE(std::get<bool>(item.fields.explicitContent), false);
        QCOMPARE(std::get<QVector<QString>>(item.fields.identifiers), (QVector<QString>{
            u"example/track:1"_s, u"isrc:GBABC2500001"_s, u"isrc:GBABC2500002"_s, u"isrc:ambiguous"_s}));
        const auto &credits = std::get<QVector<Credit>>(item.fields.credits);
        QCOMPARE(credits.size(), 2);
        QCOMPARE(credits[0].name, u"North"_s);
        QCOMPARE(credits[1].name, credits[0].name);
        QVERIFY(credits[0].artist && credits[1].artist);
        QCOMPARE(credits[0].artist->ref, (Reference{u"example"_s, u"artist"_s, u"a"_s}));
        QCOMPARE(credits[1].artist->ref, (Reference{u"example"_s, u"performer"_s, u"b"_s}));
        QCOMPARE(credits[0].artist->reportedScope, ReportedScope::Public);
        QCOMPARE(credits[1].artist->reportedScope, ReportedScope::Account);
        QCOMPARE(credits[0].join, u" & "_s);
        QVERIFY(!credits[1].join);
        const auto &contributors = std::get<QVector<Contributor>>(item.fields.contributors);
        QCOMPARE(contributors.first().artist->ref, credits[1].artist->ref);
        QCOMPARE(contributors.first().roles[1].text, u"Programming"_s);
        QVERIFY(!contributors.first().roles[1].role);
        QCOMPARE(std::get<QString>(item.listing->form), u"audio-track"_s);
        QCOMPARE(std::get<QVector<Rendition>>(item.listing->quality).first().sampleRateHz, 48000U);
        QVERIFY(item.artwork);
        QCOMPARE(item.artwork->ref, u"cover"_s);
        QCOMPARE(item.artwork->sha256, QByteArray(32, '\xab'));
        QCOMPARE(item.artwork->width, 320);
        QCOMPARE(item.artwork->height, 200);

        f.request(browse, Browse{u"library"_s, first.page()->next}, second);
        f.request(search, ExtensionCatalogue::Search{u"paged-search"_s, {}}, search1);
        QVERIFY(second.ready());
        QVERIFY(search1.ready());
        QVERIFY(second.page() && search1.page());
        QVERIFY(second.page()->next.isNull());
        QVERIFY(!search1.page()->next.isNull());
        f.request(search, ExtensionCatalogue::Search{u"paged-search"_s, search1.page()->next}, search2);
        QVERIFY(search2.ready());
        QVERIFY(search2.page());
        QCOMPARE(search2.page()->items.first().source.ref.key, u"2"_s);
        QCOMPARE(second.page()->items.first().source.ref.key, u"2"_s);

        f.request(details, detail(u"track"_s, u"2"_s, SubjectKind::Track), track);
        QVERIFY(track.ready());
        QVERIFY(track.item());
        f.request(details, detail(u"album"_s, u"2"_s, SubjectKind::Release), album);
        QVERIFY(album.ready());
        QVERIFY(album.item());
        QCOMPARE(track.item()->source.ref.service, album.item()->source.ref.service);
        QCOMPARE(track.item()->source.ref.key, album.item()->source.ref.key);
        QVERIFY(track.item()->source.ref != album.item()->source.ref);
        const auto &secondTrack = second.page()->items.first();
        QCOMPARE(secondTrack.source.reportedScope, ReportedScope::Unspecified);
        QCOMPARE(track.item()->playability(), Playability::Unplayable);
        QVERIFY(!album.item()->listing.has_value());
        QCOMPARE(album.item()->playability(), Playability::Unknown);
        QVERIFY(std::get<QVector<Credit>>(secondTrack.fields.credits).first().artist.has_value());
        QCOMPARE(std::get<QVector<Credit>>(secondTrack.fields.credits).first().artist->ref, credits[1].artist->ref);
        QVERIFY(track.item()->listing.has_value());
        QCOMPARE(std::get<QVector<Rendition>>(track.item()->listing->quality).first().sampleRateHz, 96000U);
        QCOMPARE(std::get<QVector<Rendition>>(track.item()->listing->quality).first().bitDepth, 24U);
        QCOMPARE(std::get<QString>(album.item()->fields.title), u"Track 2 (Deluxe)"_s);
        QCOMPARE(std::get<QString>(album.item()->fields.version), u"Deluxe"_s);
        QVERIFY(std::get<QVector<QString>>(album.item()->fields.labels).isEmpty());
        QVERIFY(std::holds_alternative<Null>(album.item()->fields.originalReleased));

        f.request(details, detail(u"album"_s, u"missing"_s, SubjectKind::Release), unknown);
        f.request(browse, Browse{u"empty"_s, {}}, empty);
        QVERIFY(unknown.ready());
        QCOMPARE(unknown.error(), u"unknown_item"_s);
        QVERIFY(empty.ready());
        QVERIFY(empty.page() && empty.page()->items.isEmpty() && empty.page()->next.isNull());
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        QVERIFY(f.runtime.client().player()->queue().isEmpty());
    }

    // A continuation belongs to one live owner and route. Killing or editing
    // a navigation fences already sent and already read results.
    void navigationAndCancellation()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner, other;
        Replies first, foreign, route, method, staleToken, second;
        f.request(owner, Browse{u"library"_s, {}}, first);
        QVERIFY(first.ready());
        QVERIFY(first.page());
        const auto cursor = first.page()->next;
        const auto before = f.sent();
        f.request(other, Browse{u"library"_s, cursor}, foreign);
        f.request(owner, Browse{u"other-destination"_s, cursor}, route);
        f.request(owner, ExtensionCatalogue::Search{u"library"_s, cursor}, method);
        QVERIFY(foreign.ready() && route.ready() && method.ready());
        for (const auto *reply : {&foreign, &route, &method})
            QCOMPARE(reply->error(), u"stale_cursor"_s);
        QCOMPARE(f.sent(), before);
        f.request(owner, Browse{u"library"_s, cursor}, second);
        f.request(owner, Browse{u"library"_s, cursor}, staleToken);
        QVERIFY(second.ready() && staleToken.ready());
        QVERIFY(second.page());
        QCOMPARE(staleToken.error(), u"stale_cursor"_s);

        Replies oldSearch, newSearch;
        f.request(owner, ExtensionCatalogue::Search{u"hold-old-query"_s, {}}, oldSearch);
        QTRY_VERIFY(f.checks().contains(u"held:hold-old-query"_s));
        f.request(owner, ExtensionCatalogue::Search{u"new"_s, {}}, newSearch);
        QVERIFY(oldSearch.ready() && newSearch.ready());
        QCOMPARE(oldSearch.values.first().status, Async::Status::Superseded);
        QCOMPARE(oldSearch.error(), u"stale_navigation"_s);
        QVERIFY(newSearch.page());
        QCOMPARE(newSearch.page()->items.first().source.ref.key, u"2"_s);
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-old-query"_s));

        Replies canceled;
        const auto held = f.request(owner, ExtensionCatalogue::Search{u"hold-user-cancel"_s, {}}, canceled);
        QTRY_VERIFY(f.checks().contains(u"held:hold-user-cancel"_s));
        f.host().cancel(held);
        QVERIFY(canceled.ready());
        QCOMPARE(canceled.values.first().status, Async::Status::Canceled);
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-user-cancel"_s));

        Replies alreadyRead;
        Async::RequestId readRequest = 0;
        bool afterWire = false;
        QObject::connect(&f.host(), &ExtensionHost::extensionsChanged, &owner, [&] {
            for (const auto &status : f.status().readiness) {
                if (status.capability == capability && status.reason == u"storage_unavailable"_s) {
                    afterWire = true;
                    f.host().cancel(readRequest);
                }
            }
        });
        readRequest = f.request(owner, ExtensionCatalogue::Search{u"wire-delivered"_s, {}}, alreadyRead);
        QVERIFY(alreadyRead.ready());
        QVERIFY(afterWire);
        QCOMPARE(alreadyRead.values.first().status, Async::Status::Canceled);
        QVERIFY(!alreadyRead.values.first().value);

        Replies vanished;
        auto destroyed = std::make_unique<QObject>();
        f.request(*destroyed, ExtensionCatalogue::Search{u"hold-owner-destroyed"_s, {}}, vanished);
        QTRY_VERIFY(f.checks().contains(u"held:hold-owner-destroyed"_s));
        destroyed.reset();
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-owner-destroyed"_s));
        Replies final;
        f.request(other, ExtensionCatalogue::Search{u"empty"_s, {}}, final);
        QVERIFY(final.ready() && final.page());
        QVERIFY(vanished.values.isEmpty());
        QCOMPARE(oldSearch.values.size(), 1);
        QCOMPARE(canceled.values.size(), 1);
        QCOMPARE(alreadyRead.values.size(), 1);
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        QVERIFY(f.runtime.client().player()->queue().isEmpty());
        QVERIFY(f.cleanDiagnostics());
    }

    // Authorization and lifecycle changes remove pending work and cursors.
    // The same durable account can reopen with a different generation.
    void approvalAndAccountBinding()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper(false));
        QObject owner, change;
        Replies denied, first, held, reopen, wrongConnection, wrongCursor, replacement, revoked;
        f.request(owner, Browse{u"library"_s, {}}, denied);
        QVERIFY(denied.ready());
        QCOMPARE(denied.error(), u"capability_denied"_s);
        QCOMPARE(f.sent(), 0);
        QVERIFY(f.connectHelper());
        const auto initial = *f.connection();
        f.request(owner, Browse{u"library"_s, {}}, first);
        QVERIFY(first.ready() && first.page());
        const auto cursor = first.page()->next;
        f.request(change, ExtensionCatalogue::Search{u"reconnect"_s, {}}, reopen);
        QVERIFY(reopen.ready());
        QCOMPARE(reopen.error(), u"stale_connection"_s);
        QTRY_VERIFY(f.ready() && f.connection()->generation > initial.generation);
        const auto reopened = *f.connection();
        QCOMPARE(reopened.id, initial.id);
        QCOMPARE(reopened.generation, initial.generation + 1);
        f.host().requestCatalogue(owner, id, initial, Browse{u"library"_s, cursor}, wrongConnection.receive());
        f.request(owner, Browse{u"library"_s, cursor}, wrongCursor);
        QVERIFY(wrongConnection.ready() && wrongCursor.ready());
        QCOMPARE(wrongConnection.error(), u"stale_connection"_s);
        QCOMPARE(wrongCursor.error(), u"stale_cursor"_s);

        f.request(owner, ExtensionCatalogue::Search{u"hold-account-switch"_s, {}}, held);
        QTRY_VERIFY(f.checks().contains(u"held:hold-account-switch"_s));
        f.request(change, ExtensionCatalogue::Search{u"switch"_s, {}}, replacement);
        QVERIFY(held.ready() && replacement.ready());
        QCOMPARE(held.error(), u"stale_connection"_s);
        QCOMPARE(replacement.error(), u"stale_connection"_s);
        QTRY_VERIFY(f.ready() && f.connection()->id != reopened.id);
        QVERIFY(f.connection()->id != reopened.id);
        f.request(owner, ExtensionCatalogue::Search{u"hold-revoked"_s, {}}, revoked);
        QTRY_VERIFY(f.checks().contains(u"held:hold-revoked"_s));
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(revoked.ready());
        QCOMPARE(revoked.error(), u"capability_denied"_s);
        QVERIFY(!revoked.values.first().value);
        QVERIFY(f.cleanDiagnostics());
    }

    void readiness_data()
    {
        QTest::addColumn<QString>("query");
        QTest::addColumn<QString>("code");
        QTest::newRow("signed out") << u"signed-out"_s << u"needs_sign_in"_s;
        QTest::newRow("upstream outage") << u"outage"_s << u"upstream_unavailable"_s;
        QTest::newRow("unavailable") << u"unavailable"_s << u"unavailable"_s;
        QTest::newRow("helper death") << u"die"_s << u"extension_unavailable"_s;
        QTest::newRow("oversized wire line") << u"line-limit"_s << u"invalid_catalogue_reply"_s;
    }
    void readiness()
    {
        QFETCH(QString, query);
        QFETCH(QString, code);
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner, other;
        Replies bad, next;
        f.request(owner, ExtensionCatalogue::Search{query, {}}, bad);
        QVERIFY(bad.ready());
        QCOMPARE(bad.error(), code);
        QVERIFY(!bad.values.first().value);
        const auto sent = f.sent();
        f.request(other, Browse{u"empty"_s, {}}, next);
        QVERIFY(next.ready());
        QCOMPARE(next.error(), query == u"line-limit"_s ? u"extension_unavailable"_s : code);
        QCOMPARE(f.sent(), sent);
    }

    // Reject identity/type/quantity failures without delivering a partial item
    // or copying an arbitrary helper code into any native error or diagnostic.
    void invalidAndPrivateValues()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner;
        for (const auto &name : {u"wrong-subject"_s, u"portable-id"_s, u"wrong-type"_s, u"bad-date"_s,
                 u"album-credit"_s, u"bad-withheld"_s, u"bad-code-order"_s, u"bad-artwork"_s, u"bad-url"_s, u"bad-cursor"_s,
                 u"bad-text-size"_s, u"bad-rendition"_s, u"deep"_s, u"item-limit"_s, u"retained-limit"_s}) {
            Replies invalid;
            f.request(owner, ExtensionCatalogue::Search{name, {}}, invalid);
            QVERIFY2(invalid.ready(), qPrintable(name));
            QVERIFY2(invalid.error() == u"invalid_catalogue_reply"_s, qPrintable(name + u": "_s + invalid.error()));
            QVERIFY(!invalid.values.first().value);
        }
        Replies wrongItem;
        f.request(owner, detail(u"track"_s, u"wrong-item"_s, SubjectKind::Track), wrongItem);
        QVERIFY(wrongItem.ready());
        QCOMPARE(wrongItem.error(), u"invalid_catalogue_reply"_s);
        for (const auto &name : {u"wrong-echo"_s, u"wrong-generation"_s, u"wrong-error-scope"_s}) {
            Replies wrong;
            f.request(owner, ExtensionCatalogue::Search{name, {}}, wrong);
            QVERIFY(wrong.ready());
            QCOMPARE(wrong.error(), u"stale_connection"_s);
        }
        Replies stale, unknownError, protectedFields;
        f.request(owner, ExtensionCatalogue::Search{u"stale-wire-cursor"_s, {}}, stale);
        QVERIFY(stale.ready());
        QCOMPARE(stale.error(), u"stale_cursor"_s);
        f.request(owner, ExtensionCatalogue::Search{u"unknown-error"_s, {}}, unknownError);
        QVERIFY(unknownError.ready());
        QCOMPARE(unknownError.error(), u"extension_request_failed"_s);
        f.request(owner, ExtensionCatalogue::Search{u"raw-secrets"_s, {}}, protectedFields);
        QVERIFY(protectedFields.ready() && protectedFields.page());
        QCOMPARE(std::get<QString>(protectedFields.page()->items.first().fields.title), u"Track 1"_s);
        QVERIFY(f.cleanDiagnostics());
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        QVERIFY(f.runtime.client().player()->queue().isEmpty());
    }

    // Measure the real pipe path and the checked projection separately, then
    // fill both host limits and make sure cancellation/close frees capacity.
    void boundsAndCleanup()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner;
        Replies nearLimit;
        QElapsedTimer timer;
        timer.start();
        f.request(owner, ExtensionCatalogue::Search{u"measure"_s, {}}, nearLimit);
        QVERIFY(nearLimit.ready() && nearLimit.page());
        const auto roundTrip = timer.nsecsElapsed();
        QCOMPARE(nearLimit.page()->items.size(), 200);
        const auto wire = readFile(f.state(u"measurement.json"_s));
        QVERIFY(wire.size() > 950000 && wire.size() < 1024 * 1024);
        const auto data = QJsonDocument::fromJson(wire).object();
        QVector<qint64> ns;
        for (int i = 0; i < 15; ++i) {
            timer.restart();
            const auto parsed = Wire::decode(data, ExtensionCatalogue::Search{u"measure"_s, {}});
            ns.append(timer.nsecsElapsed());
            QVERIFY(parsed && parsed->retainedBytes == nearLimit.values.first().value->retainedBytes);
        }
        std::ranges::sort(ns);
        qInfo() << "Catalogue 200-item result bytes (JSON payload / accounted retained):"
                << wire.size() << nearLimit.values.first().value->retainedBytes
                << "native round-trip ns:" << roundTrip
                << "typed projection ns (median / max):" << ns[7] << ns.last();

        std::array<QObject, Wire::maxNavigations + 1> owners;
        std::array<Replies, Wire::maxPending + 1> pending;
        std::array<Async::RequestId, Wire::maxPending> ids;
        for (qsizetype i = 0; i < Wire::maxPending; ++i)
            ids[i] = f.request(owners[i], ExtensionCatalogue::Search{u"hold-limit-%1"_s.arg(i), {}}, pending[i]);
        f.request(owners[Wire::maxPending], ExtensionCatalogue::Search{u"hold-overflow"_s, {}}, pending.back());
        QVERIFY(pending.back().ready());
        QCOMPARE(pending.back().error(), u"extension_busy"_s);
        QTRY_VERIFY(f.checks().contains(u"held:hold-limit-7"_s));
        timer.restart();
        for (auto request : ids) f.host().cancel(request);
        for (qsizetype i = 0; i < Wire::maxPending; ++i) {
            QVERIFY(pending[i].ready());
            QCOMPARE(pending[i].values.first().status, Async::Status::Canceled);
        }
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-limit-7"_s));
        qInfo() << "Catalogue canceled requests / cleanup ns:" << Wire::maxPending << timer.nsecsElapsed();

        for (qsizetype i = 0; i < Wire::maxNavigations; ++i) {
            Replies result;
            f.request(owners[i], Browse{u"library"_s, {}}, result);
            QVERIFY(result.ready() && result.page());
        }
        Replies busy, recovered;
        f.request(owners.back(), Browse{u"library"_s, {}}, busy);
        QVERIFY(busy.ready());
        QCOMPARE(busy.error(), u"extension_busy"_s);
        f.host().closeCatalogue(owners[0]);
        f.request(owners.back(), Browse{u"library"_s, {}}, recovered);
        QVERIFY(recovered.ready() && recovered.page());
        QCOMPARE(f.status().outboxBacklog, 0);
    }

    // The runtime delivers verified pixels after the helper removes the staged file.
    // Identical refs for two helpers or accounts still have independent authority.
    void artworkSnapshotsAndScope()
    {
        Fixture f;
        QVERIFY(f.start(true, true));
        QVERIFY(f.connectHelper(true, true));
        const auto other = id + u".other"_s;
        QVERIFY(f.connectHelper(true, true, other));
        QObject owner, otherOwner, stranger;
        const auto png = descriptor(f, owner, u"cover"_s);
        const auto otherPng = descriptor(f, otherOwner, u"cover"_s, other);
        QVERIFY(png && otherPng);
        QCOMPARE(png->second.ref, otherPng->second.ref);
        const auto appCache = f.root.filePath(u"cache/artwork.sqlite"_s);
        QVERIFY(!QFileInfo::exists(appCache));
        QVERIFY(f.stagedArtworkAbsent() && f.stagedArtworkAbsent(other));
        ArtworkReplies wrongOwner, wrongHelper, fabricated;
        f.host().requestArtwork(stranger, png->first, png->second, wrongOwner.receive());
        f.host().requestArtwork(otherOwner, otherPng->first, png->second, wrongHelper.receive());
        auto changed = png->second;
        changed.width = 1;
        f.host().requestArtwork(owner, png->first, changed, fabricated.receive());
        for (auto *reply : {&wrongOwner, &wrongHelper, &fabricated}) {
            QVERIFY(reply->ready());
            QCOMPARE(reply->error(), u"stale_navigation"_s);
        }
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 0);
        ArtworkReplies a, b;
        QElapsedTimer wall;
        wall.start();
        f.runtime.client().post([&](AppCore &core) {
            core.extensionHost()->requestArtwork(owner, png->first, png->second, a.receive());
            core.extensionHost()->requestArtwork(otherOwner, otherPng->first, otherPng->second, b.receive());
        });
        QVERIFY2(a.ready() && a.result(), qPrintable(a.error()));
        auto pngNs = wall.nsecsElapsed();
        QVERIFY2(b.ready() && b.result(), qPrintable(b.error()));
        QTRY_VERIFY(f.stagedArtworkAbsent() && f.stagedArtworkAbsent(other));
        QCOMPARE(a.result()->session, png->first);
        QCOMPARE(a.result()->artwork, png->second.handle);
        const auto &image = a.result()->image;
        QCOMPARE(image.mime, u"image/png"_s);
        QCOMPARE(image.width, *png->second.width);
        QCOMPARE(image.height, *png->second.height);
        QVERIFY(image.sha256 == *png->second.sha256);
        QVERIFY(image.sha256 == QCryptographicHash::hash(image.encoded, QCryptographicHash::Sha256));
        QCOMPARE(image.rgba.size(), image.width * image.height * 4);
        QVERIFY(colorNear(image.rgba, QColor(18, 52, 86), 0));
        QVERIFY(colorNear(b.result()->image.rgba, QColor(228, 17, 42), 0));
        QTRY_COMPARE(f.checks().count(u"consumed:cover"_s), 1);

        const auto helperCache = f.root.filePath(u"cache/extensions/"_s + id);
        QVERIFY(QDir().rename(helperCache, helperCache + u".offline"_s));
        ArtworkReplies noRoot;
        f.host().requestArtwork(owner, png->first, png->second, noRoot.receive());
        QVERIFY(noRoot.ready());
        QCOMPARE(noRoot.error(), u"resource_cache_unavailable"_s);
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 1);
        QVERIFY(QDir().rename(helperCache + u".offline"_s, helperCache));

        QVERIFY(QDir().mkdir(appCache));
        const auto jpeg = descriptor(f, owner, u"jpeg"_s);
        QVERIFY(jpeg);
        ArtworkReplies jpg, stale;
        f.host().requestArtwork(owner, png->first, png->second, stale.receive());
        QVERIFY(stale.ready());
        QCOMPARE(stale.error(), u"stale_navigation"_s);
        wall.restart();
        f.host().requestArtwork(owner, jpeg->first, jpeg->second, jpg.receive());
        QVERIFY2(jpg.ready() && jpg.result(), qPrintable(jpg.error()));
        const auto jpegNs = wall.nsecsElapsed();
        QTRY_VERIFY(f.stagedArtworkAbsent());
        QVERIFY(QFileInfo(appCache).isDir());
        QTRY_COMPARE(f.checks().count(u"consumed:jpeg"_s), 1);
        const auto &jpegImage = jpg.result()->image;
        QCOMPARE(jpegImage.mime, u"image/jpeg"_s);
        QCOMPARE(jpegImage.width, 512);
        QCOMPARE(jpegImage.height, 512);
        QVERIFY(jpegImage.sha256 == *jpeg->second.sha256);
        QVERIFY(jpegImage.sha256 == QCryptographicHash::hash(jpegImage.encoded, QCryptographicHash::Sha256));
        QVERIFY(colorNear(jpegImage.rgba, QColor(214, 38, 63), 3));
        // Verify libjpeg DCT downscaling (1/8, 1/4, 1/2) produces exact renditions while preserving descriptor checks.
        {
            QFile specimen(f.root.filePath(u"specimen.jpg"_s));
            QVERIFY(specimen.open(QIODevice::WriteOnly));
            QCOMPARE(specimen.write(jpegImage.encoded), jpegImage.encoded.size());
            specimen.close();
            const ExtensionArtwork::Permit permit;
            const auto root = ExtensionArtwork::pinRoot(f.root.path(), permit);
            QVERIFY(root);
            QVERIFY(ExtensionArtwork::rootMatchesPath(*root, f.root.path()));
            for (const auto size : {ExtensionArtwork::Size::Row, ExtensionArtwork::Size::Header, ExtensionArtwork::Size::Detail}) {
                const auto scaled = ExtensionArtwork::verify(*root,
                    {u"specimen.jpg"_s, jpegImage.mime, jpegImage.sha256, jpegImage.encoded.size()},
                    jpeg->second, permit, size);
                QVERIFY2(scaled.error.isEmpty(), qPrintable(scaled.error));
                const int side = static_cast<int>(size);
                QCOMPARE(scaled.image.rendition.size(), side * side * 4);
                QVERIFY(colorNear(scaled.image.rendition, QColor(214, 38, 63), 5));
            }
            specimen.remove();
        }
        qInfo() << "PNG and JPEG encoded bytes / native round trip ns:"
                << image.encoded.size() << pngNs << jpegImage.encoded.size() << jpegNs;

        Replies switching;
        f.request(owner, ExtensionCatalogue::Search{u"switch"_s, {}}, switching);
        QVERIFY(switching.ready());
        QTRY_VERIFY(f.ready(id, ExtensionArtwork::capability) && f.connection() != png->first.connection);
        const auto newPng = descriptor(f, owner, u"cover"_s);
        QVERIFY(newPng);
        ArtworkReplies oldAccount, newAccount;
        f.host().requestArtwork(owner, png->first, png->second, oldAccount.receive());
        f.host().requestArtwork(owner, newPng->first, newPng->second, newAccount.receive());
        QVERIFY(oldAccount.ready());
        QCOMPARE(oldAccount.error(), u"stale_connection"_s);
        QVERIFY2(newAccount.ready() && newAccount.result(), qPrintable(newAccount.error()));
        QVERIFY(colorNear(newAccount.result()->image.rgba, QColor(228, 17, 42), 0));
        QTRY_COMPARE(f.checks().count(u"consumed:cover"_s), 2);
        QVERIFY(!f.checks().contains(u"reused-ticket"_s));
        QVERIFY(!f.checks().contains(u"bad-consume"_s));
        QVERIFY(f.cleanDiagnostics());
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
    }

    // A malformed or inconsistent fetch never delivers a partial image or consumes a ticket.
    void artworkFailures()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper(true, true));
        QObject owner;
        const std::pair<QString, QString> cases[] = {
            {u"refused"_s, u"resource_unavailable"_s}, {u"wrong-scope"_s, u"stale_connection"_s},
            {u"ticket"_s, u"invalid_resource_reply"_s}, {u"uppercase"_s, u"invalid_resource_reply"_s},
            {u"parent"_s, u"invalid_resource_path"_s}, {u"absolute"_s, u"invalid_resource_path"_s},
            {u"symlink"_s, u"invalid_resource_source"_s}, {u"directory-link"_s, u"invalid_resource_source"_s},
            {u"hardlink"_s, u"invalid_resource_source"_s}, {u"fifo"_s, u"invalid_resource_source"_s},
            {u"missing"_s, u"invalid_resource_source"_s}, {u"size"_s, u"resource_size_mismatch"_s},
            {u"digest"_s, u"resource_digest_mismatch"_s}, {u"expected-digest"_s, u"descriptor_mismatch"_s},
            {u"expected-dimensions"_s, u"descriptor_mismatch"_s}, {u"mime"_s, u"resource_mime_mismatch"_s},
            {u"format"_s, u"unsupported_image"_s}, {u"truncated"_s, u"invalid_image"_s},
            {u"discontinuous"_s, u"invalid_image"_s},
            {u"truncated-jpeg"_s, u"invalid_image"_s}, {u"zero"_s, u"invalid_image"_s},
            {u"progressive"_s, u"unsupported_image"_s}, {u"animated"_s, u"unsupported_image"_s},
            {u"encoded-over"_s, u"encoded_limit"_s}, {u"actual-over"_s, u"encoded_limit"_s},
            {u"pixels-over"_s, u"image_limit"_s}, {u"dimension-over"_s, u"image_limit"_s},
            {u"replace-root"_s, u"invalid_resource_source"_s},
        };
        for (const auto &[ref, code] : cases) {
            if (ref == u"replace-root"_s) QTRY_VERIFY(f.stagedArtworkAbsent());
            const auto item = descriptor(f, owner, ref);
            QVERIFY2(item, qPrintable(ref));
            ArtworkReplies reply;
            f.host().requestArtwork(owner, item->first, item->second, reply.receive());
            QVERIFY2(reply.ready(), qPrintable(ref));
            const auto outcome = reply.result() ? u"delivered image"_s : reply.error();
            QVERIFY2(outcome == code, qPrintable(ref + u": "_s + outcome));
            QVERIFY(!reply.values.first().value.has_value());
        }
        QVERIFY(std::ranges::none_of(f.checks(), [](const auto &line) { return line.startsWith(u"consumed:"_s); }));
        QTRY_VERIFY(f.stagedArtworkAbsent());
        QVERIFY(f.cleanDiagnostics());
    }

    // Backpressure counts both wire and completed work awaiting consumption.
    // Cancel and navigation disposal retire late replies, with no second completion.
    void artworkCancellationAndCapacity()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper());
        auto owner = std::make_unique<QObject>();
        const auto unapproved = descriptor(f, *owner, u"cover"_s);
        QVERIFY(unapproved && unapproved->second.handle.isNull());
        ArtworkReplies denied;
        f.host().requestArtwork(*owner, unapproved->first, unapproved->second, denied.receive());
        QVERIFY(denied.ready());
        QCOMPARE(denied.error(), u"capability_denied"_s);
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 0);
        QVERIFY(f.connectHelper(true, true));
        const auto paused = descriptor(f, *owner, u"resource-signed-out"_s);
        QVERIFY(paused);
        ArtworkReplies signedOut;
        f.host().requestArtwork(*owner, paused->first, paused->second, signedOut.receive());
        QVERIFY(signedOut.ready());
        QCOMPARE(signedOut.error(), u"needs_sign_in"_s);
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 0);
        QVERIFY(descriptor(f, *owner, u"resource-ready"_s));

        QObject two, three;
        const auto active = descriptor(f, two, u"hold-signout"_s);
        QVERIFY(active);
        ArtworkReplies signout;
        f.host().requestArtwork(two, active->first, active->second, signout.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-signout"_s));
        QVERIFY(descriptor(f, three, u"resource-signed-out"_s));
        QVERIFY(signout.ready());
        QCOMPARE(signout.error(), u"needs_sign_in"_s);
        QTRY_VERIFY(f.checks().contains(u"cancel-art:hold-signout"_s));
        QVERIFY(descriptor(f, three, u"resource-ready"_s));

        const auto delayed = descriptor(f, *owner, u"hold-fetch"_s);
        const auto delayedTwo = descriptor(f, two, u"hold-fetch-two"_s);
        const auto good = descriptor(f, three, u"cover"_s);
        QVERIFY(delayed && delayedTwo && good);
        ArtworkReplies silentOwner, waiting, busy, recovered;
        f.host().requestArtwork(*owner, delayed->first, delayed->second, silentOwner.receive());
        const auto pending = f.host().requestArtwork(two, delayedTwo->first, delayedTwo->second, waiting.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-fetch"_s));
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-fetch-two"_s));
        // Fill remaining slots up to ExtensionArtwork::maxPending before checking resource_busy.
        std::vector<std::unique_ptr<QObject>> extraOwners;
        std::vector<ArtworkReplies> extraReplies(static_cast<std::size_t>(std::max(0, ExtensionArtwork::maxPending - 2)));
        for (int slot = 2; slot < ExtensionArtwork::maxPending; ++slot) {
            auto extraOwner = std::make_unique<QObject>();
            const QString refName = u"hold-fetch-extra-%1"_s.arg(slot);
            const auto desc = descriptor(f, *extraOwner, refName);
            QVERIFY(desc);
            f.host().requestArtwork(*extraOwner, desc->first, desc->second,
                                    extraReplies[static_cast<std::size_t>(slot - 2)].receive());
            QTRY_VERIFY(f.checks().contains(u"fetch:"_s + refName));
            extraOwners.push_back(std::move(extraOwner));
        }
        f.host().requestArtwork(three, good->first, good->second, busy.receive());
        QVERIFY(busy.ready());
        QCOMPARE(busy.error(), u"resource_busy"_s);
        QElapsedTimer cancellation;
        cancellation.start();
        owner.reset();
        f.host().cancel(pending);
        extraOwners.clear();
        QVERIFY(waiting.ready());
        QCOMPARE(waiting.values.first().status, Async::Status::Canceled);
        const auto cancelNs = cancellation.nsecsElapsed();
        QTRY_VERIFY(f.checks().contains(u"cancel-art:hold-fetch"_s) && f.checks().contains(u"cancel-art:hold-fetch-two"_s));
        QCOMPARE(silentOwner.values.size(), 0);
        QTRY_VERIFY(f.stagedArtworkAbsent());
        f.host().requestArtwork(three, good->first, good->second, recovered.receive());
        QVERIFY2(recovered.ready() && recovered.result(), qPrintable(recovered.error()));
        QCOMPARE(waiting.values.size(), 1);
        QCOMPARE(f.checks().count(u"consumed:hold-fetch"_s), 0);
        QCOMPARE(f.checks().count(u"consumed:hold-fetch-two"_s), 0);
        qInfo() << "Artwork retained slots / cancellation to native completion ns:"
                << ExtensionArtwork::maxPending << cancelNs;

        // Fire-and-forget resource.consumed completes immediately after verify() and frees the slot
        // without blocking on consumption replies.
        const auto badAck = descriptor(f, two, u"wrong-consume"_s);
        QVERIFY(badAck);
        ArtworkReplies badConsumption;
        f.host().requestArtwork(two, badAck->first, badAck->second, badConsumption.receive());
        QVERIFY2(badConsumption.ready() && badConsumption.result(), qPrintable(badConsumption.error()));
        QTRY_COMPARE(f.checks().count(u"consumed:wrong-consume"_s), 1);
        QTRY_VERIFY(f.stagedArtworkAbsent());

        const auto retained = descriptor(f, two, u"hold-consume"_s);
        QVERIFY(retained);
        ArtworkReplies fireAndForget;
        f.host().requestArtwork(two, retained->first, retained->second, fireAndForget.receive());
        QVERIFY2(fireAndForget.ready() && fireAndForget.result(), qPrintable(fireAndForget.error()));
        QTRY_COMPARE(f.checks().count(u"consumed:hold-consume"_s), 1);

        const auto oldBinding = descriptor(f, two, u"hold-retire"_s);
        QVERIFY(oldBinding);
        ArtworkReplies retired;
        f.host().requestArtwork(two, oldBinding->first, oldBinding->second, retired.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-retire"_s));
        Replies switchAccount;
        f.request(three, ExtensionCatalogue::Search{u"switch"_s, {}}, switchAccount);
        QVERIFY(retired.ready());
        QCOMPARE(retired.error(), u"stale_connection"_s);
        QTRY_VERIFY(f.ready(id, ExtensionArtwork::capability) && f.connection() != oldBinding->first.connection);

        const auto expiring = descriptor(f, two, u"hold-expiry"_s);
        QVERIFY(expiring);
        ArtworkReplies expired;
        f.host().requestArtwork(two, expiring->first, expiring->second, expired.receive());
        QVERIFY(expired.ready(9500));
        QCOMPARE(expired.error(), u"timeout"_s);
        QTRY_VERIFY(f.checks().contains(u"cancel-art:hold-expiry"_s));

        const auto crashing = descriptor(f, two, u"hold-crash"_s);
        QVERIFY(crashing);
        ArtworkReplies lost;
        f.host().requestArtwork(two, crashing->first, crashing->second, lost.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-crash"_s));
        Replies crash;
        f.request(three, ExtensionCatalogue::Search{u"die"_s, {}}, crash);
        QVERIFY(lost.ready());
        QCOMPARE(lost.error(), u"extension_unavailable"_s);
        QVERIFY(crash.ready());
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(f.connectHelper(true, true));
        const auto afterRestart = descriptor(f, two, u"cover"_s);
        QVERIFY(afterRestart && afterRestart->first.processGeneration != crashing->first.processGeneration);
        QVERIFY(afterRestart->first.fingerprint == crashing->first.fingerprint);
        ArtworkReplies oldProcess;
        f.host().requestArtwork(two, crashing->first, crashing->second, oldProcess.receive());
        QVERIFY(oldProcess.ready());
        QVERIFY(oldProcess.error() == u"stale_connection"_s || oldProcess.error() == u"stale_navigation"_s);

        const auto toDisable = descriptor(f, two, u"hold-disable"_s);
        QVERIFY(toDisable);
        ArtworkReplies revoked;
        f.host().requestArtwork(two, toDisable->first, toDisable->second, revoked.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-disable"_s));
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(revoked.ready());
        QCOMPARE(revoked.error(), u"capability_denied"_s);
        QCOMPARE(retired.values.size(), 1);
        QCOMPARE(expired.values.size(), 1);
        QVERIFY(f.cleanDiagnostics());
    }

    // Exact encoded, decoded and dimension limits each accept their boundary.
    void artworkImageBoundaries()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper(true, true));
        QObject owner;
        const auto measure = [&](const QString &ref, qsizetype pixels, qsizetype encoded = 0) {
            const auto item = descriptor(f, owner, ref);
            QVERIFY(item);
            ArtworkReplies reply;
            QElapsedTimer wall;
            wall.start();
            f.host().requestArtwork(owner, item->first, item->second, reply.receive());
            QVERIFY2(reply.ready() && reply.result(), qPrintable(reply.error()));
            const auto nativeNs = wall.nsecsElapsed();
            QTRY_VERIFY(f.stagedArtworkAbsent());
            const auto &image = reply.result()->image;
            QCOMPARE(image.rgba.size(), pixels);
            if (encoded) QCOMPARE(image.encoded.size(), encoded);
            QVERIFY(colorNear(QByteArrayView(image.rgba).last(4), QColor(18, 52, 86), 0));
            QTRY_COMPARE(f.checks().count(u"consumed:"_s + ref), 1);
            struct rusage usage{};
            QVERIFY(::getrusage(RUSAGE_SELF, &usage) == 0);
            const auto nativePeak = usage.ru_maxrss;
            // Measure the same checked projection independently of JSONL, helper work and dispatch.
            QFile specimen(f.root.filePath(u"specimen.png"_s));
            QVERIFY(specimen.open(QIODevice::WriteOnly));
            QCOMPARE(specimen.write(image.encoded), image.encoded.size());
            specimen.close();
            const ExtensionArtwork::Permit permit;
            const auto root = ExtensionArtwork::pinRoot(f.root.path(), permit);
            QVERIFY(root);
            wall.restart();
            const auto worker = ExtensionArtwork::verify(*root,
                {u"specimen.png"_s, image.mime, image.sha256, image.encoded.size()}, item->second, permit);
            const auto projectionNs = wall.nsecsElapsed();
            QVERIFY(worker.error.isEmpty());
            QVERIFY(worker.image.rgba == image.rgba);
            QVERIFY(::getrusage(RUSAGE_SELF, &usage) == 0);
            qInfo() << "Artwork boundary encoded / decoded bytes; native / checked projection ns:"
                    << image.encoded.size() << pixels << nativeNs << projectionNs
                    << "host peak KiB before / after second projection:" << nativePeak << usage.ru_maxrss;
        };
        measure(u"encoded-at"_s, 320 * 200 * 4, ExtensionArtwork::maxEncoded);
        measure(u"pixels-at"_s, ExtensionArtwork::maxPixelsBytes);
        measure(u"dimension-at"_s, ExtensionArtwork::maxDimension * 4);
        const auto bounded = descriptor(f, owner, u"ref-at"_s);
        QVERIFY(bounded && bounded->second.ref.toUtf8().size() == 512);
        ArtworkReplies exactRef;
        f.host().requestArtwork(owner, bounded->first, bounded->second, exactRef.receive());
        QVERIFY2(exactRef.ready() && exactRef.result(), qPrintable(exactRef.error()));
        Replies overRef;
        f.request(owner, ExtensionCatalogue::Search{u"art-ref-over"_s, {}}, overRef);
        QVERIFY(overRef.ready());
        QCOMPARE(overRef.error(), u"invalid_catalogue_reply"_s);
    }

    void detailChunkPaginationWire()
    {
        const Reference plRef{u"ytm"_s, u"playlist"_s, u"PL_TEST_123"_s};
        const Detail query{plRef, SubjectKind::Playlist, {}, 50};
        const ExtensionConnectionRef conn{u"0123456789abcdef0123456789abcdef"_s, 1};
        const auto encoded = Wire::encode(query, conn);
        QVERIFY(encoded.has_value());
        QCOMPARE(encoded->method, u"catalogue.detail"_s);
        QCOMPARE(encoded->params.value(u"limit"_s).toInt(), 50);

        const QJsonObject trackRow{
            {u"ref"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"vid1"_s}}},
            {u"subject_kind"_s, u"recording"_s},
            {u"listing"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"vid1"_s}, {u"playable"_s, true}}},
            {u"fields"_s, QJsonObject{{u"title"_s, u"Track One"_s}, {u"duration_ms"_s, 185000}}}
        };
        const QJsonObject plItem{
            {u"ref"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"playlist"_s}, {u"key"_s, u"PL_TEST_123"_s}}},
            {u"subject_kind"_s, u"playlist"_s},
            {u"fields"_s, QJsonObject{{u"title"_s, u"Big Playlist"_s}}}
        };
        const QJsonObject response{
            {u"item"_s, plItem},
            {u"items"_s, QJsonArray{trackRow}},
            {u"next"_s, u"offset:50"_s},
            {u"total_count"_s, 166}
        };
        const auto decoded = Wire::decode(response, query);
        QVERIFY(decoded.has_value());
        QCOMPARE(decoded->detailItems.size(), 1);
        QCOMPARE(decoded->next, u"offset:50"_s);
        QVERIFY(decoded->detailTotalCount.has_value());
        QCOMPARE(*decoded->detailTotalCount, 166);
    }

    void cataloguePaginationEvidenceAndLimits()
    {
        const auto query = ExtensionCatalogue::Search{u"pages"_s, {}};
        QJsonObject row{
            {u"ref"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"same"_s}}},
            {u"subject_kind"_s, u"recording"_s}, {u"fields"_s, QJsonObject{{u"title"_s, u"Song"_s}}}
        };
        QJsonObject response{{u"items"_s, QJsonArray{row, row}}, {u"next"_s, u"a"_s}};
        auto first = Wire::decode(response, query);
        QVERIFY(first);
        QCOMPARE(first->collectionKind, u"unknown"_s);
        Wire::Pagination pages;
        QVERIFY(pages.accept(*first).isEmpty());
        QCOMPARE(pages.rows, 2);
        QVERIFY(!pages.total);
        response.insert(u"is_dynamic"_s, true);
        response.insert(u"collection_kind"_s, u"finite"_s);
        auto generated = Wire::decode(response, query);
        QVERIFY(generated);
        QCOMPARE(generated->collectionKind, u"generated"_s);
        response.remove(u"is_dynamic"_s);
        response.insert(u"next"_s, u"b"_s);
        response.insert(u"ordering"_s, u"newest-first"_s);
        response.insert(u"total_count"_s, 2);
        row.insert(u"occurrence_key"_s, u"occ"_s);
        row.insert(u"added_at_ms"_s, 1700000000123LL);
        response.insert(u"items"_s, QJsonArray{row});
        auto second = Wire::decode(response, query);
        QVERIFY(second && pages.accept(*second).isEmpty());
        QCOMPARE(pages.rows, 3);
        QVERIFY(!pages.total);
        const auto selected = DirectActionItem::fromItem(std::get<Page>(second->content).items.first(), 2);
        QCOMPARE(selected.occurrenceKey, u"occ"_s);
        QCOMPARE(selected.addedAtMs, std::optional<qint64>(1700000000123LL));
        second->next = u"a"_s;
        QCOMPARE(pages.accept(*second), u"stale_cursor"_s);
        second->next = u"c"_s;
        second->ordering = u"manual"_s;
        QCOMPARE(pages.accept(*second), u"stale_cursor"_s);
        second->ordering.clear();
        QVERIFY(pages.accept(*second).isEmpty());
        QCOMPARE(second->ordering, u"newest-first"_s);
        QVERIFY(std::get<Page>(second->content).items.isEmpty());
        QCOMPARE(pages.rows, 3);
        pages.rows = Wire::Pagination::maxRows - 1;
        first->next = u"overflow"_s;
        QCOMPARE(pages.accept(*first), u"catalogue_limit"_s);
        QCOMPARE(pages.rows, Wire::Pagination::maxRows - 1);
        QVERIFY(!pages.cursors.contains(first->next));
        for (auto bad : QJsonArray{0, -1, 3.5, u"today"_s}) {
            row.insert(u"added_at_ms"_s, bad);
            response.insert(u"items"_s, QJsonArray{row});
            QVERIFY(!Wire::decode(response, query));
        }
    }

    void catalogueAppendPreservesArtwork()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper(true, true));
        auto &host = f.host();
        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), id, u"library"_s);
        QVERIFY(route.ready());
        host.queryCatalogueRoute(route.route, route.next(), ExtensionCatalogue::Search{u"art-paged-cover"_s, {}});
        QVERIFY(route.ready());
        const auto first = route.page().items.first();
        const auto cursor = route.page().next;
        QVERIFY(first.artwork && !first.artwork->handle.isNull() && !cursor.isNull());
        ActionSelection selection{route.route, route.serial, false, route.reply->value->session, 1, first.source.ref, 0};
        QVERIFY(host.checkedCatalogueAction(selection));
        host.queryCatalogueRoute(route.route, route.next(), ExtensionCatalogue::Search{u"art-paged-cover"_s, cursor});
        QVERIFY(route.ready() && route.page().next.isNull());
        QVERIFY(!host.checkedCatalogueAction(selection));
        selection.serial = route.serial;
        QVERIFY(host.checkedCatalogueAction(selection));
        QCOMPARE(route.reply->value->presentation.components.size(), 1);
        selection.index = route.reply->value->presentation.components.first().actionIndex;
        QVERIFY(!host.checkedCatalogueAction(selection));
        selection.subject = route.page().items.first().source.ref;
        const auto appended = host.checkedCatalogueAction(selection);
        QVERIFY(appended);
        QCOMPARE(appended->component.actionRow, 1);
        std::optional<ExtensionArtwork::RouteImage> image;
        connect(&host, &ExtensionHost::catalogueArtworkUpdated, &route.receiver,
            [&](ExtensionArtwork::RouteImage pixels) { if (pixels.token == 1) image = std::move(pixels); });
        host.requestCatalogueArtwork({route.route, first.artwork->handle, route.serial, 1, false,
                                      ExtensionArtwork::Size::Row, {}});
        QTRY_VERIFY(image);
        QCOMPARE(image->rgba.size(), 32 * 32 * 4);
    }

    void artistMultiShelfDetailWire()
    {
        const Reference artistRef{u"ytm"_s, u"artist"_s, u"UC_ARTIST_1"_s};
        const Detail query{artistRef, SubjectKind::Artist, {}, 200};
        const ExtensionConnectionRef conn{u"0123456789abcdef0123456789abcdef"_s, 1};
        const auto encoded = Wire::encode(query, conn);
        QVERIFY(encoded.has_value());
        QCOMPARE(encoded->params.value(u"limit"_s).toInt(), 200);

        const QJsonObject artistItem{
            {u"ref"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"artist"_s}, {u"key"_s, u"UC_ARTIST_1"_s}}},
            {u"subject_kind"_s, u"artist"_s},
            {u"fields"_s, QJsonObject{{u"name"_s, u"Synth Artist"_s}}}
        };
        const QJsonObject songRow{
            {u"ref"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"vid_s1"_s}}},
            {u"subject_kind"_s, u"recording"_s},
            {u"listing"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"vid_s1"_s}, {u"playable"_s, true}}},
            {u"fields"_s, QJsonObject{{u"title"_s, u"Hit Song"_s}, {u"duration_ms"_s, 210000}}}
        };
        const QJsonObject albumRow{
            {u"ref"_s, QJsonObject{{u"service"_s, u"ytm"_s}, {u"item"_s, u"album"_s}, {u"key"_s, u"MPRE_ALB1"_s}}},
            {u"subject_kind"_s, u"release"_s},
            {u"fields"_s, QJsonObject{{u"title"_s, u"Neon LP"_s}, {u"released"_s, u"2025"_s}}}
        };
        const QJsonObject presentation{
            {u"pm_version"_s, 1},
            {u"components"_s, QJsonArray{
                QJsonObject{{u"type"_s, u"header"_s}, {u"title"_s, u"Synth Artist"_s}, {u"subtitle"_s, u"1.8M subscribers"_s}},
                QJsonObject{{u"type"_s, u"heading"_s}, {u"text"_s, u"Songs"_s}},
                QJsonObject{{u"type"_s, u"list"_s}, {u"rows"_s, QJsonArray{0}}},
                QJsonObject{{u"type"_s, u"heading"_s}, {u"text"_s, u"Albums"_s}},
                QJsonObject{{u"type"_s, u"grid"_s}, {u"rows"_s, QJsonArray{1}}}
            }}
        };
        const QJsonObject response{
            {u"item"_s, artistItem},
            {u"items"_s, QJsonArray{songRow, albumRow}},
            {u"presentation"_s, presentation}
        };
        const auto decoded = Wire::decode(response, query);
        QVERIFY(decoded.has_value());
        QCOMPARE(decoded->presentation.mode, Presentation::Mode::Layout);
        QCOMPARE(decoded->detailItems.size(), 2);
        QCOMPARE(decoded->presentation.components.size(), 5);
        QCOMPARE(decoded->presentation.components.at(2).kind, Component::Kind::List);
        QCOMPARE(decoded->presentation.components.at(4).kind, Component::Kind::Grid);

        // Out-of-range detail list row must still safely fall back.
        QJsonObject badPres = presentation;
        badPres.insert(u"components"_s, QJsonArray{
            QJsonObject{{u"type"_s, u"list"_s}, {u"rows"_s, QJsonArray{99}}}
        });
        QJsonObject badResp = response;
        badResp.insert(u"presentation"_s, badPres);
        const auto badDecoded = Wire::decode(badResp, query);
        QVERIFY(badDecoded.has_value());
        QCOMPARE(badDecoded->presentation.mode, Presentation::Mode::Fallback);
    }

    void pageTotalCountIgnoresInvalidValues()
    {
        const QJsonArray items{QJsonObject{
            {u"ref"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"rec-1"_s}}},
            {u"subject_kind"_s, u"recording"_s},
            {u"listing"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"rec-1"_s}, {u"playable"_s, true}}},
            {u"fields"_s, QJsonObject{{u"title"_s, u"Track 1"_s}, {u"duration_ms"_s, 180000}}},
        }};
        const std::array<Query, 2> queries{Browse{u"liked"_s, {}}, ExtensionCatalogue::Search{u"synth"_s, {}}};

        for (const auto &query : queries) {
            const auto decodeWith = [&](const std::optional<QJsonValue> &totalCount) {
                QJsonObject resp{{u"items"_s, items}, {u"next"_s, QJsonValue::Null}};
                if (totalCount) resp.insert(u"total_count"_s, *totalCount);
                return Wire::decode(resp, query);
            };

            // Valid bounds (0, mid-range, 1000000).
            for (const int valid : {0, 8, 1000000}) {
                const auto decoded = decodeWith(QJsonValue(valid));
                QVERIFY(decoded.has_value());
                const auto *page = std::get_if<Page>(&decoded->content);
                QVERIFY(page != nullptr);
                QCOMPARE(page->items.size(), 1);
                QCOMPARE(page->totalCount, std::optional<int>(valid));
            }

            // Omitted and null leave totalCount empty.
            for (const std::optional<QJsonValue> &absent : {std::optional<QJsonValue>{}, std::optional<QJsonValue>{QJsonValue::Null}}) {
                const auto decoded = decodeWith(absent);
                QVERIFY(decoded.has_value());
                const auto *page = std::get_if<Page>(&decoded->content);
                QVERIFY(page != nullptr);
                QCOMPARE(page->items.size(), 1);
                QVERIFY(!page->totalCount.has_value());
            }

            // Fractional, negative, out-of-range, and wrong-type values are ignored without rejecting the page.
            const std::array<QJsonValue, 7> invalidValues{
                QJsonValue(8.5),
                QJsonValue(-1),
                QJsonValue(1000001),
                QJsonValue(1e20),
                QJsonValue(u"8"_s),
                QJsonValue(true),
                QJsonValue(QJsonArray{}),
            };
            for (const auto &bad : invalidValues) {
                const auto decoded = decodeWith(bad);
                QVERIFY(decoded.has_value());
                const auto *page = std::get_if<Page>(&decoded->content);
                QVERIFY(page != nullptr);
                QCOMPARE(page->items.size(), 1);
                QVERIFY(!page->totalCount.has_value());
            }
        }
    }

    void likedSongsFiniteCollectionAndTotalCount()
    {
        // 1. Wire decode: catalogue.page accepts optional total_count on Browse pages.
        const ExtensionConnectionRef wireConn{u"0123456789abcdef0123456789abcdef"_s, 1};
        const Browse browseQuery{u"liked"_s, {}};
        QJsonArray page1JsonItems;
        for (int i = 1; i <= 5; ++i) {
            page1JsonItems.append(QJsonObject{
                {u"ref"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"lik-%1"_s.arg(i)}}},
                {u"subject_kind"_s, u"recording"_s},
                {u"listing"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"lik-%1"_s.arg(i)}, {u"playable"_s, true}}},
                {u"fields"_s, QJsonObject{{u"title"_s, u"Liked %1"_s.arg(i)}, {u"duration_ms"_s, 180000}}},
            });
        }
        const QJsonObject wireResp{
            {u"items"_s, page1JsonItems},
            {u"next"_s, u"liked-offset:5"_s},
            {u"total_count"_s, 8},
        };
        const auto wireDecoded = Wire::decode(wireResp, browseQuery);
        QVERIFY(wireDecoded.has_value());
        const auto *decodedPage = std::get_if<Page>(&wireDecoded->content);
        QVERIFY(decodedPage != nullptr);
        QCOMPARE(decodedPage->items.size(), 5);
        QVERIFY(decodedPage->totalCount.has_value());
        QCOMPARE(*decodedPage->totalCount, 8);

        // 2. End-to-end offline fixture: Liked Songs shows total count, sets continuationDynamic=false,
        //    pages lazily (not eager), and continues past page 1 with Autoplay OFF.
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.likedfinite"_s;
        const QString scriptPath = stateRoot.filePath(u"liked_finite_fixture.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, sys, wave
from pathlib import Path

state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

empty_fetches_path = state_dir / "empty_cap_fetches.txt"

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

def make_track(key, title, playable=True):
    return {
        "ref": {"service": "example", "item": "recording", "key": key},
        "subject_kind": "recording",
        "listing": {"service": "example", "item": "recording", "key": key, "playable": playable},
        "fields": {"title": title, "duration_ms": 180000},
    }

def make_non_track(key, title):
    return {
        "ref": {"service": "example", "item": "playlist", "key": key},
        "subject_kind": "playlist",
        "fields": {"title": title},
    }

binding = {}
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.likedfinite", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Synthetic"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        req_id = msg["id"]
        method = msg.get("method", "")
        params = msg.get("params") or {}
        if method == "catalogue.page":
            cursor = params.get("cursor")
            if not cursor:
                items = [make_track(f"lik-{i}", f"Liked {i}") for i in range(1, 6)]
                pres = {"pm_version": 1, "components": [
                    {"type": "heading", "text": "Liked Songs"},
                    {"type": "list", "rows": [0, 1, 2, 3, 4]},
                ]}
                emit({"type": "reply", "id": req_id,
                      "result": {**binding, "collection_kind": "finite", "items": items, "next": "liked-empty-1",
                                 "total_count": 8, "presentation": pres}})
            elif cursor == "liked-empty-1":
                items = [make_track("dead-1", "Removed 1", playable=False), make_non_track("pl-skip", "Section")]
                emit({"type": "reply", "id": req_id,
                      "result": {**binding, "collection_kind": "finite", "items": items, "next": "liked-empty-2", "total_count": 8}})
            elif cursor == "liked-empty-2":
                items = [make_track("dead-2", "Removed 2", playable=False)]
                emit({"type": "reply", "id": req_id,
                      "result": {**binding, "collection_kind": "finite", "items": items, "next": "liked-offset:5", "total_count": 8}})
            elif cursor == "liked-offset:5":
                items = [make_track(f"lik-{i}", f"Liked {i}") for i in range(6, 9)]
                emit({"type": "reply", "id": req_id,
                      "result": {**binding, "collection_kind": "finite", "items": items, "next": None, "total_count": 8}})
            else:
                emit({"type": "reply", "id": req_id, "error": {"code": "stale_cursor"}})
        elif method == "catalogue.detail":
            cursor = params.get("cursor")
            ref_key = (params.get("ref") or {}).get("key", "")
            if ref_key == "PL_EMPTY_CAP":
                root = {
                    "ref": {"service": "example", "item": "playlist", "key": "PL_EMPTY_CAP"},
                    "subject_kind": "playlist",
                    "fields": {"title": "Mostly Unavailable"},
                }
                if not cursor:
                    items = [make_track(f"cap-{i}", f"Cap {i}") for i in range(1, 4)]
                    emit({"type": "reply", "id": req_id,
                          "result": {**binding, "item": root, "items": items,
                                     "next": "empty-1", "collection_kind": "finite", "is_dynamic": False}})
                else:
                    idx = int(cursor.split("-")[1])
                    with empty_fetches_path.open("a", encoding="utf-8") as fh:
                        fh.write(f"{idx}\n")
                    items = [make_track(f"unavail-{idx}", f"Unavailable {idx}", playable=False)]
                    next_tok = f"empty-{idx + 1}" if idx < 20 else None
                    emit({"type": "reply", "id": req_id,
                          "result": {**binding, "item": root, "items": items,
                                     "next": next_tok, "collection_kind": "finite", "is_dynamic": False}})
            else:
                root = {
                    "ref": {"service": "example", "item": "playlist", "key": "RD_MIX_1"},
                    "subject_kind": "playlist",
                    "fields": {"title": "Endless Mix"},
                }
                if not cursor:
                    items = [make_track(f"mix-{i}", f"Mix {i}") for i in range(1, 6)]
                    emit({"type": "reply", "id": req_id,
                          "result": {**binding, "item": root, "items": items,
                                     "next": "mix-page-2", "is_dynamic": True}})
                else:
                    items = [make_track(f"mix-{i}", f"Mix {i}") for i in range(6, 9)]
                    emit({"type": "reply", "id": req_id,
                          "result": {**binding, "item": root, "items": items,
                                     "next": None, "is_dynamic": True}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": req_id,
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        else:
            emit({"type": "reply", "id": req_id, "error": {"code": "unknown_method"}})
)PY";
        QFile py(scriptPath);
        QVERIFY(py.open(QIODevice::WriteOnly));
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Liked Finite Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, scriptPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"liked"_s}, {u"label"_s, u"Liked Songs"_s}}}},
        };
        QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly));
        const auto mbytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(mbytes), mbytes.size());
        mf.close();

        const QString oldRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());
        const QScopeGuard restoreEnv([oldRoot] {
            if (oldRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", oldRoot.toUtf8());
        });

        NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(desktop.start(), qPrintable(desktop.startupError()));
        AppCore &core = desktop.core();
        QTRY_VERIFY(core.extensionHost()->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool());
        QVERIFY(core.extensionHost()->setEnabled(extId, true));
        QVERIFY(core.extensionHost()->handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QTRY_VERIFY([&] {
            for (const auto &st : core.extensionHost()->extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == u"catalogue"_s && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }());

        core.setQueueAutoplay(false);
        QVERIFY(!desktop.client()->snapshot().queueAutoplay);

        ExtensionStatus extStatus;
        for (const auto &st : core.extensionHost()->extensions()) {
            if (st.id == extId) { extStatus = st; break; }
        }
        QCOMPARE(extStatus.id, extId);
        QVERIFY(!extStatus.destinations.isEmpty());

        ExtensionCatalogueView view(desktop.client(), nullptr);
        std::optional<DirectActionSelection> capturedSelection;
        QObject::connect(&view, &ExtensionCatalogueView::directActionRequested, &view,
            [&](const DirectActionSelection &sel, const QString &) {
                capturedSelection = sel;
                desktop.client()->post([sel](AppCore &c) {
                    c.submitDirectCatalogueAction(sel, [](QJsonObject) {});
                });
            });
        view.open(extStatus, extStatus.destinations.first());

        // Verify Liked Songs total count shows ("Showing 5 of 8 tracks").
        QTRY_VERIFY([&] {
            for (auto *lbl : view.findChildren<QLabel *>()) {
                if (lbl->text() == u"Showing 5 of 8 tracks"_s) return true;
            }
            return false;
        }());

        auto *trackTable = view.findChild<CatalogueTrackTable *>();
        QVERIFY(trackTable != nullptr);
        emit trackTable->rowActivated(0);

        QTRY_VERIFY(capturedSelection.has_value());
        QVERIFY(!capturedSelection->continuationDynamic);
        QCOMPARE(capturedSelection->continuationDestination, u"liked"_s);

        // Page 1 loads lazily (5 tracks, not eager 8), exposes Load more (not generated), and is playing.
        QTRY_COMPARE(desktop.client()->snapshot().queue.tracks.size(), 5);
        QTRY_COMPARE(desktop.client()->snapshot().state, PlaybackBackend::State::Playing);
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(!core.dynamicQueueIsGenerated());

        // Advance to the last loaded track (index 4) with Autoplay OFF:
        // Liked Songs continuation MUST keep paging past two consecutive empty/unplayable pages
        // until playable tracks Liked 6..8 arrive.
        core.player()->playAt(4);
        QTRY_COMPARE(desktop.client()->snapshot().queue.tracks.size(), 8);
        QVERIFY(!core.dynamicQueueHasMore());

        // Consecutive empty pages on a finite collection MUST stop at the fixed cap (8) and log it.
        QVERIFY(desktop.drain());
        view.openItemDetail(extStatus, SubjectKind::Playlist, u"PL_EMPTY_CAP"_s, u"Mostly Unavailable"_s);
        QTRY_VERIFY([&] {
            for (auto *tbl : view.findChildren<CatalogueTrackTable *>()) {
                if (tbl != trackTable && tbl->rowCount() == 3) return true;
            }
            return false;
        }());
        CatalogueTrackTable *capTable = nullptr;
        for (auto *tbl : view.findChildren<CatalogueTrackTable *>()) {
            if (tbl != trackTable && tbl->rowCount() == 3) { capTable = tbl; break; }
        }
        QVERIFY(capTable != nullptr);
        QTest::ignoreMessage(QtWarningMsg,
            QRegularExpression(u"Stopping finite queue continuation for \"example\\.likedfinite\" after 8 consecutive empty pages"_s));
        QSignalSpy contSpy(&core, &AppCore::dynamicQueueStateChanged);
        capturedSelection.reset();
        emit capTable->rowActivated(2);
        QTRY_VERIFY(capturedSelection.has_value());
        QVERIFY(!capturedSelection->continuationDynamic);
        QTRY_COMPARE(desktop.client()->snapshot().queue.tracks.size(), 3);
        // Keep the cursor for manual retry after the automatic empty-page cap.
        QTRY_VERIFY(contSpy.count() >= 16 && !core.dynamicQueueLoading());
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(desktop.drain());
        QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), 3);
        QFile capLog(stateRoot.filePath(u"state/extensions/"_s + extId + u"/empty_cap_fetches.txt"_s));
        QVERIFY(capLog.open(QIODevice::ReadOnly));
        const auto capLines = QString::fromUtf8(capLog.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QCOMPARE(capLines.size(), 8);

        // Contrast: a dynamic mix (is_dynamic=true) must NOT continue when Autoplay is OFF.
        QVERIFY(desktop.drain());
        view.openItemDetail(extStatus, SubjectKind::Playlist, u"RD_MIX_1"_s, u"Endless Mix"_s);
        QTRY_VERIFY([&] {
            for (auto *tbl : view.findChildren<CatalogueTrackTable *>()) {
                if (tbl != trackTable && tbl->rowCount() == 5) return true;
            }
            return false;
        }());
        CatalogueTrackTable *detailTable = nullptr;
        for (auto *tbl : view.findChildren<CatalogueTrackTable *>()) {
            if (tbl != trackTable && tbl->rowCount() == 5) { detailTable = tbl; break; }
        }
        QVERIFY(detailTable != nullptr);
        capturedSelection.reset();
        emit detailTable->rowActivated(0);
        QTRY_VERIFY(capturedSelection.has_value());
        QVERIFY(capturedSelection->continuationDynamic);
        QTRY_COMPARE(desktop.client()->snapshot().queue.tracks.size(), 5);
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(core.dynamicQueueIsGenerated());

        core.player()->playAt(2);
        QVERIFY(desktop.drain());
        QCOMPARE(desktop.client()->snapshot().queue.tracks.size(), 5);
        QVERIFY(core.dynamicQueueHasMore());
    }

    // Runs slightly over 1 s (~1.1-1.2 s) because it starts an isolated NavigationFixture
    // desktop runtime, opens ExtensionCatalogueView, and drives six route/readiness/stale-context
    // rounds against the offline helper.
    void authExpiredAllowedAndSurfacedLikeNeedsSignIn()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.authexpired"_s;
        const QString scriptPath = stateRoot.filePath(u"auth_expired_fixture.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
gated_log = state_dir / "gated.jsonl"

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

binding = {}
gated = []
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.authexpired", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Synthetic"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        req_id = msg["id"]
        method = msg.get("method", "")
        params = msg.get("params") or {}
        if method == "catalogue.page":
            item = {
                "ref": {"service": "example", "item": "recording", "key": "trk-1"},
                "subject_kind": "recording",
                "listing": {"service": "example", "item": "recording", "key": "trk-1", "playable": True},
                "fields": {"title": "Track One", "duration_ms": 180000},
            }
            pres = {"pm_version": 1, "components": [
                {"type": "list", "rows": [0]},
                {"type": "action", "label": "Run auth-expired",
                 "action": "invoke", "id": "cat-expired", "subject": {"row": 0}},
                {"type": "action", "label": "Run needs-sign-in",
                 "action": "invoke", "id": "cat-signin", "subject": {"row": 0}},
                {"type": "action", "label": "Status then auth-expired",
                 "action": "invoke", "id": "cat-status-expired", "subject": {"row": 0}},
                {"type": "action", "label": "Status gated auth-expired",
                 "action": "invoke", "id": "cat-status-gated-expired", "subject": {"row": 0}},
                {"type": "action", "label": "Gated auth-expired",
                 "action": "invoke", "id": "cat-gated-expired", "subject": {"row": 0}},
            ]}
            emit({"type": "reply", "id": req_id,
                  "result": {**binding, "items": [item], "next": None, "presentation": pres}})
        elif method == "catalogue.search":
            emit({"type": "reply", "id": req_id, "error": {**binding, "code": "auth_expired"}})
        elif method == "actions.invoke":
            action = params.get("action", "")
            inp = params.get("input") or {}
            if action == "control":
                cmd = inp.get("cmd", "")
                if cmd == "release":
                    to_release = list(gated)
                    gated.clear()
                    for g_id, g_code in to_release:
                        emit({"type": "reply", "id": g_id, "error": {**binding, "code": g_code}})
                    emit({"type": "reply", "id": req_id, "result": {**binding, "kind": "message", "text": f"released:{len(to_release)}"}})
                elif cmd == "ready":
                    emit({"type": "notify", "name": "status",
                          "data": {**binding, "capability": "catalogue", "state": "ready"}})
                    emit({"type": "reply", "id": req_id, "result": {**binding, "kind": "message", "text": "ready"}})
                else:
                    emit({"type": "reply", "id": req_id, "result": {**binding, "kind": "message", "text": f"gated:{len(gated)}"}})
            elif action == "cat-status-expired":
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": "catalogue", "state": "needs-sign-in"}})
                emit({"type": "reply", "id": req_id, "error": {**binding, "code": "auth_expired"}})
            elif action in ("cat-status-gated-expired", "cat-status-gated-signin"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": "catalogue", "state": "needs-sign-in"}})
                code = "auth_expired" if action == "cat-status-gated-expired" else "needs_sign_in"
                gated.append((req_id, code))
                with gated_log.open("a", encoding="utf-8") as fh:
                    fh.write(json.dumps({"action": action, "code": code}) + "\n")
            elif action == "cat-gated-expired":
                gated.append((req_id, "auth_expired"))
                with gated_log.open("a", encoding="utf-8") as fh:
                    fh.write(json.dumps({"action": action, "code": "auth_expired"}) + "\n")
            else:
                code = inp.get("code")
                if not code:
                    code = "auth_expired" if action == "cat-expired" else "needs_sign_in"
                emit({"type": "reply", "id": req_id, "error": {**binding, "code": code}})
        else:
            emit({"type": "reply", "id": req_id, "error": {**binding, "code": "auth_expired"}})
)PY";
        QFile py(scriptPath);
        QVERIFY(py.open(QIODevice::WriteOnly));
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Auth Expired Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, scriptPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s, u"catalogue"_s, u"media.resolve"_s, u"playlists.write"_s, u"radio"_s}},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"library"_s}, {u"label"_s, u"Library"_s}}}},
            {u"actions"_s, QJsonArray{
                QJsonObject{{u"id"_s, u"probe"_s}, {u"label"_s, u"Probe"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}},
                QJsonObject{{u"id"_s, u"control"_s}, {u"label"_s, u"Control"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}},
                QJsonObject{{u"id"_s, u"cat-expired"_s}, {u"label"_s, u"Cat Expired"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                            {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s, QJsonArray{}}}}},
                QJsonObject{{u"id"_s, u"cat-signin"_s}, {u"label"_s, u"Cat SignIn"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                            {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s, QJsonArray{}}}}},
                QJsonObject{{u"id"_s, u"cat-status-expired"_s}, {u"label"_s, u"Cat Status Expired"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                            {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s, QJsonArray{}}}}},
                QJsonObject{{u"id"_s, u"cat-status-gated-expired"_s}, {u"label"_s, u"Cat Status Gated Expired"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                            {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s, QJsonArray{}}}}},
                QJsonObject{{u"id"_s, u"cat-status-gated-signin"_s}, {u"label"_s, u"Cat Status Gated SignIn"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                            {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s, QJsonArray{}}}}},
                QJsonObject{{u"id"_s, u"cat-gated-expired"_s}, {u"label"_s, u"Cat Gated Expired"_s},
                            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                            {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"message"_s}, {u"fields"_s, QJsonArray{}}}}},
            }},
        };
        QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly));
        const auto mbytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(mbytes), mbytes.size());
        mf.close();

        const QString oldRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());
        const QScopeGuard restoreEnv([oldRoot] {
            if (oldRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", oldRoot.toUtf8());
        });

        NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(desktop.start(), qPrintable(desktop.startupError()));
        AppCore &core = desktop.core();
        auto *host = core.extensionHost();
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool());
        QVERIFY(host->setEnabled(extId, true));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QTRY_VERIFY([&] {
            for (const auto &st : host->extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == u"catalogue"_s && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }());

        const QString expectedUiText = u"Sign-in required. Open Accounts and activity to connect or sign in."_s;

        // 1. ExtensionProcess::requestError passes auth_expired through on media, playlists, radio, accounts, and actions.invoke.
        std::optional<Async::Result<PlayableSource>> mediaRes;
        std::optional<Async::Result<ExtensionPlaylistList>> plRes;
        std::optional<Async::Result<ExtensionRadioPage>> radioRes;
        std::optional<Async::Result<QJsonObject>> acctRes;
        std::optional<Async::Result<ActionResult>> actExpired, actSignIn, actUnknown;

        Track t;
        t.path = MediaRef{extId, u"trk-1"_s}.toUri();
        t.title = u"Track One"_s;
        host->resolver().resolve(t, ResolvePurpose::Play, QualityPolicy{}, [&](auto r) { mediaRes = std::move(r); });
        QTRY_VERIFY(mediaRes.has_value());
        const auto expired = host->handleIpc(u"extensions-status"_s, {{u"id"_s, extId}})
            .value(u"extensions"_s).toArray().first().toObject();
        QCOMPARE(expired.value(u"state"_s).toString(), u"needs-sign-in"_s);
        QCOMPARE(expired.value(u"last_error"_s).toString(), u"auth_expired"_s);
        host->listExtensionPlaylists(extId, {}, [&](auto r) { plRes = std::move(r); });
        ExtensionRadioSeed seed;
        seed.kind = u"item"_s;
        seed.id = u"trk-1"_s;
        host->startExtensionRadio(extId, seed, {}, [&](auto r) { radioRes = std::move(r); });
        host->switchAccount(extId, u"a1"_s, u"Primary"_s, {}, [&](auto r) { acctRes = std::move(r); });
        host->invokeAction(extId, u"probe"_s, {{u"code"_s, u"auth_expired"_s}}, [&](auto r) { actExpired = std::move(r); });
        host->invokeAction(extId, u"probe"_s, {{u"code"_s, u"needs_sign_in"_s}}, [&](auto r) { actSignIn = std::move(r); });
        host->invokeAction(extId, u"probe"_s, {{u"code"_s, u"unallowlisted_internal"_s}}, [&](auto r) { actUnknown = std::move(r); });

        QTRY_VERIFY(mediaRes && plRes && radioRes && acctRes && actExpired && actSignIn && actUnknown);
        QCOMPARE(mediaRes->error.code, u"auth_expired"_s);
        QCOMPARE(mediaRes->error.message, expectedUiText);
        QCOMPARE(plRes->error.code, u"auth_expired"_s);
        QCOMPARE(radioRes->error.code, u"auth_expired"_s);
        QCOMPARE(acctRes->error.code, u"auth_expired"_s);
        QCOMPARE(actExpired->error.code, u"auth_expired"_s);
        QCOMPARE(actExpired->error.message, expectedUiText);
        QCOMPARE(actSignIn->error.code, u"needs_sign_in"_s);
        QCOMPARE(actSignIn->error.message, expectedUiText);
        QCOMPARE(actUnknown->error.code, u"extension_request_failed"_s);

        // 2. IPC extensions-invoke surfaces auth_expired and needs_sign_in identically via notice().
        QSignalSpy noticeSpy(host, &ExtensionHost::notice);
        QVERIFY(host->handleIpc(u"extensions-invoke"_s,
            {{u"id"_s, extId}, {u"action"_s, u"probe"_s}, {u"input"_s, QJsonObject{{u"code"_s, u"auth_expired"_s}}}}).value(u"ok"_s).toBool());
        QTRY_COMPARE(noticeSpy.count(), 1);
        QCOMPARE(noticeSpy.at(0).at(0).toString(), expectedUiText);

        // 3. ExtensionCatalogueView surfaces auth_expired identically to needs_sign_in, and catalogue
        //    actions (invokeCatalogueAction & invokeDirectCatalogueAction) surface both the same way.
        ExtensionStatus extStatus;
        for (const auto &st : host->extensions()) {
            if (st.id == extId) { extStatus = st; break; }
        }
        ExtensionCatalogueView view(desktop.client(), nullptr);
        view.open(extStatus, extStatus.destinations.first());
        QTRY_VERIFY([&] {
            for (auto *tbl : view.findChildren<CatalogueTrackTable *>()) {
                if (tbl->rowCount() == 1) return true;
            }
            return false;
        }());

        // Trigger catalogue search -> returns auth_expired -> UI status matches needs_sign_in copy.
        auto *searchEdit = view.findChild<QLineEdit *>();
        QVERIFY(searchEdit != nullptr);
        searchEdit->setText(u"trigger-expired"_s);
        QTest::keyClick(searchEdit, Qt::Key_Return);
        QTRY_VERIFY([&] {
            for (auto *lbl : view.findChildren<QLabel *>()) {
                if (lbl->text() == expectedUiText) return true;
            }
            return false;
        }());

        // Check invokeCatalogueAction and invokeDirectCatalogueAction directly on a live route.
        const QUuid routeId = QUuid::createUuid();
        std::optional<ExtensionCatalogue::Update> pageUpdate;
        const auto conn = QObject::connect(host, &ExtensionHost::catalogueUpdated, &view,
            [&](ExtensionCatalogue::Update u) { if (u.route == routeId) pageUpdate = std::move(u); });
        host->openCatalogueRoute(routeId, 1, extId, u"library"_s);
        QTRY_VERIFY(pageUpdate && pageUpdate->reply.ok());
        QObject::disconnect(conn);
        const auto session = pageUpdate->reply.value->session;
        const Reference ref{u"example"_s, u"recording"_s, u"trk-1"_s};

        std::optional<QJsonObject> catExpiredRes, catSignInRes, directExpiredRes;
        host->invokeCatalogueAction({routeId, 1, false, session, 1, ref, 0}, {},
            [&](QJsonObject r) { catExpiredRes = std::move(r); });
        host->invokeCatalogueAction({routeId, 1, false, session, 2, ref, 0}, {},
            [&](QJsonObject r) { catSignInRes = std::move(r); });
        DirectActionSelection directSel;
        directSel.route = routeId;
        directSel.session = session;
        directSel.serial = 1;
        directSel.detail = false;
        directSel.action = u"cat-expired"_s;
        directSel.items = {{ref, 0}};
        host->invokeDirectCatalogueAction(directSel, [&](QJsonObject r) { directExpiredRes = std::move(r); });

        QTRY_VERIFY(catExpiredRes && catSignInRes && directExpiredRes);
        QCOMPARE(catExpiredRes->value(u"error"_s).toString(), expectedUiText);
        QCOMPARE(catSignInRes->value(u"error"_s).toString(), expectedUiText);
        QCOMPARE(directExpiredRes->value(u"error"_s).toString(), expectedUiText);

        const QString staleUiText = u"Catalogue action is stale or unavailable."_s;
        auto sendControl = [&](const QString &cmd) -> QString {
            std::optional<Async::Result<ActionResult>> ctrlRes;
            host->invokeAction(extId, u"control"_s, {{u"cmd"_s, cmd}}, [&](auto r) { ctrlRes = std::move(r); });
            if (!QTest::qWaitFor([&] { return ctrlRes.has_value(); }, 5000)) return {};
            if (!ctrlRes->ok()) return {};
            return ctrlRes->value->message;
        };
        auto waitCatalogueReady = [&] {
            QTRY_VERIFY([&] {
                for (const auto &st : host->extensions()) {
                    if (st.id != extId) continue;
                    return std::ranges::any_of(st.readiness, [](const auto &r) {
                        return r.capability == u"catalogue"_s && r.state == ExtensionReadiness::State::Ready;
                    });
                }
                return false;
            }());
        };
        auto openFreshRoute = [&](QUuid &outRoute) -> std::optional<ExtensionCatalogue::Session> {
            outRoute = QUuid::createUuid();
            std::optional<ExtensionCatalogue::Update> upd;
            const auto c = QObject::connect(host, &ExtensionHost::catalogueUpdated, &view,
                [&](ExtensionCatalogue::Update u) { if (u.route == outRoute) upd = std::move(u); });
            host->openCatalogueRoute(outRoute, 1, extId, u"library"_s);
            const bool ok = QTest::qWaitFor([&] { return upd && upd->reply.ok(); }, 5000);
            QObject::disconnect(c);
            if (!ok) return std::nullopt;
            return upd->reply.value->session;
        };

        auto catalogueReadinessState = [&]() -> std::optional<ExtensionReadiness::State> {
            for (const auto &st : host->extensions()) {
                if (st.id != extId) continue;
                for (const auto &r : st.readiness) {
                    if (r.capability == u"catalogue"_s) return r.state;
                }
            }
            return std::nullopt;
        };

        // 4. Scoped catalogue status needs-sign-in arriving immediately before auth_expired
        //    must not mask the sign-in error behind "stale or unavailable" on either callback.
        std::optional<QJsonObject> statusImmediateRes, directStatusImmediateRes;
        host->invokeCatalogueAction({routeId, 1, false, session, 3, ref, 0}, {},
            [&](QJsonObject r) { statusImmediateRes = std::move(r); });
        QTRY_VERIFY(statusImmediateRes.has_value());
        QCOMPARE(catalogueReadinessState(), std::optional{ExtensionReadiness::State::NeedsSignIn});
        QCOMPARE(statusImmediateRes->value(u"error"_s).toString(), expectedUiText);
        host->closeCatalogueRoute(routeId);

        QCOMPARE(sendControl(u"ready"_s), u"ready"_s);
        waitCatalogueReady();
        QUuid directImmRoute;
        const auto directImmSessionOpt = openFreshRoute(directImmRoute);
        QVERIFY(directImmSessionOpt.has_value());
        DirectActionSelection directStatusImm;
        directStatusImm.route = directImmRoute;
        directStatusImm.session = *directImmSessionOpt;
        directStatusImm.serial = 1;
        directStatusImm.detail = false;
        directStatusImm.action = u"cat-status-expired"_s;
        directStatusImm.items = {{ref, 0}};
        host->invokeDirectCatalogueAction(directStatusImm, [&](QJsonObject r) { directStatusImmediateRes = std::move(r); });
        QTRY_VERIFY(directStatusImmediateRes.has_value());
        QCOMPARE(catalogueReadinessState(), std::optional{ExtensionReadiness::State::NeedsSignIn});
        QCOMPARE(directStatusImmediateRes->value(u"error"_s).toString(), expectedUiText);
        host->closeCatalogueRoute(directImmRoute);

        // 5. Even when the queued extensionsChanged -> advanceCatalogueRoute runs and closes the
        //    route for readiness needs_sign_in BEFORE auth_expired / needs_sign_in replies arrive,
        //    both invokeCatalogueAction and invokeDirectCatalogueAction still surface sign-in required.
        QCOMPARE(sendControl(u"ready"_s), u"ready"_s);
        waitCatalogueReady();
        QUuid gatedRoute;
        const auto gatedSessionOpt = openFreshRoute(gatedRoute);
        QVERIFY(gatedSessionOpt.has_value());
        const auto gatedSession = *gatedSessionOpt;
        std::optional<ExtensionCatalogue::Update> routeFailure;
        const auto failConn = QObject::connect(host, &ExtensionHost::catalogueUpdated, &view,
            [&](ExtensionCatalogue::Update u) { if (u.route == gatedRoute && !u.reply.ok()) routeFailure = std::move(u); });

        std::optional<QJsonObject> gatedCatRes, gatedDirectRes;
        host->invokeCatalogueAction({gatedRoute, 1, false, gatedSession, 4, ref, 0}, {},
            [&](QJsonObject r) { gatedCatRes = std::move(r); });
        DirectActionSelection directGated;
        directGated.route = gatedRoute;
        directGated.session = gatedSession;
        directGated.serial = 1;
        directGated.detail = false;
        directGated.action = u"cat-status-gated-signin"_s;
        directGated.items = {{ref, 0}};
        host->invokeDirectCatalogueAction(directGated, [&](QJsonObject r) { gatedDirectRes = std::move(r); });

        // Wait until advanceCatalogueRoute has already failed the route AND both actions are held.
        QTRY_VERIFY(routeFailure.has_value());
        QCOMPARE(routeFailure->reply.error.code, u"needs_sign_in"_s);
        QObject::disconnect(failConn);
        QTRY_COMPARE(sendControl(u"count"_s), u"gated:2"_s);
        QVERIFY(!gatedCatRes && !gatedDirectRes);

        QCOMPARE(sendControl(u"release"_s), u"released:2"_s);
        QTRY_VERIFY(gatedCatRes && gatedDirectRes);
        QCOMPARE(gatedCatRes->value(u"error"_s).toString(), expectedUiText);
        QCOMPARE(gatedDirectRes->value(u"error"_s).toString(), expectedUiText);
        host->closeCatalogueRoute(gatedRoute);

        auto makeDirectSel = [&](QUuid r, const ExtensionCatalogue::Session &s, const QString &act) {
            DirectActionSelection sel;
            sel.route = r;
            sel.session = s;
            sel.serial = 1;
            sel.detail = false;
            sel.action = act;
            sel.items = {{ref, 0}};
            return sel;
        };

        // 6. Stale-context checks still reject auth_expired when the user closes the route,
        //    navigates to a new page serial, or removes the connection while the action is in flight.
        QCOMPARE(sendControl(u"ready"_s), u"ready"_s);
        waitCatalogueReady();
        QUuid closedRoute;
        const auto closedSessionOpt = openFreshRoute(closedRoute);
        QVERIFY(closedSessionOpt.has_value());
        const auto closedSession = *closedSessionOpt;
        std::optional<QJsonObject> closedCatRes, closedDirectRes;
        host->invokeCatalogueAction({closedRoute, 1, false, closedSession, 5, ref, 0}, {},
            [&](QJsonObject r) { closedCatRes = std::move(r); });
        host->invokeDirectCatalogueAction(makeDirectSel(closedRoute, closedSession, u"cat-gated-expired"_s),
            [&](QJsonObject r) { closedDirectRes = std::move(r); });
        QTRY_COMPARE(sendControl(u"count"_s), u"gated:2"_s);
        host->closeCatalogueRoute(closedRoute);
        QCOMPARE(sendControl(u"release"_s), u"released:2"_s);
        QTRY_VERIFY(closedCatRes && closedDirectRes);
        QCOMPARE(closedCatRes->value(u"error"_s).toString(), staleUiText);
        QCOMPARE(closedDirectRes->value(u"error"_s).toString(), staleUiText);

        QUuid navRoute;
        const auto navSessionOpt = openFreshRoute(navRoute);
        QVERIFY(navSessionOpt.has_value());
        const auto navSession = *navSessionOpt;
        std::optional<QJsonObject> navCatRes, navDirectRes;
        host->invokeCatalogueAction({navRoute, 1, false, navSession, 5, ref, 0}, {},
            [&](QJsonObject r) { navCatRes = std::move(r); });
        host->invokeDirectCatalogueAction(makeDirectSel(navRoute, navSession, u"cat-gated-expired"_s),
            [&](QJsonObject r) { navDirectRes = std::move(r); });
        QTRY_COMPARE(sendControl(u"count"_s), u"gated:2"_s);
        std::optional<ExtensionCatalogue::Update> nav2Update;
        const auto nav2Conn = QObject::connect(host, &ExtensionHost::catalogueUpdated, &view,
            [&](ExtensionCatalogue::Update u) { if (u.route == navRoute && u.serial == 2) nav2Update = std::move(u); });
        host->queryCatalogueRoute(navRoute, 2, Browse{u"library"_s, {}});
        QTRY_VERIFY(nav2Update && nav2Update->reply.ok());
        QObject::disconnect(nav2Conn);
        QCOMPARE(sendControl(u"release"_s), u"released:2"_s);
        QTRY_VERIFY(navCatRes && navDirectRes);
        QCOMPARE(navCatRes->value(u"error"_s).toString(), staleUiText);
        QCOMPARE(navDirectRes->value(u"error"_s).toString(), staleUiText);
        host->closeCatalogueRoute(navRoute);

        QUuid remRoute;
        const auto remSessionOpt = openFreshRoute(remRoute);
        QVERIFY(remSessionOpt.has_value());
        const auto remSession = *remSessionOpt;
        std::optional<QJsonObject> remCatRes, remDirectRes;
        host->invokeCatalogueAction({remRoute, 1, false, remSession, 5, ref, 0}, {},
            [&](QJsonObject r) { remCatRes = std::move(r); });
        host->invokeDirectCatalogueAction(makeDirectSel(remRoute, remSession, u"cat-gated-expired"_s),
            [&](QJsonObject r) { remDirectRes = std::move(r); });
        QTRY_COMPARE(sendControl(u"count"_s), u"gated:2"_s);
        const auto remIpc = host->handleIpc(u"extensions-remove-connection"_s, {
            {u"id"_s, extId},
            {u"connection"_s, remSession.connection.id},
            {u"generation"_s, static_cast<qint64>(remSession.connection.generation)},
        });
        QVERIFY(remIpc.value(u"ok"_s).toBool());
        QTRY_VERIFY(remCatRes && remDirectRes);
        QCOMPARE(remCatRes->value(u"error"_s).toString(), staleUiText);
        QCOMPARE(remDirectRes->value(u"error"_s).toString(), staleUiText);
        host->closeCatalogueRoute(remRoute);
    }

    void catalogueBackfillMatchesConnectionAndItem()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.backfill"_s;
        const QString scriptPath = stateRoot.filePath(u"backfill_iso_fixture.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

binding = {}
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.backfill", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-B", "name": "Account B"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        emit({"type": "notify", "name": "status",
              "data": {**binding, "capability": "catalogue", "state": "ready"}})
    elif t == "request" and msg.get("method") == "catalogue.detail":
        ref = (msg.get("params") or {}).get("ref") or {}
        item = {
            "ref": ref,
            "subject_kind": "recording",
            "listing": {"service": ref.get("service", "example"), "item": ref.get("item", "recording"),
                        "key": ref.get("key", ""), "playable": True},
            "like_status": "indifferent",
            "fields": {"title": "Shared Song", "released": "2025", "duration_ms": 180000},
            "artwork": {"ref": "cover-shared"},
        }
        emit({"type": "reply", "id": msg["id"], "result": {**binding, "item": item}})
)PY";
        QFile py(scriptPath);
        QVERIFY(py.open(QIODevice::WriteOnly));
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Backfill Isolation Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, scriptPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s}},
        };
        QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly));
        const auto mbytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(mbytes), mbytes.size());
        mf.close();

        const QString oldRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());
        const QScopeGuard restoreEnv([oldRoot] {
            if (oldRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", oldRoot.toUtf8());
        });

        NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(desktop.start(), qPrintable(desktop.startupError()));
        AppCore &core = desktop.core();
        auto *host = core.extensionHost();
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool());
        QVERIFY(host->setEnabled(extId, true));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connB;
        QTRY_VERIFY([&] {
            for (const auto &st : host->extensions()) {
                if (st.id != extId) continue;
                for (const auto &c : st.connections) {
                    if (!c.retired && c.connected) { connB = c.ref.id; break; }
                }
                if (connB.isEmpty()) return false;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == u"catalogue"_s && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }());

        const QString connA = u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s;
        QVERIFY(connA != connB);
        const QString sharedPath = MediaRef{extId, u"song-shared"_s}.toUri();

        auto makeRow = [&](const QString &connId) {
            Track t;
            t.path = sharedPath;
            t.title = u"Shared Song"_s;
            t.extensionConnectionId = connId;
            t.extensionLikeStatus = u"like"_s;
            return t;
        };

        // Row 0 is pinned to connA, row 1 is pinned to active connB, row 2 is unpinned.
        core.player()->resetQueue({makeRow(connA), makeRow(connB), makeRow(QString())});
        core.scheduleExtensionQueueBackfill();

        // Wait until connB row receives the catalogue backfill (date + indifferent like_status + artwork).
        QTRY_COMPARE(core.player()->queue().at(1).date, u"2025"_s);
        QCOMPARE(core.player()->queue().at(1).extensionConnectionId, connB);
        QCOMPARE(core.player()->queue().at(1).extensionLikeStatus, u"indifferent"_s);
        QCOMPARE(core.player()->queue().at(1).extensionArtworkRef, u"cover-shared"_s);

        // connA row and unpinned row must NOT receive connB's like state, date, or connection ID.
        QCOMPARE(core.player()->queue().at(0).extensionConnectionId, connA);
        QCOMPARE(core.player()->queue().at(0).extensionLikeStatus, u"like"_s);
        QVERIFY(core.player()->queue().at(0).date.isEmpty());
        QCOMPARE(core.player()->queue().at(2).extensionConnectionId, QString());
        QCOMPARE(core.player()->queue().at(2).extensionLikeStatus, u"like"_s);
        QVERIFY(core.player()->queue().at(2).date.isEmpty());
    }

    void feedbackNeverWritesToWrongConnection()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.feedbackiso"_s;
        const QString scriptPath = stateRoot.filePath(u"feedback_iso_fixture.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
fb_log = state_dir / "feedback.jsonl"

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

binding = {}
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.feedbackiso", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-B", "name": "Account B"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
    elif t == "request" and msg.get("method") == "track.feedback":
        params = msg.get("params") or {}
        with fb_log.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({
                "connection": params.get("connection", ""),
                "generation": params.get("generation", 0),
                "item": params.get("item", ""),
                "feedback": params.get("feedback", ""),
            }) + "\n")
        emit({"type": "reply", "id": msg["id"],
              "result": {**binding, "item": params.get("item", ""), "feedback": params.get("feedback", "")}})
    elif t == "request":
        emit({"type": "reply", "id": msg["id"], "error": {**binding, "code": "unknown_method"}})
)PY";
        QFile py(scriptPath);
        QVERIFY(py.open(QIODevice::WriteOnly));
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Feedback Isolation Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, scriptPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"playlists.write"_s}},
        };
        QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly));
        const auto mbytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(mbytes), mbytes.size());
        mf.close();

        const QString oldRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());
        const QScopeGuard restoreEnv([oldRoot] {
            if (oldRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", oldRoot.toUtf8());
        });

        const auto generation = domain::GenerationId::mint();
        const auto historyPath = domain::HistoryPath::checked(AppPaths::resolveProfile(), generation);
        QVERIFY(historyPath.has_value());
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto result) { ready = std::move(result); });
            QTRY_VERIFY(ready && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QTRY_VERIFY(closed);
        }

        NavigationFixture desktop([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(desktop.start({}, 10000, &generation), qPrintable(desktop.startupError()));
        AppCore &core = desktop.core();
        auto *host = core.extensionHost();
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool());
        QVERIFY(host->setEnabled(extId, true));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connB;
        QTRY_VERIFY([&] {
            connB = host->activeConnectionId(extId);
            return !connB.isEmpty();
        }());

        const QString connA = u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s;
        QVERIFY(connA != connB);

        const QString fbLogPath = stateRoot.filePath(u"state/extensions/"_s + extId + u"/feedback.jsonl"_s);
        auto readFeedbackLog = [&]() -> QVector<QJsonObject> {
            QVector<QJsonObject> rows;
            QFile f(fbLogPath);
            if (!f.open(QIODevice::ReadOnly)) return rows;
            while (!f.atEnd()) {
                const QByteArray line = f.readLine().trimmed();
                if (!line.isEmpty()) rows.append(QJsonDocument::fromJson(line).object());
            }
            return rows;
        };

        auto makeTrack = [&](const QString &item, const QString &connId) {
            Track t;
            t.path = MediaRef{extId, item}.toUri();
            t.title = u"Track "_s + item;
            t.artistName = u"Artist"_s;
            t.extensionConnectionId = connId;
            return t;
        };

        const Track trackA = makeTrack(u"item-A"_s, connA);
        const Track unpinned = makeTrack(u"item-unpinned"_s, QString());
        const Track trackB = makeTrack(u"item-B"_s, connB);
        const Track sentinel = makeTrack(u"item-sentinel"_s, connB);

        // 1. Direct ExtensionHost::sendTrackFeedback rejects mismatched connectionId with stale_connection.
        std::optional<Async::Result<ExtensionTrackFeedbackResult>> wrongConnRes;
        host->sendTrackFeedback(extId, u"item-direct-A"_s, u"like"_s,
            [&](auto r) { wrongConnRes = std::move(r); }, connA);
        QTRY_VERIFY(wrongConnRes.has_value());
        QVERIFY(!wrongConnRes->ok());
        QCOMPARE(wrongConnRes->error.code, u"stale_connection"_s);

        // 2. AppCore::propagatePreferenceToExtension skips pinned-to-A and unpinned rows while B is open,
        //    logging the skip reason without preference, item key, or connection ID.
        {
            static QMutex logMutex;
            static QStringList *capturedLogs = nullptr;
            static QtMessageHandler prevHandler = nullptr;
            QStringList skipLogs;
            {
                const QMutexLocker lock(&logMutex);
                capturedLogs = &skipLogs;
            }
            prevHandler = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &ctx, const QString &msg) {
                {
                    const QMutexLocker lock(&logMutex);
                    if (capturedLogs && msg.startsWith(u"extension-feedback: "_s)) {
                        capturedLogs->append(msg);
                    }
                }
                if (prevHandler) prevHandler(type, ctx, msg);
            });
            const QScopeGuard restoreHandler([] {
                qInstallMessageHandler(prevHandler);
                const QMutexLocker lock(&logMutex);
                capturedLogs = nullptr;
                prevHandler = nullptr;
            });

            core.propagatePreferenceToExtension(trackA, QString(), u"like"_s, /*playbackCheckOnly=*/false);
            core.propagatePreferenceToExtension(trackA, QString(), u"dislike"_s, /*playbackCheckOnly=*/false);
            core.propagatePreferenceToExtension(unpinned, QString(), u"like"_s, /*playbackCheckOnly=*/false);

            QCOMPARE(skipLogs.size(), 3);
            QVERIFY(skipLogs.at(0).contains(u"occurrence connection is not open"_s));
            QVERIFY(skipLogs.at(1).contains(u"occurrence connection is not open"_s));
            QVERIFY(skipLogs.at(2).contains(u"occurrence is unpinned"_s));
            for (const QString &line : skipLogs) {
                QVERIFY(!line.contains(u"item-A"_s));
                QVERIFY(!line.contains(u"item-unpinned"_s));
                QVERIFY(!line.contains(connA));
                QVERIFY(!line.contains(connB));
                QVERIFY(!line.contains(u"like"_s));
                QVERIFY(!line.contains(u"dislike"_s));
            }
        }

        // 3. Full Core preference edit (IPC prefer -> editPortableAnnotation) on a queued A-pinned
        //    occurrence while B is open commits Core preference without writing feedback under B.
        //    First verify that admitting trackA directly with inactive pin connA while connB is open is refused.
        {
            std::optional<AppCore::LocalFileAdmissionResult> refused;
            core.admitExtensionTracks(&core, {trackA}, [&](AppCore::LocalFileAdmissionResult r) {
                refused = std::move(r);
            });
            QTRY_VERIFY(refused.has_value());
            QCOMPARE(refused->items.size(), 1);
            QVERIFY(!refused->items.at(0).track.has_value());
            QVERIFY(!refused->items.at(0).error.isEmpty());
        }
        Track seedA = trackA;
        seedA.extensionConnectionId = connB;
        std::optional<AppCore::LocalFileAdmissionResult> admitRes;
        core.admitExtensionTracks(&core, {seedA}, [&](AppCore::LocalFileAdmissionResult r) {
            admitRes = std::move(r);
        });
        QTRY_VERIFY(admitRes.has_value());
        QVERIFY2(admitRes->error.isEmpty(), qPrintable(admitRes->error));
        QCOMPARE(admitRes->items.size(), 1);
        QVERIFY(admitRes->items.at(0).track.has_value());
        Track admittedTrackA = *admitRes->items.at(0).track;
        admittedTrackA.extensionConnectionId = connA;
        admittedTrackA.extensionListingId.clear();
        QVERIFY(admittedTrackA.localCatalogue.has_value());
        QVERIFY(admittedTrackA.localCatalogue->recording.startsWith(u"recording_"_s));
        core.player()->resetQueue({admittedTrackA});
        const QString occId = core.player()->queue().at(0).queueOccurrenceId;
        QVERIFY(!occId.isEmpty());

        QVERIFY(core.ipc() != nullptr && !core.ipc()->serverPath().isEmpty());
        QLocalSocket ipcSock;
        ipcSock.connectToServer(core.ipc()->serverPath());
        QVERIFY(QTest::qWaitFor([&] { return ipcSock.state() == QLocalSocket::ConnectedState; }, 5000));
        const QJsonObject preferReq{
            {u"command"_s, u"prefer"_s},
            {u"args"_s, QJsonObject{{u"preference"_s, u"like"_s}, {u"occurrence"_s, occId}}},
        };
        const QByteArray reqLine = QJsonDocument(preferReq).toJson(QJsonDocument::Compact) + '\n';
        QCOMPARE(ipcSock.write(reqLine), reqLine.size());
        ipcSock.flush();
        QByteArray ipcBuf;
        QVERIFY(QTest::qWaitFor([&] {
            ipcBuf += ipcSock.readAll();
            return ipcBuf.contains('\n');
        }, 5000));
        const QJsonObject editReply = QJsonDocument::fromJson(ipcBuf.left(ipcBuf.indexOf('\n'))).object();
        QVERIFY2(editReply.value(u"ok"_s).toBool(), qPrintable(QString::fromUtf8(ipcBuf)));
        ipcSock.disconnectFromServer();

        // Send a valid B-pinned sentinel as a FIFO barrier so any wrongly dispatched A/unpinned writes
        // would already have arrived in feedback.jsonl before sentinel is logged.
        core.propagatePreferenceToExtension(sentinel, QString(), u"like"_s, /*playbackCheckOnly=*/false);
        QTRY_VERIFY([&] {
            for (const auto &row : readFeedbackLog()) {
                if (row.value(u"item"_s).toString() == u"item-sentinel"_s) return true;
            }
            return false;
        }());
        const auto afterSentinel = readFeedbackLog();
        QCOMPARE(afterSentinel.size(), 1);
        QCOMPARE(afterSentinel.at(0).value(u"connection"_s).toString(), connB);
        QCOMPARE(afterSentinel.at(0).value(u"item"_s).toString(), u"item-sentinel"_s);

        // 4. Skipping when the occurrence's own connection is NOT open must NOT falsely cache a success:
        //    close B, attempt push for trackB (skipped, uncached), reopen B, then playbackCheckOnly=true
        //    must still send the push to B.
        QVERIFY(host->setEnabled(extId, false));
        QVERIFY(host->setEnabled(extId, true));
        QVERIFY(host->activeConnectionId(extId).isEmpty());

        core.propagatePreferenceToExtension(trackB, QString(), u"like"_s, /*playbackCheckOnly=*/false);
        QVERIFY(host->activeConnectionId(extId).isEmpty());

        // Re-open connB through a normal connection-scoped cold-start request, then verify trackB pushes.
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QTRY_COMPARE(host->activeConnectionId(extId), connB);
        QCOMPARE(readFeedbackLog().size(), 1);

        core.propagatePreferenceToExtension(trackB, QString(), u"like"_s, /*playbackCheckOnly=*/true);
        QTRY_COMPARE(readFeedbackLog().size(), 2);
        const auto finalLog = readFeedbackLog();
        QCOMPARE(finalLog.at(1).value(u"connection"_s).toString(), connB);
        QCOMPARE(finalLog.at(1).value(u"item"_s).toString(), u"item-B"_s);
        QCOMPARE(finalLog.at(1).value(u"feedback"_s).toString(), u"like"_s);
    }

    // CoreView::exactCatalogueMetadata (via CoreStore::localEdition) reads valid
    // draft-4 catalogue-metadata/1 observations whose optional `item` is omitted.
    void coreCatalogueViewsReadsItemlessCatalogueMetadata()
    {
        namespace domain = muzaiten::domain;
        namespace md = muzaiten::musicdata;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const AppPaths::Profile profile{root.path(), root.filePath(u"data"_s), root.filePath(u"state"_s),
            root.filePath(u"cache"_s), root.filePath(u"config"_s)};
        const auto generation = domain::GenerationId::mint();
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(historyPath.has_value());

        std::optional<domain::CoreResult<void>> opened;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](domain::CoreResult<void> result) { opened = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }, 5000));
        QVERIFY(*opened);
        const auto closeOwner = qScopeGuard([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }, 5000));
        });

        const auto storeBefore = domain::CoreStore::open(historyPath->corePath());
        QVERIFY(storeBefore.has_value());
        const auto install = storeBefore->installation();
        QVERIFY(install.has_value());
        const std::string origin = install->writerOrigin;

        const std::string releaseId = md::TypeId::mint("release").format();
        const std::string evidenceId = md::TypeId::mint("evidence").format();

        auto releaseBody = md::Value{md::Value::Map{}};
        md::setMember(releaseBody, "id", md::stringValue(releaseId));
        md::setMember(releaseBody, "title", md::stringValue("Entity Fallback Title"));

        auto fields = md::Value{md::Value::Map{}};
        md::setMember(fields, "title", md::stringValue("Observed Itemless Title"));
        md::setMember(fields, "released", md::stringValue("2024"));

        auto value = md::Value{md::Value::Map{}};
        md::setMember(value, "service", md::stringValue("example"));
        md::setMember(value, "key", md::stringValue("rel-itemless-1"));
        md::setMember(value, "fields", std::move(fields));

        auto attribution = md::Value{md::Value::Map{}};
        md::setMember(attribution, "scope", md::stringValue("public"));

        auto evidenceBody = md::Value{md::Value::Map{}};
        md::setMember(evidenceBody, "id", md::stringValue(evidenceId));
        md::setMember(evidenceBody, "subject", md::stringValue(releaseId));
        md::setMember(evidenceBody, "kind", md::stringValue("catalogue-metadata/1"));
        md::setMember(evidenceBody, "origin", md::stringValue(origin));
        md::setMember(evidenceBody, "at", md::Value{std::uint64_t{1000}});
        md::setMember(evidenceBody, "method", md::stringValue("observed"));
        md::setMember(evidenceBody, "attribution", std::move(attribution));
        md::setMember(evidenceBody, "value", std::move(value));

        domain::AdmitCatalogue batch;
        batch.carrier = md::Carrier::Mhm;
        batch.records = {
            {md::RecordKind::Release, md::encodeRecord(releaseBody)},
            {md::RecordKind::Evidence, md::encodeRecord(evidenceBody)},
        };

        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> committed;
        const auto submitted = owner.submit(nullptr, domain::CoreCommand{"s1-itemless-metadata", std::move(batch), {}},
            [&](domain::CoreResult<domain::CoreCommandOutcome> result) { committed = std::move(result); });
        QVERIFY(submitted.has_value());
        QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 5000));
        QVERIFY2(committed->has_value(), committed->has_value() ? "" : committed->error().detail.c_str());

        const auto storeAfter = domain::CoreStore::open(historyPath->corePath());
        QVERIFY(storeAfter.has_value());
        const auto edition = storeAfter->localEdition(releaseId, {});
        QVERIFY2(edition.has_value(), edition.has_value() ? "" : edition.error().detail.c_str());
        QCOMPARE(edition->metadata.observations.size(), 1U);
        const auto &obs = edition->metadata.observations.front();
        QCOMPARE(obs.id, evidenceId);
        const auto *catSource = std::get_if<domain::CatalogueMetadataSource>(&obs.source);
        QVERIFY(catSource != nullptr);
        QCOMPARE(catSource->service, std::string("example"));
        QVERIFY(catSource->item.empty());
        QCOMPARE(catSource->key, std::string("rel-itemless-1"));

        const auto titleIt = std::ranges::find(edition->metadata.fields, std::string_view("title"),
            &domain::MetadataField::name);
        QVERIFY(titleIt != edition->metadata.fields.end());
        QCOMPARE(titleIt->basis, domain::MetadataBasis::Observation);
        QCOMPARE(md::asText(titleIt->value), std::string_view("Observed Itemless Title"));
    }

    // Stored playlists with public listings (including unbound occurrences reached via
    // accepted listing-of and bound public listings) route through manifest-declared
    // services via ExtensionHost -> ServiceRoutingTable -> LibraryReader / PlaybackSources /
    // ExtensionCatalogueView; account listings stay bound to their owning extension, and
    // legacy account listings whose service equals an installed extension ID keep routing.
    void mahafPlaylistRoutingThroughManifestServices()
    {
        namespace domain = muzaiten::domain;
        namespace md = muzaiten::musicdata;
        namespace rt = muzaiten::runtime;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const AppPaths::Profile profile{root.path(), root.filePath(u"data"_s), root.filePath(u"state"_s),
            root.filePath(u"cache"_s), root.filePath(u"config"_s)};
        const auto generation = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);

        std::optional<domain::CoreResult<void>> opened;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](domain::CoreResult<void> result) { opened = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }, 5000));
        QVERIFY(*opened);
        const auto closeOwner = qScopeGuard([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }, 5000));
        });

        const auto storeInit = domain::CoreStore::open(*corePath);
        QVERIFY(storeInit.has_value());
        const auto install = storeInit->installation();
        QVERIFY(install.has_value());
        const std::string origin = install->writerOrigin;

        const auto makeRec = [](const std::string &recId, std::string_view title) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(recId));
            md::setMember(body, "title", md::stringValue(title));
            return domain::CatalogueItem{md::RecordKind::Recording, md::encodeRecord(body)};
        };
        const auto makeListing = [](const std::string &lstId, std::string_view svc, std::string_view key,
            std::string_view scope, std::string_view instance = {}) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(lstId));
            md::setMember(body, "service", md::stringValue(svc));
            md::setMember(body, "key", md::stringValue(key));
            md::setMember(body, "scope", md::stringValue(scope));
            if (!instance.empty()) md::setMember(body, "instance", md::stringValue(instance));
            return domain::CatalogueItem{md::RecordKind::Listing, md::encodeRecord(body)};
        };
        const auto makeListingOf = [&](const std::string &lstId, const std::string &recId, std::string_view state) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(body, "origin", md::stringValue(origin));
            md::setMember(body, "from", md::stringValue(lstId));
            md::setMember(body, "relation", md::stringValue("listing-of"));
            md::setMember(body, "to", md::stringValue(recId));
            md::setMember(body, "state", md::stringValue(state));
            md::setMember(body, "at", md::Value{std::uint64_t{1000}});
            md::setMember(body, "supersedes", md::Value{md::Value::Array{}});
            return domain::CatalogueItem{md::RecordKind::Link, md::encodeRecord(body)};
        };
        const auto makeOccurrence = [](std::string_view title, const std::string &recId,
            const std::string &boundListing = {}) {
            md::Value display{md::Value::Map{}};
            md::setMember(display, "title", md::stringValue(title));
            md::setMember(display, "artist", md::stringValue("Test Artist"));
            md::setMember(display, "duration_ms", md::Value{std::uint64_t{213000}});
            md::Value body{md::Value::Map{}};
            md::setMember(body, "status", md::stringValue("resolved"));
            md::setMember(body, "recording", md::stringValue(recId));
            if (!boundListing.empty()) md::setMember(body, "bound_to", md::stringValue(boundListing));
            md::setMember(body, "display", std::move(display));
            return domain::PlaylistOccurrenceInput{md::encodeRecord(body)};
        };

        const std::string recMahaf = md::TypeId::mint("recording").format();
        const std::string lstMahaf = md::TypeId::mint("listing").format();
        const std::string recSecondary = md::TypeId::mint("recording").format();
        const std::string lstSecondary = md::TypeId::mint("listing").format();
        const std::string recAccount = md::TypeId::mint("recording").format();
        const std::string lstAccount = md::TypeId::mint("listing").format();
        const std::string recLegacy = md::TypeId::mint("recording").format();
        const std::string lstLegacy = md::TypeId::mint("listing").format();
        const std::string recCandidate = md::TypeId::mint("recording").format();
        const std::string lstCandidate = md::TypeId::mint("listing").format();
        const std::string recUnboundPrivateOnly = md::TypeId::mint("recording").format();
        const std::string lstUnboundPrivateOnly = md::TypeId::mint("listing").format();
        const std::string recUnboundMixed = md::TypeId::mint("recording").format();
        const std::string lstMixedPrivate = md::TypeId::mint("listing").format();
        const std::string lstMixedPublic = md::TypeId::mint("listing").format();

        domain::AdmitCatalogue batch;
        batch.carrier = md::Carrier::Mhm;
        batch.records = {
            makeRec(recMahaf, "Mahaf YTM Unbound"),
            makeListing(lstMahaf, "youtube-music", "dQw4w9WgXcQ", "public"),
            makeListingOf(lstMahaf, recMahaf, "accepted"),
            makeRec(recSecondary, "YouTube Secondary"),
            makeListing(lstSecondary, "youtube", "abcdefghijk", "public"),
            makeListingOf(lstSecondary, recSecondary, "accepted"),
            makeRec(recAccount, "Account Owned"),
            makeListing(lstAccount, "youtube-music", "acct-only-1", "account",
                "example.legacy/conn-1/recording/recording"),
            makeRec(recLegacy, "Legacy Pre-S1-3c"),
            makeListing(lstLegacy, "example.legacy", "legacy-vid", "account",
                "example.legacy/media/recording/recording"),
            makeRec(recCandidate, "Candidate Only"),
            makeListing(lstCandidate, "youtube-music", "cand1234567", "public"),
            makeListingOf(lstCandidate, recCandidate, "candidate"),
            makeRec(recUnboundPrivateOnly, "Unbound Private Only"),
            makeListing(lstUnboundPrivateOnly, "example.legacy", "priv-only-key", "account",
                "example.legacy/media/recording/recording"),
            makeListingOf(lstUnboundPrivateOnly, recUnboundPrivateOnly, "accepted"),
            makeRec(recUnboundMixed, "Unbound Mixed Sources"),
            makeListing(lstMixedPrivate, "example.legacy", "priv-mixed-key", "account",
                "example.legacy/media/recording/recording"),
            makeListingOf(lstMixedPrivate, recUnboundMixed, "accepted"),
            makeListing(lstMixedPublic, "youtube", "pub-wins-123", "public"),
            makeListingOf(lstMixedPublic, recUnboundMixed, "accepted"),
        };
        {
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> committed;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-seed-mahaf", std::move(batch), {}},
                [&](auto res) { committed = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 5000));
            QVERIFY2(committed->has_value(), committed->has_value() ? "" : committed->error().detail.c_str());
        }

        insertListingOwner(owner, *corePath, lstAccount, u"example.legacy"_s, u"conn-1"_s, "acct-only-1");

        std::string playlistId;
        {
            domain::CreatePlaylist create;
            create.name = "Mahaf MZT Mix";
            create.occurrences = {
                makeOccurrence("Mahaf YTM Unbound", recMahaf),
                makeOccurrence("YouTube Secondary", recSecondary, lstSecondary),
                makeOccurrence("Account Owned", recAccount, lstAccount),
                makeOccurrence("Legacy Pre-S1-3c", recLegacy, lstLegacy),
                makeOccurrence("Candidate Only", recCandidate),
                makeOccurrence("Unbound Private Only", recUnboundPrivateOnly),
                makeOccurrence("Unbound Mixed Sources", recUnboundMixed),
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> created;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-create-mahaf-pl", domain::PlaylistCommand{std::move(create)}, {}},
                [&](auto res) { created = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return created.has_value(); }, 5000));
            QVERIFY2(created->has_value() && (*created)->playlistId.has_value(),
                created->has_value() ? "" : created->error().detail.c_str());
            playlistId = *(*created)->playlistId;
        }

        // Write two manifests: one declaring services + service_items, one omitting them (legacy).
        const QString manifestDir = root.filePath(u"manifests"_s);
        const QString binDir = root.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(manifestDir));
        QVERIFY(QDir().mkpath(binDir));
        const QString dummyExe = binDir + u"/dummy_ext.sh"_s;
        {
            QFile exe(dummyExe);
            QVERIFY(exe.open(QIODevice::WriteOnly));
            exe.write("#!/bin/sh\nexit 0\n");
            exe.close();
            QVERIFY(QFile::setPermissions(dummyExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        auto writeManifest = [&](const QString &extId, QJsonObject extra) {
            QJsonObject obj{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId},
                {u"version"_s, u"1.0"_s}, {u"executable"_s, dummyExe}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"media.resolve"_s}},
            };
            for (auto it = extra.constBegin(); it != extra.constEnd(); ++it) obj.insert(it.key(), it.value());
            QFile f(manifestDir + u"/"_s + extId + u".extension.json"_s);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
            QCOMPARE(f.write(bytes), bytes.size());
        };
        writeManifest(u"example.ytm"_s, {
            {u"capabilities"_s, QJsonArray{u"media.resolve"_s, u"catalogue"_s}},
            {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}}},
                {u"release"_s, QJsonObject{{u"item"_s, u"album"_s}}},
                {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
            }},
        });
        writeManifest(u"example.legacy"_s, {});

        SettingsStore settings(root.filePath(u"settings.sqlite"_s));
        QVERIFY(settings.isOpen());
        const auto closeSettings = qScopeGuard([&] {
            if (auto mirror = settings.mirror()) {
                bool stopped = false;
                QObject ctx;
                QObject::connect(mirror.get(), &SettingsMirror::stopped, &ctx, [&] { stopped = true; });
                mirror->stop();
                (void)QTest::qWaitFor([&] { return stopped; }, 5000);
            }
        });

        ExtensionHost::Paths hostPaths;
        hostPaths.manifestDirs = {manifestDir};
        hostPaths.dataRoot = root.filePath(u"ext-data"_s);
        hostPaths.stateRoot = root.filePath(u"ext-state"_s);
        hostPaths.cacheRoot = root.filePath(u"ext-cache"_s);
        hostPaths.outboxPath = root.filePath(u"extensions.sqlite"_s);
        ExtensionHost host(hostPaths, settings);
        const auto closeHost = qScopeGuard([&] {
            bool closed = false;
            host.shutdown(std::chrono::milliseconds(2000), [&](bool) { closed = true; });
            (void)QTest::qWaitFor([&] { return closed; }, 5000);
        });
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }, 5000));

        QSignalSpy routingSpy(&host, &ExtensionHost::serviceRoutingChanged);
        QVERIFY(host.setEnabled(u"example.ytm"_s, true));
        QVERIFY(host.setEnabled(u"example.legacy"_s, true));
        QVERIFY(routingSpy.count() >= 2);
        const auto routing = host.serviceRouting();
        QVERIFY(routing != nullptr);

        // Publish ServiceRoutingTable to LibraryReader and load the Core playlist.
        const StoreFile libFile = StoreFixtureFile::at(root.filePath(u"library.sqlite"_s));
        {
            Database initDb(u"s1-mahaf-lib-init"_s);
            QVERIFY(initDb.open(libFile.path()));
        }
        LibraryReader::Paths readerPaths{libFile, {}, {}, {}};
        LibraryReader reader(readerPaths, std::make_shared<const domain::CorePath>(*corePath), nullptr);
        const auto closeReader = qScopeGuard([&] {
            bool stopped = false;
            QObject ctx;
            QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
            reader.stop();
            (void)QTest::qWaitFor([&] { return stopped; }, 5000);
        });
        reader.setServiceRouting(routing);

        QObject reqCtx;
        std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapRes;
        reader.corePlaylists(&reqCtx, 1, QString::fromStdString(playlistId), true,
            [&](Async::Result<LibraryReader::PlaylistSnapshot> res) { snapRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return snapRes.has_value(); }, 5000));
        QVERIFY2(snapRes->ok() && snapRes->value.has_value(),
            qPrintable(snapRes->error.code + u": "_s + snapRes->error.message));
        const auto &snap = *snapRes->value;
        QCOMPARE(snap.playlists.size(), 1);
        const auto &items = snap.items.value(snap.playlists.first().id);
        QCOMPARE(items.size(), 7);

        // 1. Unbound Mahaf youtube-music listing via accepted listing-of -> example.ytm
        QCOMPARE(items[0].status, PlaylistItemStatus::Matched);
        QCOMPARE(items[0].trackPath, (MediaRef{u"example.ytm"_s, u"dQw4w9WgXcQ"_s}.toUri()));
        QCOMPARE(items[0].routeIssue.kind, ListingRouteFailure::Kind::None);
        QVERIFY(snap.tracks.contains(items[0].occurrenceId));
        QCOMPARE(snap.tracks.value(items[0].occurrenceId).extensionListingId, QString::fromStdString(lstMahaf));

        // 2. Bound public youtube (secondary declared service) -> example.ytm
        QCOMPARE(items[1].status, PlaylistItemStatus::Matched);
        QCOMPARE(items[1].trackPath, (MediaRef{u"example.ytm"_s, u"abcdefghijk"_s}.toUri()));
        QCOMPARE(items[1].routeIssue.kind, ListingRouteFailure::Kind::None);

        // 3. Account-scoped listing pinned to conn-1 when owning extension has no active conn-1 session -> AccountNotSignedIn
        QCOMPARE(items[2].status, PlaylistItemStatus::Missing);
        QVERIFY(items[2].trackPath.isEmpty());
        QCOMPARE(items[2].routeIssue.kind, ListingRouteFailure::Kind::AccountNotSignedIn);
        QCOMPARE(items[2].routeIssue.extensionId, u"example.legacy"_s);
        QCOMPARE(items[2].routeIssue.connectionId, u"conn-1"_s);
        QVERIFY(!snap.tracks.contains(items[2].occurrenceId));

        // 4. Connectionless legacy media sentinel account listing -> example.legacy (no connection pin)
        QCOMPARE(items[3].status, PlaylistItemStatus::Matched);
        QCOMPARE(items[3].trackPath, (MediaRef{u"example.legacy"_s, u"legacy-vid"_s}.toUri()));
        QCOMPARE(items[3].routeIssue.kind, ListingRouteFailure::Kind::None);
        QVERIFY(snap.tracks.value(items[3].occurrenceId).extensionConnectionId.isEmpty());

        // 5. Unbound occurrence with only candidate (not accepted) listing-of -> Missing
        QCOMPARE(items[4].status, PlaylistItemStatus::Missing);
        QVERIFY(items[4].trackPath.isEmpty());
        QCOMPARE(items[4].routeIssue.kind, ListingRouteFailure::Kind::None);

        // 6. Unbound occurrence with only an accepted account-scoped listing-of -> stays Missing (public sources only)
        QCOMPARE(items[5].status, PlaylistItemStatus::Missing);
        QVERIFY(items[5].trackPath.isEmpty());
        QCOMPARE(items[5].routeIssue.kind, ListingRouteFailure::Kind::None);
        QVERIFY(!snap.tracks.contains(items[5].occurrenceId));

        // 7. Unbound occurrence with mixed accepted private + public sources -> picks public source only
        QCOMPARE(items[6].status, PlaylistItemStatus::Matched);
        QCOMPARE(items[6].trackPath, (MediaRef{u"example.ytm"_s, u"pub-wins-123"_s}.toUri()));
        QCOMPARE(items[6].routeIssue.kind, ListingRouteFailure::Kind::None);
        QVERIFY(snap.tracks.contains(items[6].occurrenceId));
        QCOMPARE(snap.tracks.value(items[6].occurrenceId).extensionListingId, QString::fromStdString(lstMixedPublic));
        QVERIFY(snap.tracks.value(items[6].occurrenceId).extensionConnectionId.isEmpty());

        // PlaybackSources: populateServiceAvailability + decideSources routes public Mahaf listing with extensionId.
        const rt::SourceWindow window{rt::SourceOccurrence{"mahaf-occ", recMahaf, {}, {}}, {}, {}};
        const auto availability = rt::populateServiceAvailability(owner.sourceIndex(), window, *routing);
        const auto decisions = rt::decideSources(owner.sourceIndex(), window, availability, {});
        QVERIFY(decisions[0].has_value());
        QCOMPARE(decisions[0]->reason, rt::SourceReason::ServiceAlternative);
        QVERIFY(decisions[0]->actual != nullptr);
        QCOMPARE(decisions[0]->actual->accepted.id, lstMahaf);
        QCOMPARE(decisions[0]->extensionId, std::optional<std::string>("example.ytm"));

        // ExtensionCatalogueView: detailReferenceForItem resolves manifest service_items declarations.
        ExtensionStatus ytmStatus;
        for (const auto &s : host.extensions()) if (s.id == u"example.ytm"_s) ytmStatus = s;
        bool declaredRel = false;
        const auto albumRef = ExtensionCatalogueView::detailReferenceForItem(
            ytmStatus, routing.get(), SubjectKind::Release, u"MPREb_abc12345678"_s, &declaredRel);
        QVERIFY(declaredRel);
        QCOMPARE(albumRef, (Reference{u"youtube-music"_s, u"album"_s, u"MPREb_abc12345678"_s}));
        bool declaredArt = false;
        const auto artistRef = ExtensionCatalogueView::detailReferenceForItem(
            ytmStatus, routing.get(), SubjectKind::Artist, u"UCuAXFkgsw1L7xaCfnd5JJOw"_s, &declaredArt);
        QVERIFY(declaredArt);
        QCOMPARE(artistRef, (Reference{u"youtube"_s, u"channel"_s, u"UCuAXFkgsw1L7xaCfnd5JJOw"_s}));
    }

    // Ambiguous, disabled-provider, and no-provider states never construct
    // broken muzaiten-ext:<service>/<key> URIs; catalogue-only extensions never claim playback;
    // unique primary declarer and operator setting extensions.serviceRoute.<service> disambiguate.
    void serviceRoutingAmbiguousDisabledAndNoProvider()
    {
        namespace domain = muzaiten::domain;
        namespace md = muzaiten::musicdata;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const AppPaths::Profile profile{root.path(), root.filePath(u"data"_s), root.filePath(u"state"_s),
            root.filePath(u"cache"_s), root.filePath(u"config"_s)};
        const auto generation = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);

        std::optional<domain::CoreResult<void>> opened;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](domain::CoreResult<void> result) { opened = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }, 5000));
        QVERIFY(*opened);
        const auto closeOwner = qScopeGuard([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }, 5000));
        });

        const auto storeInit = domain::CoreStore::open(*corePath);
        QVERIFY(storeInit.has_value());
        const auto install = storeInit->installation();
        QVERIFY(install.has_value());
        const std::string origin = install->writerOrigin;

        const auto makeRec = [](const std::string &recId, std::string_view title) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(recId));
            md::setMember(body, "title", md::stringValue(title));
            return domain::CatalogueItem{md::RecordKind::Recording, md::encodeRecord(body)};
        };
        const auto makeListing = [](const std::string &lstId, std::string_view svc, std::string_view key,
            std::string_view scope, std::string_view instance = {}) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(lstId));
            md::setMember(body, "service", md::stringValue(svc));
            md::setMember(body, "key", md::stringValue(key));
            md::setMember(body, "scope", md::stringValue(scope));
            if (!instance.empty()) md::setMember(body, "instance", md::stringValue(instance));
            return domain::CatalogueItem{md::RecordKind::Listing, md::encodeRecord(body)};
        };
        const auto makeListingOf = [&](const std::string &lstId, const std::string &recId) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(body, "origin", md::stringValue(origin));
            md::setMember(body, "from", md::stringValue(lstId));
            md::setMember(body, "relation", md::stringValue("listing-of"));
            md::setMember(body, "to", md::stringValue(recId));
            md::setMember(body, "state", md::stringValue("accepted"));
            md::setMember(body, "at", md::Value{std::uint64_t{1000}});
            md::setMember(body, "supersedes", md::Value{md::Value::Array{}});
            return domain::CatalogueItem{md::RecordKind::Link, md::encodeRecord(body)};
        };
        const auto makeOccurrence = [](std::string_view title, const std::string &recId,
            const std::string &boundListing = {}) {
            md::Value display{md::Value::Map{}};
            md::setMember(display, "title", md::stringValue(title));
            md::Value body{md::Value::Map{}};
            md::setMember(body, "status", md::stringValue("resolved"));
            md::setMember(body, "recording", md::stringValue(recId));
            if (!boundListing.empty()) md::setMember(body, "bound_to", md::stringValue(boundListing));
            md::setMember(body, "display", std::move(display));
            return domain::PlaylistOccurrenceInput{md::encodeRecord(body)};
        };

        const std::string recYtm = md::TypeId::mint("recording").format();
        const std::string lstYtm = md::TypeId::mint("listing").format();
        const std::string recYt = md::TypeId::mint("recording").format();
        const std::string lstYt = md::TypeId::mint("listing").format();
        const std::string recQobuz = md::TypeId::mint("recording").format();
        const std::string lstQobuz = md::TypeId::mint("listing").format();
        const std::string recAcct = md::TypeId::mint("recording").format();
        const std::string lstAcct = md::TypeId::mint("listing").format();

        domain::AdmitCatalogue batch;
        batch.carrier = md::Carrier::Mhm;
        batch.records = {
            makeRec(recYtm, "Competing YTM"),
            makeListing(lstYtm, "youtube-music", "dQw4w9WgXcQ", "public"),
            makeListingOf(lstYtm, recYtm),
            makeRec(recYt, "Primary Disambiguated YT"),
            makeListing(lstYt, "youtube", "abcdefghijk", "public"),
            makeListingOf(lstYt, recYt),
            makeRec(recQobuz, "Catalogue Only Qobuz"),
            makeListing(lstQobuz, "qobuz", "123456789", "public"),
            makeRec(recAcct, "Account Bound A"),
            makeListing(lstAcct, "youtube-music", "acct-item", "account",
                "example.provider-a/conn-a/video/recording"),
        };
        {
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> committed;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-seed-failures", std::move(batch), {}},
                [&](auto res) { committed = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 5000));
            QVERIFY(committed->has_value());
        }

        insertListingOwner(owner, *corePath, lstAcct, u"example.provider-a"_s, u"conn-a"_s, "acct-item");

        std::string playlistId;
        {
            domain::CreatePlaylist create;
            create.name = "Routing Failure Matrix";
            create.occurrences = {
                makeOccurrence("Competing YTM", recYtm),
                makeOccurrence("Primary Disambiguated YT", recYt, lstYt),
                makeOccurrence("Catalogue Only Qobuz", recQobuz, lstQobuz),
                makeOccurrence("Account Bound A", recAcct, lstAcct),
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> created;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-create-failure-pl", domain::PlaylistCommand{std::move(create)}, {}},
                [&](auto res) { created = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return created.has_value(); }, 5000));
            QVERIFY(created->has_value() && (*created)->playlistId.has_value());
            playlistId = *(*created)->playlistId;
        }

        const QString manifestDir = root.filePath(u"manifests"_s);
        const QString binDir = root.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(manifestDir));
        QVERIFY(QDir().mkpath(binDir));
        const QString dummyExe = binDir + u"/dummy_ext.sh"_s;
        {
            QFile exe(dummyExe);
            QVERIFY(exe.open(QIODevice::WriteOnly));
            exe.write("#!/bin/sh\nexit 0\n");
            exe.close();
            QVERIFY(QFile::setPermissions(dummyExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        auto writeManifest = [&](const QString &extId, QJsonArray caps, QJsonArray services) {
            QJsonObject obj{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId},
                {u"version"_s, u"1.0"_s}, {u"executable"_s, dummyExe}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, std::move(caps)},
                {u"services"_s, std::move(services)},
            };
            QFile f(manifestDir + u"/"_s + extId + u".extension.json"_s);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
            QCOMPARE(f.write(bytes), bytes.size());
        };
        writeManifest(u"example.provider-a"_s, {u"media.resolve"_s}, {u"youtube-music"_s, u"youtube"_s});
        writeManifest(u"example.provider-b"_s, {u"media.resolve"_s}, {u"youtube-music"_s});
        writeManifest(u"example.provider-yt"_s, {u"media.resolve"_s}, {u"youtube"_s});
        writeManifest(u"example.catalogue-only"_s, {u"catalogue"_s}, {u"qobuz"_s});

        SettingsStore settings(root.filePath(u"settings.sqlite"_s));
        QVERIFY(settings.isOpen());
        const auto closeSettings = qScopeGuard([&] {
            if (auto mirror = settings.mirror()) {
                bool stopped = false;
                QObject ctx;
                QObject::connect(mirror.get(), &SettingsMirror::stopped, &ctx, [&] { stopped = true; });
                mirror->stop();
                (void)QTest::qWaitFor([&] { return stopped; }, 5000);
            }
        });

        ExtensionHost::Paths hostPaths;
        hostPaths.manifestDirs = {manifestDir};
        hostPaths.dataRoot = root.filePath(u"ext-data"_s);
        hostPaths.stateRoot = root.filePath(u"ext-state"_s);
        hostPaths.cacheRoot = root.filePath(u"ext-cache"_s);
        hostPaths.outboxPath = root.filePath(u"extensions.sqlite"_s);
        ExtensionHost host(hostPaths, settings);
        const auto closeHost = qScopeGuard([&] {
            bool closed = false;
            host.shutdown(std::chrono::milliseconds(2000), [&](bool) { closed = true; });
            (void)QTest::qWaitFor([&] { return closed; }, 5000);
        });
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }, 5000));

        const StoreFile libFile = StoreFixtureFile::at(root.filePath(u"library.sqlite"_s));
        {
            Database initDb(u"s1-failure-lib-init"_s);
            QVERIFY(initDb.open(libFile.path()));
        }
        LibraryReader::Paths readerPaths{libFile, {}, {}, {}};
        LibraryReader reader(readerPaths, std::make_shared<const domain::CorePath>(*corePath), nullptr);
        const auto closeReader = qScopeGuard([&] {
            bool stopped = false;
            QObject ctx;
            QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
            reader.stop();
            (void)QTest::qWaitFor([&] { return stopped; }, 5000);
        });

        int readRev = 0;
        auto readPlaylist = [&]() -> QVector<PlaylistItem> {
            reader.setServiceRouting(host.serviceRouting());
            QObject ctx;
            std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> res;
            reader.corePlaylists(&ctx, ++readRev, QString::fromStdString(playlistId), true,
                [&](auto r) { res = std::move(r); });
            if (!QTest::qWaitFor([&] { return res.has_value(); }, 5000) || !res->ok() || !res->value) return {};
            const auto &snap = *res->value;
            return snap.playlists.isEmpty() ? QVector<PlaylistItem>{} : snap.items.value(snap.playlists.first().id);
        };

        // Enable catalogue-only extension for qobuz; leave playback providers disabled.
        QVERIFY(host.setEnabled(u"example.catalogue-only"_s, true));
        {
            const auto items = readPlaylist();
            QCOMPARE(items.size(), 4);
            // Disabled provider for youtube-music (no broken URI).
            QCOMPARE(items[0].status, PlaylistItemStatus::Missing);
            QVERIFY(items[0].trackPath.isEmpty());
            QCOMPARE(items[0].routeIssue.kind, ListingRouteFailure::Kind::ExtensionDisabled);
            QCOMPARE(items[0].routeIssue.service, u"youtube-music"_s);
            // Disabled provider for youtube.
            QCOMPARE(items[1].status, PlaylistItemStatus::Missing);
            QVERIFY(items[1].trackPath.isEmpty());
            QCOMPARE(items[1].routeIssue.kind, ListingRouteFailure::Kind::ExtensionDisabled);
            // Catalogue-only qobuz extension never claims playback -> NoProvider.
            QCOMPARE(items[2].status, PlaylistItemStatus::Missing);
            QVERIFY(items[2].trackPath.isEmpty());
            QCOMPARE(items[2].routeIssue.kind, ListingRouteFailure::Kind::NoProvider);
            QCOMPARE(items[2].routeIssue.service, u"qobuz"_s);
            // Account-bound listing owned by disabled example.provider-a -> ExtensionDisabled.
            QCOMPARE(items[3].status, PlaylistItemStatus::Missing);
            QVERIFY(items[3].trackPath.isEmpty());
            QCOMPARE(items[3].routeIssue.kind, ListingRouteFailure::Kind::ExtensionDisabled);
            QCOMPARE(items[3].routeIssue.extensionId, u"example.provider-a"_s);
        }

        // Enable competing providers: provider-a & provider-b both primary for youtube-music -> Ambiguous;
        // provider-yt is unique primary for youtube -> Routed cleanly to provider-yt!
        QVERIFY(host.setEnabled(u"example.provider-a"_s, true));
        QVERIFY(host.setEnabled(u"example.provider-b"_s, true));
        QVERIFY(host.setEnabled(u"example.provider-yt"_s, true));
        {
            const auto items = readPlaylist();
            QCOMPARE(items.size(), 4);
            QCOMPARE(items[0].status, PlaylistItemStatus::Missing);
            QVERIFY(items[0].trackPath.isEmpty());
            QCOMPARE(items[0].routeIssue.kind, ListingRouteFailure::Kind::Ambiguous);
            QCOMPARE(items[0].routeIssue.candidates, (QStringList{u"example.provider-a"_s, u"example.provider-b"_s}));
            QCOMPARE(items[0].routeIssue.message, u"Several enabled extensions provide youtube-music."_s);
            QVERIFY(!items[0].routeIssue.message.contains(u"Extensions settings"_s));
            QCOMPARE(items[1].status, PlaylistItemStatus::Matched);
            QCOMPARE(items[1].trackPath, (MediaRef{u"example.provider-yt"_s, u"abcdefghijk"_s}.toUri()));
            QCOMPARE(items[2].status, PlaylistItemStatus::Missing);
            QCOMPARE(items[2].routeIssue.kind, ListingRouteFailure::Kind::NoProvider);
            QCOMPARE(items[3].status, PlaylistItemStatus::Missing);
            QVERIFY(items[3].trackPath.isEmpty());
            QCOMPARE(items[3].routeIssue.kind, ListingRouteFailure::Kind::AccountNotSignedIn);
            QCOMPARE(items[3].routeIssue.extensionId, u"example.provider-a"_s);
            QCOMPARE(items[3].routeIssue.connectionId, u"conn-a"_s);
        }

        // Operator preference extensions.serviceRoute.<service> disambiguates youtube-music and overrides youtube.
        QSignalSpy routingSpy(&host, &ExtensionHost::serviceRoutingChanged);
        QVERIFY(host.setServiceRoute(u"youtube-music"_s, u"example.provider-b"_s));
        QVERIFY(host.setServiceRoute(u"youtube"_s, u"example.provider-a"_s));
        QCOMPARE(routingSpy.count(), 2);
        {
            const auto items = readPlaylist();
            QCOMPARE(items.size(), 4);
            QCOMPARE(items[0].status, PlaylistItemStatus::Matched);
            QCOMPARE(items[0].trackPath, (MediaRef{u"example.provider-b"_s, u"dQw4w9WgXcQ"_s}.toUri()));
            QCOMPARE(items[1].status, PlaylistItemStatus::Matched);
            QCOMPARE(items[1].trackPath, (MediaRef{u"example.provider-a"_s, u"abcdefghijk"_s}.toUri()));
        }

        // Disabling provider-b leaves provider-a as the sole eligible provider for youtube-music.
        QVERIFY(host.setEnabled(u"example.provider-b"_s, false));
        {
            const auto items = readPlaylist();
            QCOMPARE(items.size(), 4);
            QCOMPARE(items[0].status, PlaylistItemStatus::Matched);
            QCOMPARE(items[0].trackPath, (MediaRef{u"example.provider-a"_s, u"dQw4w9WgXcQ"_s}.toUri()));
        }

        // Disabling provider-a too leaves youtube-music disabled and keeps account listing isolated from provider-yt.
        QVERIFY(host.setEnabled(u"example.provider-a"_s, false));
        {
            const auto items = readPlaylist();
            QCOMPARE(items.size(), 4);
            QCOMPARE(items[0].status, PlaylistItemStatus::Missing);
            QVERIFY(items[0].trackPath.isEmpty());
            QCOMPARE(items[0].routeIssue.kind, ListingRouteFailure::Kind::ExtensionDisabled);
            QCOMPARE(items[3].status, PlaylistItemStatus::Missing);
            QVERIFY(items[3].trackPath.isEmpty());
            QCOMPARE(items[3].routeIssue.kind, ListingRouteFailure::Kind::ExtensionDisabled);
            QCOMPARE(items[3].routeIssue.extensionId, u"example.provider-a"_s);
        }
    }

    void restoredQueueAccountRouting_data()
    {
        QTest::addColumn<QString>("scenario");
        for (const auto *row : {"startup", "append", "play-next", "merge", "radio", "retired-pin", "retired-unbound-pin",
                                "sign-in", "missing-listing", "empty-service"})
            QTest::newRow(row) << QString::fromLatin1(row);
    }

    // The matrix opens a private paired store and helper per scenario to isolate
    // startup and account changes. Its aggregate exceeds one second.
    void restoredQueueAccountRouting()
    {
        QFETCH(QString, scenario);
        exerciseQueueAccountRouting(scenario);
    }

    void waitingQueuePreservesCursor() { exerciseQueueAccountRouting(u"waiting"_s); }
    void startupAccountResume_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::newRow("playing") << u"startup-playing"_s;
        QTest::newRow("paused") << u"startup-paused"_s;
    }

    // Each row restarts a paired runtime with an account read held.
    void startupAccountResume()
    {
        QFETCH(QString, scenario);
        exerciseQueueAccountRouting(scenario);
    }
    void publicListingSwitchesAccounts() { exerciseQueueAccountRouting(u"public-switch"_s); }
    void publicListingStartsDuringLoad() { exerciseQueueAccountRouting(u"startup-public"_s); }
    void publicReportWaitsForDurableStart_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::newRow("playing") << u"startup-report-playing"_s;
        QTest::newRow("paused") << u"startup-report-paused"_s;
    }

    // The two resume modes each restart a runtime and read the committed outbox.
    void publicReportWaitsForDurableStart()
    {
        QFETCH(QString, scenario);
        exerciseQueueAccountRouting(scenario);
    }
    void queueEditKeepsAccountIdentity() { exerciseQueueAccountRouting(u"edit-siblings"_s); }
    void thumbnailRouteIsolation() { exerciseQueueAccountRouting(u"thumbnail"_s); }
    void disabledExtensionRefusesStoredPin() { exerciseQueueAccountRouting(u"disabled"_s); }

    void signedOutPublicListingStopsWithoutAutoStart()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto resetEnv = qScopeGuard([&] {
            if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
        });
        const QString extId = u"example.conniso"_s;
        const QString resolveLog = root.filePath(u"state/extensions/"_s + extId + u"/resolves.jsonl"_s);
        const auto storageReady = [](ExtensionHost &host) {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        };
        const auto connectAccount = [&](ExtensionHost &host) {
            return host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool();
        };
        // Seed signed-out state: enabled connections-capable extension with no active connection.
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        QVERIFY(writeAccountRoutingHelper(root, extId, root.filePath(u"data/extensions"_s),
                                          resolveLog, /*connected=*/true, /*reports=*/false,
                                          /*useStateDirLog=*/true));
        const auto generation = domain::GenerationId::mint();
        const auto profile = StoreGeneration::select().profile();
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(historyPath.has_value());
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto result) { opened = std::move(result); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }));
            QVERIFY(*opened);
            const auto rec = md::TypeId::mint("recording").format();
            const auto lst = md::TypeId::mint("listing").format();
            md::Value rObj{md::Value::Map{}}, lObj{md::Value::Map{}};
            md::setMember(rObj, "id", md::stringValue(rec));
            md::setMember(rObj, "title", md::stringValue("Public Signed Out"));
            md::setMember(lObj, "id", md::stringValue(lst));
            md::setMember(lObj, "service", md::stringValue("youtube-music"));
            md::setMember(lObj, "key", md::stringValue("pub-signed-out"));
            md::setMember(lObj, "scope", md::stringValue("public"));
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {{md::RecordKind::Recording, md::encodeRecord(rObj)},
                             {md::RecordKind::Listing, md::encodeRecord(lObj)}};
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"f1-admit", std::move(batch), {}}, [&](auto r) { res = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

            md::Value occ{md::Value::Map{}}, disp{md::Value::Map{}};
            md::setMember(disp, "title", md::stringValue("Public Signed Out"));
            md::setMember(occ, "display", std::move(disp));
            md::setMember(occ, "recording", md::stringValue(rec));
            md::setMember(occ, "bound_to", md::stringValue(lst));
            md::setMember(occ, "status", md::stringValue("resolved"));
            domain::ReplaceCurrentQueue rq{
                {.key = "queue:f1", .name = "", .currentIndex = 0, .playNextIndex = 1, .sourceKind = "queue"},
                {{{}, {md::encodeRecord(occ)}, {}}}};
            res.reset();
            QVERIFY(owner.submit(nullptr, {"f1-q", domain::QueueCommand{rq}, {}}, [&](auto r) { res = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
        QVERIFY(host.setEnabled(extId, true));
        QCOMPARE(host.serviceRouting()->connectionStorage(), ServiceRoutingTable::ConnectionStorage::Loaded);
        QVERIFY(host.activeConnectionId(extId).isEmpty());
        QCOMPARE(player.queue().size(), 1);

        const auto route = host.serviceRouting()->routeTrack(player.queue().first());
        QCOMPARE(route.status, ServiceRouteResult::Status::AccountNotSignedIn);
        QVERIFY(host.serviceRouting()->playbackWaitReason(player.queue().first(), route).isEmpty());

        QSignalSpy blocked(&player, &PlayerCore::trackStartBlocked);
        QSignalSpy skipped(&player, &PlayerCore::trackStartSkipped);
        player.playAt(0, true, false, true);
        QCOMPARE(blocked.count(), 1);
        QCOMPARE(skipped.count(), 0);
        QVERIFY(!player.hasPendingServiceResolution());
        QCOMPARE(runtime.core().backend()->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(player.queueIndex(), 0);
        QCOMPARE(player.playNextInsertIndex(), 1);

        // Signing in later must not auto-start a row the player stopped on.
        QVERIFY(connectAccount(host));
        QVERIFY(QTest::qWaitFor([&] { return !host.activeConnectionId(extId).isEmpty(); }));
        QCoreApplication::processEvents();
        QCOMPARE(runtime.core().backend()->state(), PlaybackBackend::State::Stopped);
        QVERIFY(readFile(resolveLog).isEmpty());
        QVERIFY(runtime.shutdown());
    }

    void reroutedPublicListingLeaseArtworkReportAndSnapshots()
    {
        const auto installMiniHelper = [](const QString &manifestDir, const QString &binDir,
                                          const QString &extId, const QString &wavPath,
                                          const QStringList &caps) -> bool {
            if (!QDir().mkpath(manifestDir) || !QDir().mkpath(binDir)) return false;
            const QString scriptPath = QDir(binDir).filePath(extId + u".py"_s);
            const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": %2, "version": "1.0"}, "capabilities": msg["granted"]})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "request":
        if msg.get("method") == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {"handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                             "artwork": {"ref": "cover-1", "w": 64, "h": 64}}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
          QString::fromUtf8(QJsonDocument(QJsonArray{extId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
            QFile py(scriptPath);
            if (!py.open(QIODevice::WriteOnly)) return false;
            py.write(script);
            py.close();
            if (!QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
            QJsonArray capArr;
            for (const auto &c : caps) capArr.append(c);
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, scriptPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, capArr}, {u"services"_s, QJsonArray{u"youtube-music"_s}},
            };
            QFile mf(QDir(manifestDir).filePath(extId + u".extension.json"_s));
            if (!mf.open(QIODevice::WriteOnly)) return false;
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
            return true;
        };

        // Part A: Hintless bound public listing hydrated while provider disabled, then enabled, played, disabled.
        {
            QTemporaryDir root;
            QVERIFY(root.isValid());
            const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
            const auto resetEnv = qScopeGuard([&] {
                if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
                else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
            });
            qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
            const QString wav = root.filePath(u"s.wav"_s);
            {
                QFile f(wav);
                QVERIFY(f.open(QIODevice::WriteOnly));
                f.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
            }
            const QString ext1 = u"example.r7f2a"_s;
            QVERIFY(installMiniHelper(root.filePath(u"data/extensions"_s), root.filePath(u"bin"_s),
                                      ext1, wav, {u"media.resolve"_s, u"resource.fetch"_s, u"playback.report"_s}));

            const auto generation = domain::GenerationId::mint();
            const auto historyPath = domain::HistoryPath::checked(StoreGeneration::select().profile(), generation);
            QVERIFY(historyPath.has_value());
            QString savedId;
            {
                std::optional<domain::CoreResult<void>> opened;
                domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                    [&](auto r) { opened = std::move(r); });
                QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
                const auto rec = md::TypeId::mint("recording").format();
                const auto lst = md::TypeId::mint("listing").format();
                md::Value rObj{md::Value::Map{}}, lObj{md::Value::Map{}};
                md::setMember(rObj, "id", md::stringValue(rec));
                md::setMember(rObj, "title", md::stringValue("Hintless Public"));
                md::setMember(lObj, "id", md::stringValue(lst));
                md::setMember(lObj, "service", md::stringValue("youtube-music"));
                md::setMember(lObj, "key", md::stringValue("hintless-key"));
                md::setMember(lObj, "scope", md::stringValue("public"));
                domain::AdmitCatalogue batch;
                batch.carrier = md::Carrier::Mhm;
                batch.records = {{md::RecordKind::Recording, md::encodeRecord(rObj)},
                                 {md::RecordKind::Listing, md::encodeRecord(lObj)}};
                std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
                QVERIFY(owner.submit(nullptr, domain::CoreCommand{"f2a-admit", std::move(batch), {}}, [&](auto r) { res = std::move(r); }));
                QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

                md::Value occ{md::Value::Map{}}, disp{md::Value::Map{}};
                md::setMember(disp, "title", md::stringValue("Hintless Public"));
                md::setMember(occ, "display", std::move(disp));
                md::setMember(occ, "recording", md::stringValue(rec));
                md::setMember(occ, "bound_to", md::stringValue(lst));
                md::setMember(occ, "status", md::stringValue("resolved"));
                const auto encOcc = md::encodeRecord(occ);
                domain::ReplaceCurrentQueue rq{
                    {.key = "queue:f2a", .name = "", .currentIndex = 0, .playNextIndex = 1, .sourceKind = "queue"},
                    {{{}, encOcc, {}}}};
                res.reset();
                QVERIFY(owner.submit(nullptr, {"f2a-q", domain::QueueCommand{rq}, {}}, [&](auto r) { res = std::move(r); }));
                QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

                domain::SaveNamedQueue sq{
                    {.key = "queue:f2a-saved", .name = "Saved Hintless", .currentIndex = 0, .playNextIndex = 1, .sourceKind = "queue"},
                    {{{}, encOcc, {}}}};
                res.reset();
                QVERIFY(owner.submit(nullptr, {"f2a-sq", domain::QueueCommand{sq}, {}}, [&](auto r) { res = std::move(r); }));
                QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res && (*res)->playlistId);
                savedId = QString::fromStdString(*(*res)->playlistId);
                bool closed = false;
                owner.close([&] { closed = true; });
                QVERIFY(QTest::qWaitFor([&] { return closed; }));
            }

            RuntimeFixture runtime;
            QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
            auto &host = *runtime.core().extensionHost();
            auto &player = *runtime.core().player();
            auto *queue = runtime.core().queueSession();
            QVERIFY(QTest::qWaitFor([&] {
                return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
            }));
            QVERIFY(player.queue().first().path.startsWith(u"queue-occurrence:"_s));
            const auto snapBefore = queue->queueSnapshotByKey(savedId);
            QVERIFY(snapBefore.value(u"tracks"_s).toArray().first().toObject().value(u"path"_s).toString()
                        .startsWith(u"queue-occurrence:"_s));

            QVERIFY(host.setEnabled(ext1, true));
            const auto snapAfter = queue->queueSnapshotByKey(savedId);
            QCOMPARE(snapAfter.value(u"tracks"_s).toArray().first().toObject().value(u"path"_s).toString(),
                     (MediaRef{ext1, u"hintless-key"_s}.toUri()));

            player.playAt(0, true, false, true);
            QVERIFY(QTest::qWaitFor([&] { return runtime.core().backend()->state() == PlaybackBackend::State::Playing; }));
            QVERIFY(player.currentServiceArtworkSource() != nullptr);
            QVERIFY(player.admittedReportScope(player.currentTrack()).has_value());

            QVERIFY(host.setEnabled(ext1, false, /*acknowledgeBacklog=*/true));
            QCOMPARE(runtime.core().backend()->state(), PlaybackBackend::State::Stopped);
            QVERIFY(runtime.shutdown());
        }

        // Part B: Preferred provider switch ext1 -> ext2: disabling inactive ext1 keeps ext2 playing,
        //         disabling active ext2 stops playback immediately.
        {
            QTemporaryDir root;
            QVERIFY(root.isValid());
            const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
            const auto resetEnv = qScopeGuard([&] {
                if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
                else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
            });
            qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
            const QString wav = root.filePath(u"s.wav"_s);
            {
                QFile f(wav);
                QVERIFY(f.open(QIODevice::WriteOnly));
                f.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
            }
            const QString ext1 = u"example.r7f2b1"_s;
            const QString ext2 = u"example.r7f2b2"_s;
            QVERIFY(installMiniHelper(root.filePath(u"data/extensions"_s), root.filePath(u"bin"_s),
                                      ext1, wav, {u"media.resolve"_s, u"resource.fetch"_s}));
            QVERIFY(installMiniHelper(root.filePath(u"data/extensions"_s), root.filePath(u"bin"_s),
                                      ext2, wav, {u"media.resolve"_s, u"resource.fetch"_s}));

            const auto generation = domain::GenerationId::mint();
            const auto historyPath = domain::HistoryPath::checked(StoreGeneration::select().profile(), generation);
            QVERIFY(historyPath.has_value());
            {
                std::optional<domain::CoreResult<void>> opened;
                domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                    [&](auto r) { opened = std::move(r); });
                QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
                const auto rec = md::TypeId::mint("recording").format();
                const auto lst = md::TypeId::mint("listing").format();
                md::Value rObj{md::Value::Map{}}, lObj{md::Value::Map{}};
                md::setMember(rObj, "id", md::stringValue(rec));
                md::setMember(rObj, "title", md::stringValue("Rerouted Public"));
                md::setMember(lObj, "id", md::stringValue(lst));
                md::setMember(lObj, "service", md::stringValue("youtube-music"));
                md::setMember(lObj, "key", md::stringValue("shared-pub"));
                md::setMember(lObj, "scope", md::stringValue("public"));
                domain::AdmitCatalogue batch;
                batch.carrier = md::Carrier::Mhm;
                batch.records = {{md::RecordKind::Recording, md::encodeRecord(rObj)},
                                 {md::RecordKind::Listing, md::encodeRecord(lObj)}};
                std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
                QVERIFY(owner.submit(nullptr, domain::CoreCommand{"f2b-admit", std::move(batch), {}}, [&](auto r) { res = std::move(r); }));
                QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

                md::Value occ{md::Value::Map{}}, disp{md::Value::Map{}}, hints{md::Value::Map{}};
                md::setMember(disp, "title", md::stringValue("Rerouted Public"));
                md::setMember(occ, "display", std::move(disp));
                md::setMember(occ, "recording", md::stringValue(rec));
                md::setMember(occ, "bound_to", md::stringValue(lst));
                md::setMember(occ, "status", md::stringValue("resolved"));
                md::setMember(hints, "media_uri", md::stringValue((MediaRef{ext1, u"shared-pub"_s}.toUri()).toStdString()));
                domain::ReplaceCurrentQueue rq{
                    {.key = "queue:f2b", .name = "", .currentIndex = 0, .playNextIndex = 1, .sourceKind = "queue"},
                    {{{}, {md::encodeRecord(occ)}, md::encodeRecord(hints)}}};
                res.reset();
                QVERIFY(owner.submit(nullptr, {"f2b-q", domain::QueueCommand{rq}, {}}, [&](auto r) { res = std::move(r); }));
                QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);
                bool closed = false;
                owner.close([&] { closed = true; });
                QVERIFY(QTest::qWaitFor([&] { return closed; }));
            }

            RuntimeFixture runtime;
            QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
            auto &host = *runtime.core().extensionHost();
            auto &player = *runtime.core().player();
            QVERIFY(QTest::qWaitFor([&] {
                return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
            }));
            QVERIFY(host.setEnabled(ext1, true));
            QVERIFY(host.setEnabled(ext2, true));
            QVERIFY(host.setServiceRoute(u"youtube-music"_s, ext2));
            QCOMPARE(player.queue().first().path, (MediaRef{ext1, u"shared-pub"_s}.toUri()));

            player.playAt(0, true, false, true);
            QVERIFY(QTest::qWaitFor([&] { return runtime.core().backend()->state() == PlaybackBackend::State::Playing; }));
            QCOMPARE(player.activeSource().extensionId, ext2);
            QVERIFY(player.currentServiceArtworkSource() != nullptr);

            // Disabling inactive hint provider ext1 must NOT stop ext2 playback.
            QVERIFY(host.setEnabled(ext1, false, true));
            QCOMPARE(runtime.core().backend()->state(), PlaybackBackend::State::Playing);
            // Disabling active provider ext2 MUST stop playback immediately.
            QVERIFY(host.setEnabled(ext2, false, true));
            QCOMPARE(runtime.core().backend()->state(), PlaybackBackend::State::Stopped);
            QVERIFY(runtime.shutdown());
        }
    }

    void resolveFailedRecordsRoutedConnection()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto resetEnv = qScopeGuard([&] {
            if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
        });
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        const QString extId = u"example.r7f4"_s;
        const QString extDir = root.filePath(u"data/extensions"_s);
        const QString binDir = root.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString scriptPath = QDir(binDir).filePath(u"r7f4.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys
next_req = 1
pending = {}
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
def open_acct(acct, on_req=None):
    global next_req
    rid = next_req; next_req += 1
    if on_req is not None: pending[rid] = on_req
    emit({"type": "request", "id": rid, "method": "connections.open",
          "params": {"account": acct, "name": f"Acct {acct}"}, "deadline_ms": 4000})
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.r7f4", "version": "1.0"}, "capabilities": msg["granted"]})
        open_acct("acct-A")
    elif t == "reply":
        rid = msg.get("id")
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "actions"):
                emit({"type": "notify", "name": "status", "data": {**binding, "capability": cap, "state": "ready"}})
        if rid in pending:
            caller = pending.pop(rid)
            emit({"type": "reply", "id": caller, "result": {**binding, "kind": "message", "text": "ok"}})
    elif t == "request":
        m = msg.get("method", "")
        p = msg.get("params") or {}
        if m == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "error": {**binding, "code": "upstream_error", "message": "failed upstream"}})
        elif m == "actions.invoke" and p.get("action") == "switch":
            open_acct((p.get("input") or {}).get("account", "acct-B"), on_req=msg["id"])
        else:
            emit({"type": "reply", "id": msg["id"], "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile py(scriptPath);
            QVERIFY(py.open(QIODevice::WriteOnly));
            py.write(script);
            py.close();
            QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"R7F4"_s}, {u"version"_s, u"1.0"_s},
            {u"executable"_s, scriptPath}, {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s, u"playback.report"_s, u"actions"_s}},
            {u"services"_s, QJsonArray{u"youtube-music"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"switch"_s}, {u"label"_s, u"Switch"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s},
            }}},
        };
        {
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto generation = domain::GenerationId::mint();
        const auto historyPath = domain::HistoryPath::checked(StoreGeneration::select().profile(), generation);
        QVERIFY(historyPath.has_value());
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY(host.setEnabled(extId, true));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        const auto rotate = [&](const QString &acct, const QString &from) -> QString {
            std::optional<Async::Result<ActionResult>> r;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, acct}}, [&](auto rep) { r = std::move(rep); });
            if (!QTest::qWaitFor([&] {
                    const auto cur = host.activeConnectionId(extId);
                    const auto ext = host.serviceRouting()->extension(extId);
                    return r && !cur.isEmpty() && cur != from && ext && ext->activeConnectionId == cur;
                })) return {};
            return host.activeConnectionId(extId);
        };
        const QString connB = rotate(u"acct-B"_s, connA);
        QVERIFY(!connB.isEmpty());
        const QString connA2 = rotate(u"acct-A"_s, connB);
        QVERIFY(!connA2.isEmpty() && connA2 != connA);

        const TrackListingIdentity acctIdentity{
            .service = u"youtube-music"_s,
            .key = u"fail-me"_s,
            .ownerExtension = extId,
            .ownerAccount = connA,
            .instance = extId + u"/"_s + connA + u"/recording/recording"_s,
            .accountScoped = true,
        };
        Track hintless;
        hintless.path = u"queue-occurrence:r7f4-hintless"_s;
        hintless.title = u"Fail Hintless"_s;
        hintless.extensionListing = acctIdentity;

        Track rotatedHint;
        rotatedHint.path = MediaRef{extId, u"fail-me"_s}.toUri();
        rotatedHint.title = u"Fail Rotated"_s;
        rotatedHint.extensionConnectionId = connA;
        rotatedHint.extensionListing = acctIdentity;

        QSignalSpy skipped(&player, &PlayerCore::trackStartSkipped);
        player.resetQueue({hintless, rotatedHint}, 0, 1);
        player.playAt(0, true, false, true);
        QVERIFY(QTest::qWaitFor([&] { return skipped.count() >= 2; }));

        struct OutboxRow {
            QString colConn;
            QJsonObject payload;
        };
        const auto readEvents = [&]() {
            QVector<OutboxRow> rows;
            sqlite3 *db = nullptr;
            const auto dbPath = root.filePath(u"state/extensions.sqlite"_s).toUtf8();
            if (sqlite3_open_v2(dbPath.constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) return rows;
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT connection_id, payload FROM events WHERE extension_id=?1 ORDER BY seq",
                                   -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, extId.toUtf8().constData(), -1, SQLITE_TRANSIENT);
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char *c = reinterpret_cast<const char *>(sqlite3_column_text(st, 0));
                    const char *p = reinterpret_cast<const char *>(sqlite3_column_text(st, 1));
                    rows.push_back({c ? QString::fromUtf8(c) : QString{},
                                    p ? QJsonDocument::fromJson(QByteArray(p)).object() : QJsonObject{}});
                }
            }
            sqlite3_finalize(st);
            sqlite3_close(db);
            return rows;
        };

        QVector<OutboxRow> events;
        QVERIFY(QTest::qWaitFor([&] {
            events = readEvents();
            return events.size() >= 2;
        }));
        for (int i = 0; i < 2; ++i) {
            QCOMPARE(events.at(i).payload.value(u"reason"_s).toString(), u"resolve_failed"_s);
            QCOMPARE(events.at(i).payload.value(u"item"_s).toString(), u"fail-me"_s);
            QCOMPARE(events.at(i).colConn, connA2);
            QCOMPARE(events.at(i).payload.value(u"connection"_s).toString(), connA2);
        }
        QVERIFY(runtime.shutdown());
    }

    void publicListingsNeverStampedWithConnectionId()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto resetEnv = qScopeGuard([&] {
            if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
        });
        const QString extId = u"example.conniso"_s;
        const QString resolveLog = root.filePath(u"state/extensions/"_s + extId + u"/resolves.jsonl"_s);
        const auto storageReady = [](ExtensionHost &host) {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        };
        const auto connectAccount = [&](ExtensionHost &host) {
            return host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool();
        };

        if (!m_seededConnectedTemplate.valid()) {
            // Trigger template build via a minimal setup if this slot runs standalone.
            qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
            QVERIFY(writeAccountRoutingHelper(root, extId, root.filePath(u"data/extensions"_s),
                                              resolveLog, true, false, true));
        }
        std::optional<domain::GenerationId> generationOpt;
        QString connA;
        if (m_seededConnectedTemplate.valid()) {
            QVERIFY(copyDirContents(m_seededConnectedTemplate.root->path(), root.path()));
            qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
            generationOpt = m_seededConnectedTemplate.generation;
            connA = m_seededConnectedTemplate.connA;
        } else {
            generationOpt = domain::GenerationId::mint();
            const auto historyPath = domain::HistoryPath::checked(StoreGeneration::select().profile(), *generationOpt);
            QVERIFY(historyPath.has_value());
            {
                std::optional<domain::CoreResult<void>> opened;
                domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                    [&](auto r) { opened = std::move(r); });
                QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
                bool closed = false;
                owner.close([&] { closed = true; });
                QVERIFY(QTest::qWaitFor([&] { return closed; }));
            }
            RuntimeFixture seed;
            QVERIFY2(seed.start({}, 10000, &*generationOpt), qPrintable(seed.startupError()));
            auto &host = *seed.core().extensionHost();
            QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
            QVERIFY(host.setEnabled(extId, true));
            QVERIFY(connectAccount(host));
            QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));
            QVERIFY(seed.shutdown());
        }
        const auto generation = *generationOpt;
        const auto historyPath = domain::HistoryPath::checked(StoreGeneration::select().profile(), generation);
        QVERIFY(historyPath.has_value());

        const auto recPub = md::TypeId::mint("recording").format();
        const auto lstPub = md::TypeId::mint("listing").format();
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
            md::Value rObj{md::Value::Map{}}, lObj{md::Value::Map{}};
            md::setMember(rObj, "id", md::stringValue(recPub));
            md::setMember(rObj, "title", md::stringValue("Public Track"));
            md::setMember(lObj, "id", md::stringValue(lstPub));
            md::setMember(lObj, "service", md::stringValue("youtube-music"));
            md::setMember(lObj, "key", md::stringValue("pub-f6"));
            md::setMember(lObj, "scope", md::stringValue("public"));
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {{md::RecordKind::Recording, md::encodeRecord(rObj)},
                             {md::RecordKind::Listing, md::encodeRecord(lObj)}};
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"f6-admit", std::move(batch), {}}, [&](auto r) { res = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
        QVERIFY(connectAccount(host));
        QVERIFY(QTest::qWaitFor([&] { return host.activeConnectionId(extId) == connA; }));

        // (a) Playing an unhydrated public listing track (extensionListing unset, extensionListingId set)
        //     must never stamp extensionConnectionId.
        Track unhydrated;
        unhydrated.path = MediaRef{extId, u"pub-f6"_s}.toUri();
        unhydrated.title = u"Public Track"_s;
        unhydrated.extensionListingId = QString::fromStdString(lstPub);
        player.resetQueue({unhydrated}, 0, 1);
        player.playAt(0, true, false, false);
        QVERIFY(QTest::qWaitFor([&] { return runtime.core().backend()->state() == PlaybackBackend::State::Playing; }));
        QVERIFY(player.queue().first().extensionConnectionId.isEmpty());
        QVERIFY(player.currentTrack().extensionConnectionId.isEmpty());
        player.stop();

        // (b) Hydrating the unhydrated public listing resolves it as public and stays unpinned.
        QVector<Track> batch{unhydrated};
        batch.first().extensionConnectionId = connA; // Even if a stale pin hint existed, public hydration strips it.
        runtime.core().hydrateExtensionTracks(batch);
        QVERIFY(batch.first().extensionListing.has_value());
        QVERIFY(!batch.first().extensionListing->accountScoped);
        QVERIFY(batch.first().extensionConnectionId.isEmpty());

        // (c) QueueSession::beginExtensionEnqueue/finishExtensionEnqueue projects a public listing
        //     as hydrated public with empty extensionConnectionId.
        {
            player.clearAll();
            auto finish = runtime.core().queueSession()->beginExtensionEnqueue(/*playNext=*/false);
            domain::CoreCommandOutcome fakeOutcome;
            fakeOutcome.createdCurrentQueue = true;
            fakeOutcome.committedQueueKey = "queue:f6-enq";
            md::Value occ{md::Value::Map{}}, disp{md::Value::Map{}}, hints{md::Value::Map{}};
            md::setMember(occ, "id", md::stringValue(md::TypeId::mint("occurrence").format()));
            md::setMember(disp, "title", md::stringValue("Enqueued Public"));
            md::setMember(occ, "display", std::move(disp));
            md::setMember(occ, "recording", md::stringValue(recPub));
            md::setMember(occ, "bound_to", md::stringValue(lstPub));
            md::setMember(occ, "status", md::stringValue("resolved"));
            md::setMember(hints, "media_uri", md::stringValue((MediaRef{extId, u"pub-f6"_s}.toUri()).toStdString()));
            md::setMember(hints, "extension_connection", md::stringValue(connA.toStdString()));
            fakeOutcome.committedQueueAppend.push_back({md::encodeRecord(occ), 0, md::encodeRecord(hints)});
            finish(&fakeOutcome);
            QCOMPARE(player.queue().size(), 1);
            QVERIFY(player.queue().first().extensionListing.has_value());
            QVERIFY(!player.queue().first().extensionListing->accountScoped);
            QVERIFY(player.queue().first().extensionConnectionId.isEmpty());
        }
        QVERIFY(runtime.shutdown());
    }

    void catalogueOnlyExtensionActionWithListingAndPlaylistPin()
    {
        // Part A: routeTrack(..., ExtensionAction) honours catalogue-only enabled extensions
        //         even when track.extensionListing is populated, while still enforcing account ownership.
        const QString extId = u"example.catonly"_s;
        const QString connA = u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s;
        const QString acctA = u"acct-a-hash"_s;
        ExtensionRouteEntry entry;
        entry.id = extId;
        entry.name = u"Catalogue Only"_s;
        entry.valid = true;
        entry.enabled = true;
        entry.declaresMediaResolve = false;
        entry.grantedMediaResolve = false;
        entry.usesConnections = true;
        entry.services = {u"youtube-music"_s};
        entry.activeConnectionId = connA;
        entry.activeAccountId = acctA;
        entry.activeAccountConnectionIds = {connA};
        entry.accountPinsByConnection.insert(connA, acctA);

        const auto table = ServiceRoutingTable::build({entry}, {}, ServiceRoutingTable::ConnectionStorage::Loaded);

        Track pubTrack;
        pubTrack.path = u"queue-occurrence:cat-pub"_s;
        pubTrack.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"pub-item"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        QCOMPARE(table->routeTrack(pubTrack, ServiceRoutingTable::TrackUse::Playback).status,
                 ServiceRouteResult::Status::NoProvider);
        const auto pubAction = table->routeTrack(pubTrack, ServiceRoutingTable::TrackUse::ExtensionAction);
        QCOMPARE(pubAction.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(pubAction.extensionId, extId);
        QCOMPARE(pubAction.uri, (MediaRef{extId, u"pub-item"_s}.toUri()));

        Track ownedAcct;
        ownedAcct.path = u"queue-occurrence:cat-acct-a"_s;
        ownedAcct.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"priv-a"_s,
            .ownerExtension = extId, .ownerAccount = connA,
            .instance = extId + u"/"_s + connA + u"/recording/recording"_s, .accountScoped = true,
        };
        QCOMPARE(table->routeTrack(ownedAcct, ServiceRoutingTable::TrackUse::Playback).status,
                 ServiceRouteResult::Status::NoProvider);
        const auto acctAction = table->routeTrack(ownedAcct, ServiceRoutingTable::TrackUse::ExtensionAction);
        QCOMPARE(acctAction.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(acctAction.extensionId, extId);
        QCOMPARE(acctAction.connectionId, connA);

        Track otherAcct;
        otherAcct.path = u"queue-occurrence:cat-acct-b"_s;
        otherAcct.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"priv-b"_s,
            .ownerExtension = extId, .ownerAccount = u"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"_s,
            .instance = extId + u"/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb/recording/recording"_s, .accountScoped = true,
        };
        QCOMPARE(table->routeTrack(otherAcct, ServiceRoutingTable::TrackUse::ExtensionAction).status,
                 ServiceRouteResult::Status::AccountNotSignedIn);
    }

    void rotatedQueueOwnershipPublicBackfillAndMirrorGuard()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto resetEnv = qScopeGuard([&] {
            if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
        });
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());

        const QString extId = u"example.r7f8"_s;
        const QString extDir = root.filePath(u"data/extensions"_s);
        const QString binDir = root.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString scriptPath = QDir(binDir).filePath(u"r7f8.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys
next_req = 1
pending_switch = {}
pending_read = {}
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
def open_acct(acct, on_req=None):
    global next_req
    rid = next_req; next_req += 1
    if on_req is not None: pending_switch[rid] = on_req
    emit({"type": "request", "id": rid, "method": "connections.open",
          "params": {"account": acct, "name": f"Acct {acct}"}, "deadline_ms": 4000})
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.r7f8", "version": "1.0"}, "capabilities": msg["granted"]})
        open_acct("acct-A")
    elif t == "reply":
        rid = msg.get("id")
        if "result" in msg and "connection" in msg["result"] and rid not in pending_read:
            binding = msg["result"]
            for cap in ("catalogue", "actions", "library.read"):
                emit({"type": "notify", "name": "status", "data": {**binding, "capability": cap, "state": "ready"}})
        if rid in pending_switch:
            caller = pending_switch.pop(rid)
            emit({"type": "reply", "id": caller, "result": {**binding, "kind": "message", "text": "ok"}})
        elif rid in pending_read:
            caller = pending_read.pop(rid)
            items = (msg.get("result") or {}).get("items") or []
            emit({"type": "reply", "id": caller,
                  "result": {**binding, "kind": "message", "text": json.dumps(items)}})
    elif t == "request":
        m = msg.get("method", "")
        p = msg.get("params") or {}
        if m == "actions.invoke" and p.get("action") == "switch":
            open_acct((p.get("input") or {}).get("account", "acct-B"), on_req=msg["id"])
        elif m == "actions.invoke" and p.get("action") == "read-queue":
            rid = next_req; next_req += 1
            pending_read[rid] = msg["id"]
            emit({"type": "request", "id": rid, "method": "library.read",
                  "params": {**binding, "query": "queue-occurrences", "limit": 50}, "deadline_ms": 4000})
        elif m == "catalogue.detail":
            ref = p.get("ref") or {}
            key = ref.get("key", "")
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "item": {
                      "ref": ref, "subject_kind": "recording", "scope": "public",
                      "listing": {"service": "youtube-music", "item": "video", "key": key,
                                  "scope": "public", "playable": True,
                                  "identifiers": [f"youtube/video:{key}"]},
                      "fields": {"title": "Public Song", "released": "2024", "duration_ms": 180000},
                      "artwork": {"ref": "pub-cover"},
                  }}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile py(scriptPath);
            QVERIFY(py.open(QIODevice::WriteOnly));
            py.write(script);
            py.close();
            QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"R7F8"_s}, {u"version"_s, u"1.0"_s},
            {u"executable"_s, scriptPath}, {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"actions"_s, u"library.read"_s}},
            {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
            }},
            {u"actions"_s, QJsonArray{
                QJsonObject{{u"id"_s, u"switch"_s}, {u"label"_s, u"Switch"_s},
                    {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}},
                QJsonObject{{u"id"_s, u"read-queue"_s}, {u"label"_s, u"Read Queue"_s},
                    {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
            }},
        };
        {
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto generation = domain::GenerationId::mint();
        const auto profile = StoreGeneration::select().profile();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        QString connA;
        {
            RuntimeFixture seed;
            QVERIFY2(seed.start({}, 10000, &generation), qPrintable(seed.startupError()));
            auto &seedHost = *seed.core().extensionHost();
            QVERIFY(QTest::qWaitFor([&] {
                return seedHost.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
            }));
            QVERIFY(seedHost.setEnabled(extId, true));
            QVERIFY(seedHost.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
            QVERIFY(QTest::qWaitFor([&] { connA = seedHost.activeConnectionId(extId); return !connA.isEmpty(); }));
            QVERIFY(seed.shutdown());
        }

        // Admit an Account A listing (owned by connA) + connection record in CoreStore, plus a public listing.
        const auto recA = md::TypeId::mint("recording").format();
        const auto lstA = md::TypeId::mint("listing").format();
        const auto recPub = md::TypeId::mint("recording").format();
        const auto lstPub = md::TypeId::mint("listing").format();
        const auto connCore = md::TypeId::mint("connection").format();
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
            md::Value rA{md::Value::Map{}}, lA{md::Value::Map{}}, rP{md::Value::Map{}}, lP{md::Value::Map{}}, cObj{md::Value::Map{}};
            md::setMember(rA, "id", md::stringValue(recA));
            md::setMember(rA, "title", md::stringValue("Private A"));
            md::setMember(lA, "id", md::stringValue(lstA));
            md::setMember(lA, "service", md::stringValue("youtube-music"));
            md::setMember(lA, "key", md::stringValue("priv-a"));
            md::setMember(lA, "scope", md::stringValue("account"));
            md::setMember(lA, "instance", md::stringValue((extId + u"/"_s + connA + u"/recording/recording"_s).toStdString()));
            md::setMember(rP, "id", md::stringValue(recPub));
            md::setMember(rP, "title", md::stringValue("Public Song"));
            md::setMember(lP, "id", md::stringValue(lstPub));
            md::setMember(lP, "service", md::stringValue("youtube-music"));
            md::setMember(lP, "key", md::stringValue("PubBackf123"));
            md::setMember(lP, "scope", md::stringValue("public"));
            md::setMember(cObj, "id", md::stringValue(connCore));
            md::setMember(cObj, "service", md::stringValue("youtube-music"));
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {
                {md::RecordKind::Recording, md::encodeRecord(rA)},
                {md::RecordKind::Listing, md::encodeRecord(lA)},
                {md::RecordKind::Recording, md::encodeRecord(rP)},
                {md::RecordKind::Listing, md::encodeRecord(lP)},
                {md::RecordKind::Connection, md::encodeRecord(cObj)},
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> admitted;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"f8-admit", std::move(batch), {}},
                [&](auto r) { admitted = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }) && *admitted);
            insertListingOwner(owner, *corePath, lstA, extId, connA, "priv-a");
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connInitial;
        QVERIFY(QTest::qWaitFor([&] {
            connInitial = host.activeConnectionId(extId);
            return !connInitial.isEmpty();
        }));

        // Seed queue with Account A row carrying retired connA, plus a public listing row.
        Track acctRow;
        acctRow.path = MediaRef{extId, u"priv-a"_s}.toUri();
        acctRow.title = u"Private A"_s;
        acctRow.extensionConnectionId = connA;
        acctRow.extensionListingId = QString::fromStdString(lstA);
        acctRow.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"priv-a"_s,
            .ownerExtension = extId, .ownerAccount = connA,
            .instance = extId + u"/"_s + connA + u"/recording/recording"_s, .accountScoped = true,
        };

        Track pubRow;
        pubRow.path = MediaRef{extId, u"PubBackf123"_s}.toUri();
        pubRow.title = u"Public Song"_s;
        pubRow.extensionListingId = QString::fromStdString(lstPub);
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"PubBackf123"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };

        player.resetQueue({acctRow, pubRow}, 0, 1);
        bool flushed = false;
        runtime.core().queueSession()->flushCoreQueue([&](bool ok) { flushed = ok; });
        QVERIFY(QTest::qWaitFor([&] { return flushed; }));

        const auto rotate = [&](const QString &acct, const QString &from) -> QString {
            std::optional<Async::Result<ActionResult>> r;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, acct}}, [&](auto rep) { r = std::move(rep); });
            if (!QTest::qWaitFor([&] {
                    const auto cur = host.activeConnectionId(extId);
                    const auto ext = host.serviceRouting()->extension(extId);
                    return r && !cur.isEmpty() && cur != from && ext && ext->activeConnectionId == cur;
                })) return {};
            return host.activeConnectionId(extId);
        };
        const auto readQueueOccurrences = [&]() -> std::optional<QJsonArray> {
            std::optional<Async::Result<ActionResult>> r;
            host.invokeAction(extId, u"read-queue"_s, {}, [&](auto rep) { r = std::move(rep); });
            if (!QTest::qWaitFor([&] { return r.has_value(); }) || !r->ok()) return std::nullopt;
            return QJsonDocument::fromJson(r->value->message.toUtf8()).array();
        };

        // (a) Under Account B, Account A's private occurrence is hidden while the public youtube-music
        //     listing stays visible via manifest services; after rotating back to A (connA2), both
        //     the retired connA occurrence and the public listing are visible.
        const QString connB = rotate(u"acct-B"_s, connInitial);
        QVERIFY(!connB.isEmpty());
        const auto underB = readQueueOccurrences();
        QVERIFY(underB.has_value());
        QCOMPARE(underB->size(), 1);
        QCOMPARE(underB->first().toObject().value(u"listing"_s).toString(), QString::fromStdString(lstPub));

        const QString connA2 = rotate(u"acct-A"_s, connB);
        QVERIFY(!connA2.isEmpty() && connA2 != connA);
        const auto underA2 = readQueueOccurrences();
        QVERIFY(underA2.has_value());
        QCOMPARE(underA2->size(), 2);
        QSet<QString> listingsA2;
        for (const auto &v : *underA2) listingsA2.insert(v.toObject().value(u"listing"_s).toString());
        QVERIFY(listingsA2.contains(QString::fromStdString(lstA)));
        QVERIFY(listingsA2.contains(QString::fromStdString(lstPub)));

        // (b) Connected public listing receives metadata backfill without getting extensionConnectionId stamped.
        QVERIFY(player.queue().at(1).date.isEmpty());
        runtime.core().scheduleExtensionQueueBackfill();
        QVERIFY(QTest::qWaitFor([&] { return player.queue().at(1).date == u"2024"_s; }));
        QCOMPARE(player.queue().at(1).extensionArtworkRef, u"pub-cover"_s);
        QVERIFY(player.queue().at(1).extensionConnectionId.isEmpty());

        // (c) playlistMirrorInputs (via forkQueueAsNewPlaylist) never writes "connection" onto a public listing
        //     even if a stale held connection ID hint is present on the Track.
        Track pubWithStaleConn = pubRow;
        pubWithStaleConn.extensionConnectionId = QString::fromStdString(connCore);
        QVERIFY(runtime.core().queueSession()->forkQueueAsNewPlaylist(u"Public Mirror F8"_s, {pubWithStaleConn}));
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto pls = core->playlists();
            if (!pls) return false;
            for (const auto &pl : *pls) {
                if (md::textMember(pl.header, "name") == "Public Mirror F8") return true;
            }
            return false;
        }));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core.has_value());
            const auto pls = core->playlists();
            QVERIFY(pls.has_value());
            std::string plId;
            for (const auto &pl : *pls) {
                if (md::textMember(pl.header, "name") == "Public Mirror F8") {
                    plId = std::string(md::textMember(pl.header, "playlist"));
                    break;
                }
            }
            QVERIFY(!plId.empty());
            const auto rows = core->playlistOccurrences(plId);
            QVERIFY(rows.has_value() && rows->size() == 1);
            QVERIFY(md::textMember(rows->front().body, "connection").empty());
        }
        QVERIFY(runtime.shutdown());
    }

private:
    struct SeededAccountTemplate {
        std::unique_ptr<QTemporaryDir> root;
        std::optional<domain::GenerationId> generation;
        QString connA;
        bool valid() const { return root && root->isValid() && generation.has_value() && !connA.isEmpty(); }
    };
    SeededAccountTemplate m_seededConnectedTemplate;

    static bool copyDirContents(const QString &srcPath, const QString &dstPath)
    {
        QDir src(srcPath);
        if (!src.exists() || !QDir().mkpath(dstPath)) return false;
        const auto entries = src.entryInfoList(QDir::NoDotAndDotDot | QDir::AllEntries);
        for (const auto &info : entries) {
            const QString name = info.fileName();
            if (name == u"resolves.jsonl"_s || name == u"resolves.actions"_s) continue;
            const QString target = QDir(dstPath).filePath(name);
            if (info.isDir()) {
                if (!copyDirContents(info.absoluteFilePath(), target)) return false;
            } else {
                QFile::remove(target);
                if (!QFile::copy(info.absoluteFilePath(), target)) return false;
            }
        }
        return true;
    }

    void exerciseQueueAccountRouting(const QString &scenario)
    {
        const bool startup = scenario.startsWith(u"startup"_s);
        const bool reports = scenario.startsWith(u"startup-report"_s);
        const bool plainPublic = scenario == u"startup-public"_s || reports;
        const bool publicListing = plainPublic || scenario == u"public-switch"_s;
        const bool playing = scenario.endsWith(u"-playing"_s);
        const bool paused = scenario.endsWith(u"-paused"_s);
        const bool resume = playing || paused;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto previousRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto previousLog = qgetenv("MUZAITEN_TEST_RESOLVE_LOG");
        const auto resetEnv = qScopeGuard([&] {
            if (previousRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", previousRoot);
            if (previousLog.isEmpty()) qunsetenv("MUZAITEN_TEST_RESOLVE_LOG");
            else qputenv("MUZAITEN_TEST_RESOLVE_LOG", previousLog);
        });
        const QString extId = u"example.conniso"_s;
        const QString uri = MediaRef{extId, u"private-a"_s}.toUri();
        const QString resolveLog = plainPublic
            ? root.filePath(u"resolves.jsonl"_s)
            : root.filePath(u"state/extensions/"_s + extId + u"/resolves.jsonl"_s);

        const auto storageReady = [](ExtensionHost &host) {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        };
        const auto connectAccount = [&](ExtensionHost &host) {
            return host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool();
        };
        const auto publishedConnection = [&](ExtensionHost &host) {
            const auto ext = host.serviceRouting()->extension(extId);
            return ext ? ext->activeConnectionId : QString{};
        };
        const auto rotate = [&](ExtensionHost &host, const QString &account, const QString &from) -> QString {
            std::optional<Async::Result<ActionResult>> result;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, account}},
                [&](auto reply) { result = std::move(reply); });
            if (!QTest::qWaitFor([&] {
                    const auto active = host.activeConnectionId(extId);
                    return result && !active.isEmpty() && active != from && publishedConnection(host) == active;
                })) return {};
            return host.activeConnectionId(extId);
        };

        std::optional<domain::GenerationId> generationOpt;
        QString connA;
        if (!plainPublic) {
            if (!m_seededConnectedTemplate.valid()) {
                auto tplRoot = std::make_unique<QTemporaryDir>();
                QVERIFY(tplRoot->isValid());
                qputenv("MUZAITEN_STATE_ROOT", tplRoot->path().toUtf8());
                QVERIFY(writeAccountRoutingHelper(*tplRoot, extId, tplRoot->filePath(u"data/extensions"_s),
                                                  tplRoot->filePath(u"resolves.jsonl"_s), true, false,
                                                  /*useStateDirLog=*/true));
                const auto tplGen = domain::GenerationId::mint();
                const auto tplProfile = StoreGeneration::select().profile();
                const auto tplHistory = domain::HistoryPath::checked(tplProfile, tplGen);
                QVERIFY(tplHistory.has_value());
                {
                    std::optional<domain::CoreResult<void>> opened;
                    domain::DomainCoordinator owner(*tplHistory, domain::DomainOpen::InitializePair,
                        [&](auto result) { opened = std::move(result); });
                    QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }));
                    QVERIFY(*opened);
                    bool closed = false;
                    owner.close([&] { closed = true; });
                    QVERIFY(QTest::qWaitFor([&] { return closed; }));
                }
                QString tplConnA;
                {
                    RuntimeFixture seed;
                    QVERIFY2(seed.start({}, 10000, &tplGen), qPrintable(seed.startupError()));
                    auto &host = *seed.core().extensionHost();
                    QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
                    QVERIFY(host.setEnabled(extId, true));
                    QVERIFY(connectAccount(host));
                    QVERIFY(QTest::qWaitFor([&] { tplConnA = host.activeConnectionId(extId); return !tplConnA.isEmpty(); }));
                    QVERIFY(seed.shutdown());
                }
                m_seededConnectedTemplate.root = std::move(tplRoot);
                m_seededConnectedTemplate.generation = tplGen;
                m_seededConnectedTemplate.connA = tplConnA;
            }
            QVERIFY(copyDirContents(m_seededConnectedTemplate.root->path(), root.path()));
            qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
            generationOpt = m_seededConnectedTemplate.generation;
            connA = m_seededConnectedTemplate.connA;
            if (scenario == u"sign-in"_s) {
                RuntimeFixture seed;
                QVERIFY2(seed.start({}, 10000, &*generationOpt), qPrintable(seed.startupError()));
                auto &host = *seed.core().extensionHost();
                QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
                QJsonObject remove{{u"id"_s, extId}, {u"connection"_s, connA}, {u"generation"_s, 1}};
                QVERIFY(host.handleIpc(u"extensions-remove-connection"_s, remove).value(u"ok"_s).toBool());
                QVERIFY(QTest::qWaitFor([&] {
                    for (const auto &ext : host.extensions())
                        for (const auto &connection : ext.connections)
                            if (connection.ref.id == connA && connection.retired) return true;
                    return false;
                }));
                QVERIFY(seed.shutdown());
            }
        } else {
            qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
            QVERIFY(writeAccountRoutingHelper(root, extId, root.filePath(u"data/extensions"_s), resolveLog, false, reports));
            generationOpt = domain::GenerationId::mint();
            const auto initProfile = StoreGeneration::select().profile();
            const auto initHistory = domain::HistoryPath::checked(initProfile, *generationOpt);
            QVERIFY(initHistory.has_value());
            {
                std::optional<domain::CoreResult<void>> opened;
                domain::DomainCoordinator owner(*initHistory, domain::DomainOpen::InitializePair,
                    [&](auto result) { opened = std::move(result); });
                QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }));
                QVERIFY(*opened);
                bool closed = false;
                owner.close([&] { closed = true; });
                QVERIFY(QTest::qWaitFor([&] { return closed; }));
            }
            RuntimeFixture seed;
            QVERIFY2(seed.start({}, 10000, &*generationOpt), qPrintable(seed.startupError()));
            auto &host = *seed.core().extensionHost();
            QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
            QVERIFY(host.setEnabled(extId, true));
            QVERIFY(seed.shutdown());
        }

        const auto generation = *generationOpt;

        const auto profile = StoreGeneration::select().profile();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);

        if (resume) {
            SettingsStore state(StoreGeneration::select().settings(false).path());
            QVERIFY(state.isOpen());
            const QJsonObject playback{{u"queueIndex"_s, 0}, {u"trackPath"_s, uri},
                {u"positionMs"_s, u"45000"_s}, {u"state"_s, playing ? u"playing"_s : u"paused"_s}};
            QVERIFY(state.setSetting(u"playback.state"_s,
                QString::fromUtf8(QJsonDocument(playback).toJson(QJsonDocument::Compact))));
        }

        const auto recording = md::TypeId::mint("recording").format();
        const auto listing = md::TypeId::mint("listing").format();
        const bool unbound = scenario == u"retired-unbound-pin"_s;
        const auto savedListing = scenario == u"missing-listing"_s ? md::TypeId::mint("listing").format() : listing;
        QString savedId, backingPlaylistId;
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto result) { opened = std::move(result); });
            const auto closeOwner = qScopeGuard([&] {
                bool closed = false;
                owner.close([&] { closed = true; });
                QVERIFY(QTest::qWaitFor([&] { return closed; }));
            });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }));
            QVERIFY(*opened);

            const auto submit = [&](domain::CoreCommand command) -> std::optional<domain::CoreResult<domain::CoreCommandOutcome>> {
                std::optional<domain::CoreResult<domain::CoreCommandOutcome>> result;
                if (!owner.submit(nullptr, std::move(command), [&](auto reply) { result = std::move(reply); })) return {};
                if (!QTest::qWaitFor([&] { return result.has_value(); })) return {};
                return result;
            };
            md::Value rec{md::Value::Map{}}, lst{md::Value::Map{}};
            md::setMember(rec, "id", md::stringValue(recording));
            md::setMember(rec, "title", md::stringValue("Private track"));
            md::setMember(lst, "id", md::stringValue(listing));
            md::setMember(lst, "service", md::stringValue("youtube-music"));
            md::setMember(lst, "key", md::stringValue("private-a"));
            md::setMember(lst, "scope", md::stringValue(publicListing ? "public" : "account"));
            if (!publicListing)
                md::setMember(lst, "instance", md::stringValue((extId + u"/"_s + connA + u"/recording/recording"_s).toStdString()));
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {{md::RecordKind::Recording, md::encodeRecord(rec)},
                             {md::RecordKind::Listing, md::encodeRecord(lst)}};
            const auto admitted = submit({"routing-witness-admit", std::move(batch), {}});
            QVERIFY(admitted && *admitted);
            if (!publicListing && scenario != u"empty-service"_s)
                insertListingOwner(owner, *corePath, listing, extId, connA, "private-a");

            md::Value row{md::Value::Map{}}, hints{md::Value::Map{}};
            md::setMember(row, "status", md::stringValue("resolved"));
            md::setMember(row, "recording", md::stringValue(recording));
            if (!unbound) md::setMember(row, "bound_to", md::stringValue(savedListing));
            md::Value display{md::Value::Map{}};
            md::setMember(display, "title", md::stringValue("Private track"));
            md::setMember(row, "display", std::move(display));
            if (!plainPublic || reports)
                md::setMember(hints, "media_uri", md::stringValue(uri.toStdString()));
            if (scenario == u"retired-pin"_s || scenario == u"public-switch"_s || unbound)
                md::setMember(hints, "extension_connection", md::stringValue(connA.toStdString()));
            if (scenario == u"edit-siblings"_s) {
                domain::CreatePlaylist playlist;
                playlist.name = "Account routing source";
                playlist.occurrences.push_back({md::encodeRecord(row)});
                const auto created = submit({"routing-witness-backup",
                    domain::PlaylistCommand{std::move(playlist)}, {}});
                QVERIFY(created && *created);
                QVERIFY((*created)->playlistId);
                backingPlaylistId = QString::fromStdString(*(*created)->playlistId);
            }
            const domain::QueueOccurrenceInput input{{}, {md::encodeRecord(row)}, md::encodeRecord(hints)};
            const bool threeRows = scenario == u"waiting"_s || resume;
            const std::vector<domain::QueueOccurrenceInput> inputs(threeRows ? 3 : 1, input);
            domain::QueueMetadata metadata{.key = "queue:account-test", .name = "Account routing fixture",
                .currentIndex = 0, .playNextIndex = threeRows ? 2 : 1, .sourceKind = "queue"};
            if (startup || scenario == u"sign-in"_s) {
                const auto saved = submit({"routing-witness-current",
                    domain::QueueCommand{domain::ReplaceCurrentQueue{metadata, inputs}}, {}});
                QVERIFY(saved.has_value());
                QVERIFY2(*saved, *saved ? "" : saved->error().detail.c_str());
            } else {
                const auto saved = submit({"routing-witness-saved",
                    domain::QueueCommand{domain::SaveNamedQueue{metadata, inputs}}, {}});
                QVERIFY(saved.has_value());
                QVERIFY2(*saved, *saved ? "" : saved->error().detail.c_str());
                QVERIFY((*saved)->playlistId.has_value());
                savedId = QString::fromStdString(*(*saved)->playlistId);
            }
        }

        const auto checkRecovered = [&](PlayerCore &player, ExtensionHost &host, const QString &connection) {
            QCOMPARE(player.queue().size(), 1);
            const auto route = host.serviceRouting()->routeTrack(player.queue().first());
            QCOMPARE(route.status, ServiceRouteResult::Status::Routed);
            QCOMPARE(route.connectionId, connection);
            QVERIFY(!player.queue().first().missing);
            const auto before = readFile(resolveLog).size();
            player.playAt(0, true, false, false);
            QVERIFY(QTest::qWaitFor([&] { return readFile(resolveLog).size() > before; }));
            const auto request = QJsonDocument::fromJson(readFile(resolveLog).mid(before).trimmed().split('\n').first()).object();
            QCOMPARE(request.value(u"connection"_s).toString(), connection);
            QCOMPARE(request.value(u"listing"_s).toString(), unbound ? QString{} : QString::fromStdString(listing));
            player.stop();
        };

        if (startup) {
            HeldConnectionLoad load;
            RuntimeFixture runtime;
            heldConnectionLoad = &load;
            const auto instrument = reinterpret_cast<void (*)()>(HeldConnectionLoad::install);
            QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
            const auto removeInstrument = qScopeGuard([&] {
                sqlite3_cancel_auto_extension(instrument);
                heldConnectionLoad = nullptr;
            });
            bool released = false;
            const auto releaseOnFailure = qScopeGuard([&] { if (!released) load.release.release(); });
            QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
            QVERIFY(QTest::qWaitFor([&] { return load.reading.load(); }));
            auto &player = *runtime.core().player();
            auto &host = *runtime.core().extensionHost();
            auto *backend = runtime.core().backend();
            QCOMPARE(player.queue().size(), resume ? 3 : 1);
            const auto route = host.serviceRouting()->routeTrack(player.queue().first());
            if (plainPublic) {
                QCOMPARE(route.status, ServiceRouteResult::Status::Routed);
                QCOMPARE(route.uri, uri);
                QCOMPARE(player.queue().first().path, uri);
                QVERIFY(route.connectionId.isEmpty());
                QVERIFY(player.queue().first().extensionConnectionId.isEmpty());
            } else {
                QCOMPARE(route.status, ServiceRouteResult::Status::ConnectionsLoading);
                QCOMPARE(host.serviceRouting()->routeTrack(player.currentTrack()), route);
            }
            QVERIFY(publishedConnection(host).isEmpty());
            const auto occurrence = player.queue().first().queueOccurrenceId;
            if (plainPublic && !reports) {
                player.playAt(0, true, false, false);
                QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }));
                QVERIFY(!readFile(resolveLog).isEmpty());
                return;
            }

            QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
            QVERIFY(readFile(resolveLog).isEmpty());
            QCOMPARE(player.queueIndex(), 0);
            QCOMPARE(player.playNextInsertIndex(), resume ? 2 : 1);
            QCOMPARE(player.hasPendingServiceResolution(), resume);
            QSignalSpy rowUpdated(&player, &PlayerCore::currentTrackUpdated);
            QSignalSpy skips(&player, &PlayerCore::trackStartSkipped);
            std::optional<bool> committedAtOpen;
            const auto observeOpen = connect(backend, &PlaybackBackend::stateChanged, this, [&](auto state) {
                if (!reports || state != PlaybackBackend::State::Playing || committedAtOpen) return;
                sqlite3 *db = nullptr;
                const auto path = root.filePath(u"state/extensions.sqlite"_s).toUtf8();
                bool found = false;
                if (sqlite3_open_v2(path.constData(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
                    sqlite3_stmt *query = nullptr;
                    if (sqlite3_prepare_v2(db, "SELECT payload FROM events WHERE extension_id=?1 ORDER BY seq LIMIT 1",
                                         -1, &query, nullptr) == SQLITE_OK) {
                        sqlite3_bind_text(query, 1, extId.toUtf8().constData(), -1, SQLITE_TRANSIENT);
                        if (sqlite3_step(query) == SQLITE_ROW) {
                            const auto payload = QJsonDocument::fromJson(
                                reinterpret_cast<const char *>(sqlite3_column_text(query, 0))).object();
                            found = payload.value(u"kind"_s).toString() == u"started"_s
                                && payload.value(u"occurrence"_s).toString() == occurrence;
                        }
                    }
                    sqlite3_finalize(query);
                }
                sqlite3_close(db);
                committedAtOpen = found;
            });
            const auto disconnectOpen = qScopeGuard([&] { disconnect(observeOpen); });
            load.release.release();
            released = true;
            QVERIFY(QTest::qWaitFor([&] {
                return host.serviceRouting()->connectionStorage() == ServiceRoutingTable::ConnectionStorage::Loaded;
            }));
            QCOMPARE(player.currentTrack().queueOccurrenceId, occurrence);
            QCOMPARE(player.queueIndex(), 0);
            QCOMPARE(player.playNextInsertIndex(), resume ? 2 : 1);
            QVERIFY(!rowUpdated.isEmpty());
            if (resume) {
                QVERIFY(QTest::qWaitFor([&] {
                    return backend->state() == PlaybackBackend::State::Paused && backend->position() == 45000;
                }));
                QVERIFY(skips.isEmpty());
                QCOMPARE(player.queueIndex(), 0);
                QCOMPARE(player.playNextInsertIndex(), 2);
                if (reports) {
                    QVERIFY(!committedAtOpen.has_value());
                    player.play();
                    QTRY_COMPARE(committedAtOpen, std::optional{true});
                }
            } else {
                QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
                QCOMPARE(host.serviceRouting()->routeTrack(player.currentTrack()).connectionId, connA);
                checkRecovered(player, host, connA);
            }
            return;
        }

        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] { return storageReady(host); }));
        if (scenario == u"sign-in"_s) {
            QCOMPARE(player.queue().size(), 1);
            QCOMPARE(host.serviceRouting()->routeTrack(player.queue().first()).status,
                     ServiceRouteResult::Status::AccountNotSignedIn);
            const bool wasMissing = player.queue().first().missing;
            const auto occurrence = player.queue().first().queueOccurrenceId;
            QVERIFY(connectAccount(host));
            QVERIFY(QTest::qWaitFor([&] { return !host.activeConnectionId(extId).isEmpty(); }));
            QCOMPARE(player.queue().first().queueOccurrenceId, occurrence);
            checkRecovered(player, host, host.activeConnectionId(extId));
            QVERIFY(!wasMissing);
            return;
        }
        QVERIFY(connectAccount(host));
        QVERIFY(QTest::qWaitFor([&] { return host.activeConnectionId(extId) == connA; }));

        auto *queue = runtime.core().queueSession();
        const auto snapshot = queue->queueSnapshotByKey(savedId);
        QVERIFY(!snapshot.isEmpty());
        if (scenario == u"disabled"_s) {
            QVERIFY(host.setEnabled(extId, false));
            QVERIFY(!host.serviceRouting()->connectionForAccountPin(extId, connA));
            Track pinned;
            pinned.path = uri;
            pinned.extensionConnectionId = connA;
            QCOMPARE(host.serviceRouting()->routeTrack(pinned).status, ServiceRouteResult::Status::ExtensionDisabled);
            return;
        }
        if (scenario == u"public-switch"_s) {
            queue->restoreSnapshot(snapshot, savedId, 0);
            QVERIFY(QTest::qWaitFor([&] { return runtime.core().backend()->hasSource(); }));
            QVERIFY(player.queue().first().extensionConnectionId.isEmpty());
            const auto connB = rotate(host, u"acct-B"_s, connA);
            QVERIFY(!connB.isEmpty());
            const auto route = host.serviceRouting()->routeTrack(player.queue().first());
            QCOMPARE(route.status, ServiceRouteResult::Status::Routed);
            QCOMPARE(route.uri, uri);
            QVERIFY(route.connectionId.isEmpty());
            const auto before = readFile(resolveLog).size();
            player.playAt(0, false);
            QVERIFY(QTest::qWaitFor([&] { return readFile(resolveLog).size() > before && runtime.core().backend()->hasSource(); }));
            const auto request = QJsonDocument::fromJson(readFile(resolveLog).mid(before).trimmed()).object();
            QCOMPARE(request.value(u"connection"_s).toString(), connB);
            QVERIFY(player.queue().first().extensionConnectionId.isEmpty());
            return;
        }
        if (scenario == u"waiting"_s || scenario == u"thumbnail"_s || scenario == u"edit-siblings"_s) {
            Track live;
            live.path = uri;
            live.title = u"Private track"_s;
            live.extensionConnectionId = connA;
            live.extensionListingId = QString::fromStdString(listing);
            QVector<Track> base;
            if (scenario == u"edit-siblings"_s) {
                runtime.client()->player()->appendTracks({live});
                QVERIFY(runtime.drain());
                QCOMPARE(player.queue().size(), 1);
                base = player.queue();
            }
            const auto digest = QString(64, QChar(u'a'));
            const auto art = u"thumbnail"_s;
            const auto keyA = host.trackThumbnailCacheKey(extId, connA, art, digest);
            const auto connB = rotate(host, u"acct-B"_s, connA);
            QVERIFY(!connB.isEmpty());
            if (scenario == u"thumbnail"_s) {
                const auto keyB = host.trackThumbnailCacheKey(extId, connB, art, digest);
                QVERIFY(keyA && keyB && keyA != keyB);
                QVERIFY(!host.trackThumbnailCacheKey(extId, connA, art, digest));
                bool refused = false;
                QCOMPARE(host.requestTrackThumbnail(extId, connA, art,
                    [&](QByteArray data, int side, auto admission) {
                        refused = data.isEmpty() && side == 0 && !admission;
                    }, digest), 0u);
                QVERIFY(QTest::qWaitFor([&] { return refused; }));
                return;
            }
            if (scenario == u"waiting"_s) {
                QSignalSpy skips(&player, &PlayerCore::trackStartSkipped);
                queue->restoreSnapshot(snapshot, savedId, 0);
                QCOMPARE(player.queue().size(), 3);
                player.playAt(2, true, false, true);
                QVERIFY(runtime.drain());
                QVERIFY(skips.isEmpty());
                QCOMPARE(player.queueIndex(), 0);
                QCOMPARE(player.playNextInsertIndex(), 2);
                QVERIFY(readFile(resolveLog).isEmpty());
                QueueStore store;
                store.setTracks(player.queue());
                for (const auto preset : {QueueTablePreset::FullScreen, QueueTablePreset::Sidebar}) {
                    QueueTable table(preset);
                    table.setQueueStore(&store);
                    table.setServiceRouting(host.serviceRouting());
                    auto *view = table.findChild<QTableView *>();
                    QVERIFY(view);
                    const auto index = view->model()->index(0, 1);
                    QVERIFY(index.data(TrackTableRoles::MutedTextRole).toBool());
                    QVERIFY(index.data(Qt::ForegroundRole).isValid());
                    QVERIFY(index.data(Qt::DisplayRole).toString().startsWith(u"⊘"_s));
                    QVERIFY(index.data(Qt::ToolTipRole).toString().contains(u"owning account"_s));
                }
                return;
            }

            QCOMPARE(host.serviceRouting()->routeTrack(player.queue().first()).status,
                     ServiceRouteResult::Status::AccountNotSignedIn);
            TrackClipboard::instance().setTracks({player.queue().first()}, /*cut=*/false);
            const auto clearClipboard = qScopeGuard([] { TrackClipboard::instance().clear(); });
            const auto connA2 = rotate(host, u"acct-A"_s, connB);
            QVERIFY(!connA2.isEmpty() && connA2 != connA);
            const auto verifyDispatch = [&](int index = 0) {
                const auto before = readFile(resolveLog).size();
                player.playAt(index, false);
                QVERIFY(QTest::qWaitFor([&] { return runtime.core().backend()->hasSource(); }));
                const auto line = readFile(resolveLog).mid(before).trimmed().split('\n').first();
                QCOMPARE(QJsonDocument::fromJson(line).object().value(u"connection"_s).toString(), connA2);
                player.stop();
            };
            verifyDispatch();
            runtime.client()->player()->undoQueueEdit();
            QVERIFY(runtime.drain());
            QVERIFY(player.queue().isEmpty());
            runtime.client()->player()->redoQueueEdit();
            QVERIFY(runtime.drain());
            QCOMPARE(player.queue().size(), 1);
            verifyDispatch();
            player.removeRows({0});
            QVERIFY(player.queue().isEmpty());
            runtime.client()->player()->undoQueueEdit();
            QVERIFY(runtime.drain());
            QCOMPARE(player.queue().size(), 1);
            verifyDispatch();
            QueueStore store;
            store.setTracks(player.queue());
            QueueTable table(QueueTablePreset::FullScreen);
            table.setQueueStore(&store);
            connect(&table, &QueueTable::queueCommandRequested, this, [&](const CoreCommand &command) {
                runtime.client()->player()->insertTracksAt(command.destination, command.tracks);
            });
            table.pasteTracks();
            QVERIFY(runtime.drain());
            QCOMPARE(player.queue().size(), 2);
            verifyDispatch(1);
            queue->setQueueIdentity(u"queue:fixture"_s, u"playlist"_s, 0,
                                    u"Account routing source"_s, backingPlaylistId);
            queue->setBasePlaylistTracks(base);
            queue->resetQueueToBasePlaylist();
            QCOMPARE(player.queue().size(), 1);
            verifyDispatch();
            return;
        }

        if (scenario == u"empty-service"_s) {
            // A malformed holding exercises the legacy-instance guard at the queue read boundary.
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(listing));
            md::setMember(body, "scope", md::stringValue("account"));
            md::setMember(body, "service", md::stringValue(""));
            md::setMember(body, "key", md::stringValue("private-a"));
            md::setMember(body, "instance", md::stringValue("/media/recording/recording"));
            const auto bytes = md::encodeRecord(body);
            sqlite3 *db = nullptr;
            QCOMPARE(sqlite3_open_v2(corePath->filePath().toUtf8().constData(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto close = qScopeGuard([&] { sqlite3_close(db); });
            sqlite3_stmt *update = nullptr;
            QCOMPARE(sqlite3_prepare_v2(db,
                "UPDATE record SET body=?1 WHERE rid=(SELECT rid FROM identity WHERE public_id=?2)",
                -1, &update, nullptr), SQLITE_OK);
            const auto finalize = qScopeGuard([&] { sqlite3_finalize(update); });
            QCOMPARE(sqlite3_bind_blob64(update, 1, bytes.data(), bytes.size(), SQLITE_TRANSIENT), SQLITE_OK);
            QCOMPARE(sqlite3_bind_text(update, 2, listing.c_str(), -1, SQLITE_TRANSIENT), SQLITE_OK);
            QCOMPARE(sqlite3_step(update), SQLITE_DONE);
            QCOMPARE(sqlite3_changes(db), 1);
        }
        if (scenario == u"missing-listing"_s || scenario == u"empty-service"_s) {
            QSignalSpy skips(&player, &PlayerCore::trackStartBlocked);
            queue->restoreSnapshot(snapshot, savedId, 0);
            QVERIFY(QTest::qWaitFor([&] { return !skips.isEmpty() || !readFile(resolveLog).isEmpty(); }));
            QVERIFY(readFile(resolveLog).isEmpty());
            QCOMPARE(host.serviceRouting()->routeTrack(player.queue().first()).status, ServiceRouteResult::Status::NoProvider);
            return;
        }

        if (scenario == u"radio"_s) {
            std::optional<Async::Result<ExtensionRadioPage>> start;
            host.startExtensionRadio(extId, ExtensionRadioSeed{.kind = u"item"_s, .id = u"private-a"_s}, {},
                [&](auto reply) { start = std::move(reply); }, connA);
            QVERIFY(QTest::qWaitFor([&] { return start.has_value(); }));
            QVERIFY(start->ok());

            auto window = runtime.makeWindow();
            auto *bar = window->findChild<PlayerBar *>();
            QVERIFY(bar);
            emit bar->queueViewRequested();
            auto *screen = window->findChild<QueueScreen *>();
            QVERIFY(screen);
            auto *tuner = screen->findChild<QWidget *>(u"QueueExtensionRadioBar"_s);
            QVERIFY(tuner);
            Track seed;
            seed.path = uri;
            seed.extensionConnectionId = connA;
            player.resetQueue({seed}, 0, 1);
            player.playAt(0, true, false, false);
            QVERIFY(QTest::qWaitFor([&] { return runtime.client()->snapshot().state == PlaybackBackend::State::Playing; }));
            emit screen->startExtensionRadioRequested(extId, seed);
            QVERIFY(QTest::qWaitFor([&] { return !tuner->isHidden() && player.queue().size() == 2; }));

            QVERIFY(!rotate(host, u"acct-B"_s, connA).isEmpty());
            QVERIFY(runtime.drain());
            const bool dismissed = tuner->isHidden();
            const auto actionLog = QFileInfo(resolveLog).dir().filePath(u"resolves.actions"_s);
            const auto before = readFile(actionLog);
            std::optional<Async::Error> next, tune;
            host.nextExtensionRadio(extId, start->value->sessionId, start->value->nextCursor,
                [&](auto reply) { next = reply.error; }, connA);
            host.tuneExtensionRadio(extId, start->value->sessionId, u"calm"_s,
                [&](auto reply) { tune = reply.error; }, connA);
            QVERIFY(QTest::qWaitFor([&] { return next && tune; }));
            const auto after = readFile(actionLog);
            QVERIFY2(after == before, after.mid(before.size()).constData());
            QCOMPARE(next->code, u"needs_sign_in"_s);
            QCOMPARE(tune->code, u"needs_sign_in"_s);
            QVERIFY(dismissed);
            emit screen->extensionRadioChipSelected(u"calm"_s);
            emit screen->extensionRadioNextRequested();
            QVERIFY(runtime.drain());
            QCOMPARE(readFile(actionLog), before);
            return;
        }

        if (scenario == u"retired-pin"_s || unbound) {
            const auto connB = rotate(host, u"acct-B"_s, connA);
            QVERIFY(!connB.isEmpty());
            queue->restoreSnapshot(snapshot, savedId, 0);
            const auto blocked = host.serviceRouting()->routeTrack(player.queue().first());
            const auto connA2 = rotate(host, u"acct-A"_s, connB);
            QVERIFY(!connA2.isEmpty() && connA2 != connA);
            const auto live = host.serviceRouting()->routeTrack(player.queue().first()).connectionId;
            queue->restoreSnapshot(snapshot, savedId, 0);
            QCOMPARE(blocked.status, ServiceRouteResult::Status::AccountNotSignedIn);
            QCOMPARE(live, connA2);
            checkRecovered(player, host, connA2);
            return;
        }

        auto window = runtime.makeWindow();
        auto *bar = window->findChild<PlayerBar *>();
        QVERIFY(bar);
        emit bar->playlistViewRequested();
        auto *playlist = window->findChild<PlaylistView *>();
        QVERIFY(playlist);
        const auto cachedUnderA = runtime.client()->queueSnapshots();
        QVERIFY(!cachedUnderA.isEmpty());
        QString connB;
        {
            // Keep the desktop's cached snapshot while the runtime switches accounts.
            const QSignalBlocker holdSnapshots(runtime.shell().m_runtime);
            connB = rotate(host, u"acct-B"_s, connA);
        }
        QVERIFY(!connB.isEmpty());
        QCOMPARE(runtime.client()->queueSnapshots(), cachedUnderA);
        Track existing;
        existing.path = MediaRef{extId, u"control-b"_s}.toUri();
        existing.extensionConnectionId = connB;
        player.resetQueue({existing}, 0, 1);
        if (scenario == u"append"_s) {
            emit playlist->addSavedQueueToQueueRequested(savedId);
        } else if (scenario == u"play-next"_s) {
            emit playlist->playNextSavedQueueRequested(savedId);
        } else {
            QTimer::singleShot(0, window.get(), [] {
                if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) dialog->accept();
            });
            emit bar->queueMergeSavedRequested();
        }
        QVERIFY(runtime.drain());
        QCOMPARE(player.queue().size(), 2);
        QCOMPARE(player.queue().first().path, existing.path);
        QSignalSpy skips(&player, &PlayerCore::trackStartBlocked);
        player.playAt(1, true, false, false);
        QVERIFY(QTest::qWaitFor([&] { return !skips.isEmpty() || !readFile(resolveLog).isEmpty(); }));
        QVERIFY2(readFile(resolveLog).isEmpty(), readFile(resolveLog).constData());
        QCOMPARE(host.serviceRouting()->routeTrack(player.queue().last()).status,
                 ServiceRouteResult::Status::AccountNotSignedIn);
        runtime.client()->player()->undoQueueEdit();
        QVERIFY(runtime.drain());
        QCOMPARE(player.queue().size(), 1);
        const auto connA2 = rotate(host, u"acct-A"_s, connB);
        QVERIFY(!connA2.isEmpty());
        runtime.client()->player()->redoQueueEdit();
        QVERIFY(runtime.drain());
        QCOMPARE(player.queue().size(), 2);
        QCOMPARE(host.serviceRouting()->routeTrack(player.queue().last()).connectionId, connA2);
    }

private slots:
    // Account-scoped listings preserve their owning connection pin from LibraryReader through
    // media.resolve: switching from account A to account B reports AccountNotSignedIn, blocks any
    // media.resolve carrying A's key or listing ID from reaching B, and fails closed on missing
    // or mismatched ownership while handling the legacy profile-wide media sentinel explicitly.
    // A paired store, a helper process and two account rotations exercise
    // restore and action dispatch across asynchronous completions.
    void accountListingConnectionPinIsolation()
    {
        namespace domain = muzaiten::domain;
        namespace md = muzaiten::musicdata;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString extId = u"example.conniso"_s;
        const QString manifestDir = root.filePath(u"manifests"_s);
        const QString resolveLogPath = root.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(root, extId, manifestDir, resolveLogPath));

        SettingsStore settings(root.filePath(u"settings.sqlite"_s));
        QVERIFY(settings.isOpen());
        const auto closeSettings = qScopeGuard([&] {
            if (auto mirror = settings.mirror()) {
                bool stopped = false;
                QObject ctx;
                QObject::connect(mirror.get(), &SettingsMirror::stopped, &ctx, [&] { stopped = true; });
                mirror->stop();
                (void)QTest::qWaitFor([&] { return stopped; }, 5000);
            }
        });

        ExtensionHost::Paths hostPaths;
        hostPaths.manifestDirs = {manifestDir};
        hostPaths.dataRoot = root.filePath(u"ext-data"_s);
        hostPaths.stateRoot = root.filePath(u"ext-state"_s);
        hostPaths.cacheRoot = root.filePath(u"ext-cache"_s);
        hostPaths.outboxPath = root.filePath(u"extensions.sqlite"_s);
        ExtensionHost host(hostPaths, settings);
        const auto closeHost = qScopeGuard([&] {
            bool closed = false;
            host.shutdown(std::chrono::milliseconds(2000), [&](bool) { closed = true; });
            (void)QTest::qWaitFor([&] { return closed; }, 5000);
        });
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }, 5000));

        QVERIFY(host.setEnabled(extId, true));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] {
            connA = host.activeConnectionId(extId);
            return !connA.isEmpty();
        }, 5000));
        QVERIFY(host.serviceRouting()->extension(extId).has_value());
        QCOMPARE(host.serviceRouting()->extension(extId)->activeConnectionId, connA);

        const AppPaths::Profile profile{root.path(), root.filePath(u"data"_s), root.filePath(u"state"_s),
            root.filePath(u"cache"_s), root.filePath(u"config"_s)};
        const auto generation = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);

        std::optional<domain::CoreResult<void>> opened;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](domain::CoreResult<void> result) { opened = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }, 5000));
        QVERIFY(*opened);
        const auto closeOwner = qScopeGuard([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }, 5000));
        });

        const auto makeRec = [](const std::string &recId, std::string_view title) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(recId));
            md::setMember(body, "title", md::stringValue(title));
            return domain::CatalogueItem{md::RecordKind::Recording, md::encodeRecord(body)};
        };
        const auto makeListing = [](const std::string &lstId, std::string_view svc, std::string_view key,
            std::string_view scope, std::string_view instance = {}) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(lstId));
            md::setMember(body, "service", md::stringValue(svc));
            md::setMember(body, "key", md::stringValue(key));
            md::setMember(body, "scope", md::stringValue(scope));
            if (!instance.empty()) md::setMember(body, "instance", md::stringValue(instance));
            return domain::CatalogueItem{md::RecordKind::Listing, md::encodeRecord(body)};
        };
        std::string origin;
        {
            const auto openedCore = domain::CoreStore::open(*corePath);
            QVERIFY(openedCore.has_value());
            const auto inst = openedCore->installation();
            QVERIFY(inst.has_value());
            origin = inst->writerOrigin;
        }
        const auto makeListingOf = [&](const std::string &lstId, const std::string &recId, std::string_view state) {
            md::Value body{md::Value::Map{}};
            md::setMember(body, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(body, "origin", md::stringValue(origin));
            md::setMember(body, "from", md::stringValue(lstId));
            md::setMember(body, "relation", md::stringValue("listing-of"));
            md::setMember(body, "to", md::stringValue(recId));
            md::setMember(body, "state", md::stringValue(state));
            md::setMember(body, "at", md::Value{std::uint64_t{1000}});
            md::setMember(body, "supersedes", md::Value{md::Value::Array{}});
            return domain::CatalogueItem{md::RecordKind::Link, md::encodeRecord(body)};
        };
        const auto makeOccurrence = [](std::string_view title, const std::string &recId,
            const std::string &boundListing) {
            md::Value display{md::Value::Map{}};
            md::setMember(display, "title", md::stringValue(title));
            md::Value body{md::Value::Map{}};
            md::setMember(body, "status", md::stringValue("resolved"));
            md::setMember(body, "recording", md::stringValue(recId));
            md::setMember(body, "bound_to", md::stringValue(boundListing));
            md::setMember(body, "display", std::move(display));
            return domain::PlaylistOccurrenceInput{md::encodeRecord(body)};
        };

        const std::string recA = md::TypeId::mint("recording").format();
        const std::string lstA = md::TypeId::mint("listing").format();
        const std::string recMissingOwner = md::TypeId::mint("recording").format();
        const std::string lstMissingOwner = md::TypeId::mint("listing").format();
        const std::string recLegacy = md::TypeId::mint("recording").format();
        const std::string lstLegacy = md::TypeId::mint("listing").format();
        const std::string recMismatch = md::TypeId::mint("recording").format();
        const std::string lstMismatch = md::TypeId::mint("listing").format();

        {
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {
                makeRec(recA, "Account A Private Track"),
                makeListing(lstA, "youtube-music", "acct-a-secret-key", "account",
                    (extId + u"/"_s + connA + u"/recording/recording"_s).toStdString()),
                makeRec(recMissingOwner, "Missing Owner Account Track"),
                makeListing(lstMissingOwner, "youtube-music", "missing-owner-key", "account",
                    (extId + u"/"_s + connA + u"/recording/recording"_s).toStdString()),
                makeRec(recLegacy, "Legacy Profile Sentinel Track"),
                makeListing(lstLegacy, extId.toStdString(), "legacy-sentinel-key", "account",
                    (extId + u"/media/recording/recording"_s).toStdString()),
                makeRec(recMismatch, "Mismatched Owner Account Track"),
                makeListing(lstMismatch, "youtube-music", "mismatch-key", "account",
                    (extId + u"/other-conn/recording/recording"_s).toStdString()),
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> committed;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-seed-conniso", std::move(batch), {}},
                [&](auto res) { committed = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 5000));
            QVERIFY2(committed->has_value(), committed->has_value() ? "" : committed->error().detail.c_str());
        }

        // Record durable ops_observation_identity ownership rows for lstA (matching connA) and
        // lstMismatch (connA in observation owner vs other-conn in instance) to exercise CoreStore::listingObservationOwner.
        insertListingOwner(owner, *corePath, lstA, extId, connA, "acct-a-secret-key");
        insertListingOwner(owner, *corePath, lstMismatch, extId, connA, "mismatch-key");
        const auto linkListing = [&](const std::string &listing, const std::string &recording) {
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {makeListingOf(listing, recording, "accepted")};
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> committed;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"link-" + listing, std::move(batch), {}},
                [&](auto res) { committed = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }));
            QVERIFY2(committed->has_value(), committed->has_value() ? "" : committed->error().detail.c_str());
        };
        linkListing(lstA, recA);

        std::string playlistId;
        {
            domain::CreatePlaylist create;
            create.name = "Account Isolation Mix";
            create.occurrences = {
                makeOccurrence("Account A Private Track", recA, lstA),
                makeOccurrence("Missing Owner Account Track", recMissingOwner, lstMissingOwner),
                makeOccurrence("Legacy Profile Sentinel Track", recLegacy, lstLegacy),
                makeOccurrence("Mismatched Owner Account Track", recMismatch, lstMismatch),
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> created;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-create-conniso-pl", domain::PlaylistCommand{std::move(create)}, {}},
                [&](auto res) { created = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return created.has_value(); }, 5000));
            QVERIFY(created->has_value() && (*created)->playlistId.has_value());
            playlistId = *(*created)->playlistId;
        }

        const StoreFile libFile = StoreFixtureFile::at(root.filePath(u"library.sqlite"_s));
        {
            Database initDb(u"s1-conniso-lib-init"_s);
            QVERIFY(initDb.open(libFile.path()));
        }
        const auto instrument = reinterpret_cast<void (*)()>(instrumentObservations);
        QCOMPARE(sqlite3_auto_extension(instrument), SQLITE_OK);
        const auto cancelInstrument = qScopeGuard([instrument] { sqlite3_cancel_auto_extension(instrument); });

        LibraryReader::Paths readerPaths{libFile, {}, {}, {}};
        LibraryReader reader(readerPaths, std::make_shared<const domain::CorePath>(*corePath), nullptr);
        const auto closeReader = qScopeGuard([&] {
            bool stopped = false;
            QObject ctx;
            QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
            reader.stop();
            (void)QTest::qWaitFor([&] { return stopped; }, 5000);
        });

        int readRev = 0;
        auto readSnap = [&](std::shared_ptr<const ServiceRoutingTable> table) -> std::optional<LibraryReader::PlaylistSnapshot> {
            reader.setServiceRouting(std::move(table));
            QObject ctx;
            std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> res;
            reader.corePlaylists(&ctx, ++readRev, QString::fromStdString(playlistId), true,
                [&](auto r) { res = std::move(r); });
            if (!QTest::qWaitFor([&] { return res.has_value(); }, 5000) || !res->ok() || !res->value) return std::nullopt;
            return std::move(*res->value);
        };
        auto readResolveLog = [&]() -> QVector<QJsonObject> {
            QVector<QJsonObject> rows;
            QFile f(resolveLogPath);
            if (!f.open(QIODevice::ReadOnly)) return rows;
            while (!f.atEnd()) {
                const QByteArray line = f.readLine().trimmed();
                if (!line.isEmpty()) rows.append(QJsonDocument::fromJson(line).object());
            }
            return rows;
        };

        // Direct fail-closed check: mismatched observation owner vs instance is rejected.
        {
            const auto mismatch = host.serviceRouting()->routeAccountListing(
                u"youtube-music"_s, u"acct-a-secret-key"_s, extId, connA,
                extId + u"/other-conn/recording/recording"_s);
            QCOMPARE(mismatch.status, ServiceRouteResult::Status::NoProvider);
            QVERIFY(mismatch.uri.isEmpty());
        }

        // Phase 1: Account A signed in -> A's listing carries connA pin and resolves normally on connA.
        const auto routingA = host.serviceRouting();
        const QString accountIdA = routingA->extension(extId)->activeAccountId;
        QVERIFY(!accountIdA.isEmpty());
        const auto snapA = readSnap(routingA);
        QVERIFY(snapA.has_value());
        const auto itemsA = snapA->items.value(snapA->playlists.first().id);
        QCOMPARE(itemsA.size(), 4);

        QCOMPARE(itemsA[0].status, PlaylistItemStatus::Matched);
        QCOMPARE(itemsA[0].trackPath, (MediaRef{extId, u"acct-a-secret-key"_s}.toUri()));
        QCOMPARE(itemsA[0].routeIssue.kind, ListingRouteFailure::Kind::None);
        QVERIFY(snapA->tracks.contains(itemsA[0].occurrenceId));
        const Track trackA = snapA->tracks.value(itemsA[0].occurrenceId);
        QCOMPARE(trackA.extensionConnectionId, connA);
        QCOMPARE(trackA.extensionListingId, QString::fromStdString(lstA));

        // Legacy media sentinel with a single eligible connected account routes there and records the pin.
        QCOMPARE(itemsA[2].status, PlaylistItemStatus::Matched);
        QCOMPARE(itemsA[2].trackPath, (MediaRef{extId, u"legacy-sentinel-key"_s}.toUri()));
        QCOMPARE(snapA->tracks.value(itemsA[2].occurrenceId).extensionConnectionId, connA);

        // Mismatched ops_observation_identity vs listing instance fails closed through LibraryReader.
        QCOMPARE(itemsA[3].status, PlaylistItemStatus::Missing);
        QVERIFY(itemsA[3].trackPath.isEmpty());
        QCOMPARE(itemsA[3].routeIssue.kind, ListingRouteFailure::Kind::NoProvider);
        QVERIFY(!snapA->tracks.contains(itemsA[3].occurrenceId));

        {
            deniedListingOwnerReads = 0;
            refuseListingOwnerReads = true;
            const auto resetFault = qScopeGuard([] { refuseListingOwnerReads = false; });
            const auto faulted = readSnap(routingA);
            QVERIFY(faulted.has_value());
            QVERIFY(deniedListingOwnerReads.load() > 0);
            const auto rows = faulted->items.value(faulted->playlists.first().id);
            for (int i : {0, 3}) {
                QCOMPARE(rows[i].status, PlaylistItemStatus::Missing);
                QCOMPARE(rows[i].routeIssue.message, u"Could not verify account listing ownership."_s);
                QCOMPARE(rows[i].routeIssue.kind, ListingRouteFailure::Kind::NoProvider);
                QVERIFY(rows[i].trackPath.isEmpty());
                QVERIFY(!faulted->tracks.contains(rows[i].occurrenceId));
            }
            QVERIFY(readResolveLog().isEmpty());
        }

        // Missing ownership fails closed.
        QCOMPARE(itemsA[1].status, PlaylistItemStatus::Missing);
        QVERIFY(itemsA[1].trackPath.isEmpty());
        QCOMPARE(itemsA[1].routeIssue.kind, ListingRouteFailure::Kind::NoProvider);

        namespace rt = muzaiten::runtime;
        const rt::SourceWindow recAWin{rt::SourceOccurrence{"account-a", recA, {}, {}}, {}, {}};
        rt::SourceAvailability localEvidence;
        localEvidence.localFiles.insert("retained-local-witness");
        const auto availabilityA = rt::populateServiceAvailability(owner.sourceIndex(), recAWin, *routingA, localEvidence);
        QVERIFY(availabilityA.listings.contains(lstA));
        const auto entryA = owner.sourceIndex()->find(recA);
        QVERIFY(entryA && entryA->sources.size() == 1);
        const auto &address = std::get<domain::ListingSourceAddress>(entryA->sources[0].address);
        QVERIFY(address.ownerRead && address.owner.has_value());
        QCOMPARE(address.owner->account, connA.toStdString());

        const auto legacyHints = [&](const QString &path) {
            md::Value hints{md::Value::Map{}};
            md::setMember(hints, "media_uri", md::stringValue(path.toStdString()));
            return md::encodeRecord(hints);
        };
        domain::SaveNamedQueue oldQueue{
            {.key = "queue:before-account-pins", .name = "Before account pins", .currentIndex = 0, .playNextIndex = 1},
            {{{}, makeOccurrence("Account A Private Track", recA, lstA), legacyHints(trackA.path)}}};
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> saved;
        QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-save-old-queue", domain::QueueCommand{oldQueue}, {}},
            [&](auto res) { saved = std::move(res); }).has_value());
        QVERIFY(QTest::qWaitFor([&] { return saved.has_value(); }));
        QVERIFY2(*saved, *saved ? "" : saved->error().detail.c_str());
        QVERIFY((*saved)->playlistId.has_value());
        const QString savedId = QString::fromStdString(*(*saved)->playlistId);
        const QJsonObject savedSnapshot{{u"id"_s, savedId}};

        {
            std::optional<Async::Result<PlayableSource>> resolved;
            host.resolver().resolve(trackA, ResolvePurpose::Play, QualityPolicy{},
                [&](auto r) { resolved = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return resolved.has_value(); }, 5000));
            QVERIFY2(resolved->ok() && resolved->value.has_value(),
                qPrintable(resolved->error.code + u": "_s + resolved->error.message));
            QCOMPARE(resolved->value->connectionId, connA);
            QCOMPARE(resolved->value->connectionGeneration, qint64(1));
            const auto log = readResolveLog();
            QCOMPARE(log.size(), 1);
            QCOMPARE(log[0].value(u"connection"_s).toString(), connA);
            QCOMPARE(log[0].value(u"generation"_s).toInteger(), qint64(1));
            QCOMPARE(log[0].value(u"item"_s).toString(), u"acct-a-secret-key"_s);
            QCOMPARE(log[0].value(u"listing"_s).toString(), QString::fromStdString(lstA));
        }

        // Phase 1b: Reconnect Account A (same account -> same connA, generation advances to 2) ->
        // the original stored row still resolves through A's reopened connection.
        {
            std::optional<Async::Result<ActionResult>> reconnected;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-A"_s}},
                [&](auto r) { reconnected = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return reconnected.has_value(); }, 5000));
            QVERIFY2(reconnected->ok() || reconnected->error.code == u"stale_connection"_s,
                qPrintable(reconnected->error.code + u": "_s + reconnected->error.message));
            QVERIFY(QTest::qWaitFor([&] {
                for (const auto &st : host.extensions()) {
                    if (st.id != extId) continue;
                    for (const auto &c : st.connections) {
                        if (c.connected && !c.retired && c.ref.id == connA && c.ref.generation == 2)
                            return true;
                    }
                }
                return false;
            }, 5000));
            const auto snapReopen = readSnap(host.serviceRouting());
            QVERIFY(snapReopen.has_value());
            const auto itemsReopen = snapReopen->items.value(snapReopen->playlists.first().id);
            QCOMPARE(itemsReopen[0].status, PlaylistItemStatus::Matched);
            QCOMPARE(itemsReopen[0].trackPath, (MediaRef{extId, u"acct-a-secret-key"_s}.toUri()));
            const Track trackReopen = snapReopen->tracks.value(itemsReopen[0].occurrenceId);
            QCOMPARE(trackReopen.extensionConnectionId, connA);
            QCOMPARE(trackReopen.extensionListingId, QString::fromStdString(lstA));

            std::optional<Async::Result<PlayableSource>> resolved;
            host.resolver().resolve(trackReopen, ResolvePurpose::Play, QualityPolicy{},
                [&](auto r) { resolved = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return resolved.has_value(); }, 5000));
            QVERIFY2(resolved->ok() && resolved->value.has_value(),
                qPrintable(resolved->error.code + u": "_s + resolved->error.message));
            QCOMPARE(resolved->value->connectionId, connA);
            QCOMPARE(resolved->value->connectionGeneration, qint64(2));
            const auto log = readResolveLog();
            QCOMPARE(log.size(), 2);
            QCOMPARE(log[1].value(u"connection"_s).toString(), connA);
            QCOMPARE(log[1].value(u"generation"_s).toInteger(), qint64(2));
            QCOMPARE(log[1].value(u"item"_s).toString(), u"acct-a-secret-key"_s);
            QCOMPARE(log[1].value(u"listing"_s).toString(), QString::fromStdString(lstA));
        }

        // Phase 2: Switch to Account B -> A's listing reports AccountNotSignedIn and nothing reaches B.
        QSignalSpy routingSpy(&host, &ExtensionHost::serviceRoutingChanged);
        {
            std::optional<Async::Result<ActionResult>> switched;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-B"_s}},
                [&](auto r) { switched = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return switched.has_value(); }, 5000));
            // Switching connections inside an action retires connA, so the in-flight action
            // either completes or fails with stale_connection once connB commits.
            QVERIFY2(switched->ok() || switched->error.code == u"stale_connection"_s,
                qPrintable(switched->error.code + u": "_s + switched->error.message));
        }
        QString connB;
        QVERIFY(QTest::qWaitFor([&] {
            connB = host.activeConnectionId(extId);
            return !connB.isEmpty() && connB != connA;
        }, 5000));
        QVERIFY(routingSpy.count() >= 1);
        QCOMPARE(host.serviceRouting()->extension(extId)->activeConnectionId, connB);
        QVERIFY(host.serviceRouting()->extension(extId)->activeAccountId != accountIdA);

        const auto snapB = readSnap(host.serviceRouting());
        QVERIFY(snapB.has_value());
        const auto itemsB = snapB->items.value(snapB->playlists.first().id);
        QCOMPARE(itemsB.size(), 4);
        QCOMPARE(itemsB[0].status, PlaylistItemStatus::Missing);
        QVERIFY(itemsB[0].trackPath.isEmpty());
        QCOMPARE(itemsB[0].routeIssue.kind, ListingRouteFailure::Kind::AccountNotSignedIn);
        QCOMPARE(itemsB[0].routeIssue.extensionId, extId);
        QCOMPARE(itemsB[0].routeIssue.connectionId, connA);
        QVERIFY(!itemsB[0].routeIssue.message.isEmpty());
        QVERIFY(!snapB->tracks.contains(itemsB[0].occurrenceId));
        // With two known accounts and no saved pin, the legacy media sentinel stops with ChooseAccount.
        QCOMPARE(itemsB[2].status, PlaylistItemStatus::Missing);
        QVERIFY(itemsB[2].trackPath.isEmpty());
        QCOMPARE(itemsB[2].routeIssue.kind, ListingRouteFailure::Kind::ChooseAccount);
        QVERIFY(!itemsB[2].routeIssue.message.isEmpty());
        QVERIFY(!snapB->tracks.contains(itemsB[2].occurrenceId));

        {
            const auto reused = rt::populateServiceAvailability(owner.sourceIndex(), recAWin, *host.serviceRouting(),
                availabilityA);
            QVERIFY(!reused.listings.contains(lstA));
            QCOMPARE(reused.localFiles, localEvidence.localFiles);
            QCOMPARE(rt::decideSources(owner.sourceIndex(), recAWin, reused, {})[0]->reason,
                rt::SourceReason::Unavailable);
        }

        const auto checkRestoredQueue = [&](const QString &expectedConnection) {
            PlayerCore player(new RuntimeTest::InertPlayback);
            player.setMediaResolver(&host.resolver());
            Database library(u"account-pin-queue"_s);
            PlaylistDatabase playlists(u"account-pin-playlists"_s);
            QueueSession queue(player, library, playlists, settings, nullptr, false);
            queue.bindCore(owner);
            queue.setServiceRoutingProvider([&host] { return host.serviceRouting(); });
            const auto countSelected = [&] {
                return std::ranges::count_if(readResolveLog(), [&](const auto &row) {
                    return row.value(u"listing"_s).toString() == trackA.extensionListingId;
                });
            };
            QSignalSpy blocked(&player, &PlayerCore::trackStartBlocked);
            const auto before = countSelected();
            queue.restoreSnapshot(savedSnapshot, savedId, 0);
            QCOMPARE(player.queue().size(), 1);
            const auto restored = player.queue().first();
            QCOMPARE(restored.extensionListingId, trackA.extensionListingId);
            const auto route = host.serviceRouting()->routeTrack(restored);
            if (expectedConnection.isEmpty()) {
                QVERIFY(QTest::qWaitFor([&] { return !blocked.isEmpty() || countSelected() > before; }));
                QCOMPARE(countSelected(), before);
                QCOMPARE(route.status, ServiceRouteResult::Status::AccountNotSignedIn);
                QVERIFY(std::ranges::any_of(blocked, [](const auto &args) {
                    return args.at(0).toString().contains(u"owning account"_s);
                }));
            } else {
                QCOMPARE(route.connectionId, expectedConnection);
                QVERIFY(QTest::qWaitFor([&] { return countSelected() > before; }));
                const auto log = readResolveLog();
                const auto sent = std::ranges::find_if(log.rbegin(), log.rend(), [&](const auto &row) {
                    return row.value(u"listing"_s).toString() == trackA.extensionListingId;
                });
                QVERIFY(sent != log.rend());
                QCOMPARE(sent->value(u"connection"_s).toString(), expectedConnection);
                QCOMPARE(sent->value(u"item"_s).toString(), u"acct-a-secret-key"_s);
            }
            player.stop();
        };

        const auto checkPinnedActions = [&](bool shouldSend, const QString &expectedConnection = {}) {
            const auto actionLogPath = QFileInfo(resolveLogPath).dir().filePath(
                QFileInfo(resolveLogPath).completeBaseName() + u".actions"_s);
            const QByteArray before = readFile(actionLogPath);
            const auto invoke = [&](auto request) {
                std::optional<Async::Error> error;
                request([&](auto result) { error = result.error; });
                QVERIFY(QTest::qWaitFor([&] { return error.has_value(); }));
                if (shouldSend) QVERIFY2(error->isEmpty(), qPrintable(error->message));
                else QCOMPARE(error->code, u"needs_sign_in"_s);
            };
            ExtensionRadioSeed seed;
            seed.kind = u"item"_s;
            seed.id = u"acct-a-secret-key"_s;
            ExtensionPlaylistDiffOp op;
            op.op = u"add"_s;
            op.item = seed.id;
            invoke([&](auto done) { host.startExtensionRadio(extId, seed, {}, done, connA); });
            invoke([&](auto done) { host.listExtensionPlaylists(extId, {}, done, connA); });
            invoke([&](auto done) { host.readExtensionPlaylist(extId, u"playlist"_s, {}, done, connA); });
            invoke([&](auto done) {
                host.applyExtensionPlaylistDiff(extId, u"playlist"_s, u"1"_s, {op}, done, connA);
            });
            const QByteArray after = readFile(actionLogPath);
            if (!shouldSend) {
                QCOMPARE(after, before);
                return;
            }
            const auto requests = after.mid(before.size()).trimmed().split('\n');
            QCOMPARE(requests.size(), 4);
            for (const auto &line : requests) {
                QCOMPARE(QJsonDocument::fromJson(line).object().value(u"params"_s).toObject()
                    .value(u"connection"_s).toString(), expectedConnection);
            }
        };
        checkPinnedActions(false);
        checkRestoredQueue({});
        // PlaybackSources alternative ownership witness:
        // Admit an accepted private listing-of source whose listing instance names active B (connB)
        // while its persisted ops_observation_identity owner is A (connA). Under B, neither the
        // mismatched alternative nor A's own private alternative (recA -> lstA) is eligible.
        const std::string recAltMismatch = md::TypeId::mint("recording").format();
        const std::string lstAltMismatch = md::TypeId::mint("listing").format();
        {
            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.records = {
                makeRec(recAltMismatch, "Mismatched Alternative Track"),
                makeListing(lstAltMismatch, "youtube-music", "alt-mismatch-key", "account",
                    (extId + u"/"_s + connB + u"/recording/recording"_s).toStdString()),
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> committed;
            QVERIFY(owner.submit(nullptr, domain::CoreCommand{"s1-seed-alt-mismatch", std::move(batch), {}},
                [&](auto res) { committed = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 5000));
            QVERIFY2(committed->has_value(), committed->has_value() ? "" : committed->error().detail.c_str());
            insertListingOwner(owner, *corePath, lstAltMismatch, extId, connA, "alt-mismatch-key");
            linkListing(lstAltMismatch, recAltMismatch);
        }
        {
            namespace rt = muzaiten::runtime;
            const rt::SourceWindow mismatchWin{rt::SourceOccurrence{"alt-mismatch", recAltMismatch, {}, {}}, {}, {}};
            const auto availMismatch = rt::populateServiceAvailability(
                owner.sourceIndex(), mismatchWin, *host.serviceRouting());
            QVERIFY(!availMismatch.listings.contains(lstAltMismatch));
            const auto decMismatch = rt::decideSources(owner.sourceIndex(), mismatchWin, availMismatch, {});
            QVERIFY(decMismatch[0].has_value());
            QCOMPARE(decMismatch[0]->reason, rt::SourceReason::Unavailable);

            const rt::SourceWindow recAWin{rt::SourceOccurrence{"alt-a-under-b", recA, {}, {}}, {}, {}};
            const auto availAUnderB = rt::populateServiceAvailability(
                owner.sourceIndex(), recAWin, *host.serviceRouting());
            QVERIFY(!availAUnderB.listings.contains(lstA));
            const auto decAUnderB = rt::decideSources(owner.sourceIndex(), recAWin, availAUnderB, {});
            QVERIFY(decAUnderB[0].has_value());
            QCOMPARE(decAUnderB[0]->reason, rt::SourceReason::Unavailable);
        }

        // A captured track stays owned by A and cannot resolve on B's connection.
        {
            std::optional<Async::Result<PlayableSource>> blocked;
            host.resolver().resolve(trackA, ResolvePurpose::Play, QualityPolicy{},
                [&](auto r) { blocked = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return blocked.has_value(); }, 5000));
            QVERIFY(!blocked->ok());
            QCOMPARE(blocked->error.code, u"needs_sign_in"_s);
        }

        // Control: B's own track resolves normally on connB, confirming the extension is live.
        {
            Track trackB;
            trackB.path = MediaRef{extId, u"acct-b-control"_s}.toUri();
            trackB.extensionConnectionId = connB;
            std::optional<Async::Result<PlayableSource>> okB;
            host.resolver().resolve(trackB, ResolvePurpose::Play, QualityPolicy{},
                [&](auto r) { okB = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return okB.has_value(); }, 5000));
            QVERIFY2(okB->ok() && okB->value.has_value(),
                qPrintable(okB->error.code + u": "_s + okB->error.message));
            QCOMPARE(okB->value->connectionId, connB);
        }

        {
            const auto log = readResolveLog();
            QCOMPARE(log.size(), 3);
            for (const auto &entry : log) {
                if (entry.value(u"connection"_s).toString() == connB) {
                    QVERIFY(entry.value(u"item"_s).toString() != u"acct-a-secret-key"_s);
                    QVERIFY(entry.value(u"listing"_s).toString() != QString::fromStdString(lstA));
                }
            }
        }

        // Phase 3: Switch live helper back from B -> A (minting a fresh connection ID connA2 for the
        // same stable account A). Re-reading the ORIGINAL stored row lstA through a fresh LibraryReader
        // snapshot using live host.serviceRouting() must match and play pinned to connA2.
        {
            std::optional<Async::Result<ActionResult>> switchedBack;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-A"_s}},
                [&](auto r) { switchedBack = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return switchedBack.has_value(); }, 5000));
            QVERIFY2(switchedBack->ok() || switchedBack->error.code == u"stale_connection"_s,
                qPrintable(switchedBack->error.code + u": "_s + switchedBack->error.message));
        }
        QString connA2;
        QVERIFY(QTest::qWaitFor([&] {
            connA2 = host.activeConnectionId(extId);
            return !connA2.isEmpty() && connA2 != connB && connA2 != connA;
        }, 5000));
        QCOMPARE(host.serviceRouting()->extension(extId)->activeConnectionId, connA2);
        QCOMPARE(host.serviceRouting()->extension(extId)->activeAccountId, accountIdA);

        {
            const auto snapBack = readSnap(host.serviceRouting());
            QVERIFY(snapBack.has_value());
            const auto itemsBack = snapBack->items.value(snapBack->playlists.first().id);
            QCOMPARE(itemsBack.size(), 4);
            QCOMPARE(itemsBack[0].status, PlaylistItemStatus::Matched);
            QCOMPARE(itemsBack[0].trackPath, (MediaRef{extId, u"acct-a-secret-key"_s}.toUri()));
            QCOMPARE(itemsBack[0].routeIssue.kind, ListingRouteFailure::Kind::None);
            QVERIFY(snapBack->tracks.contains(itemsBack[0].occurrenceId));
            const Track trackAReturned = snapBack->tracks.value(itemsBack[0].occurrenceId);
            QCOMPARE(trackAReturned.extensionListingId, QString::fromStdString(lstA));
            QCOMPARE(trackAReturned.extensionConnectionId, connA2);

            std::optional<Async::Result<PlayableSource>> okA2;
            host.resolver().resolve(trackAReturned, ResolvePurpose::Play, QualityPolicy{},
                [&](auto r) { okA2 = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return okA2.has_value(); }, 5000));
            QVERIFY2(okA2->ok() && okA2->value.has_value(),
                qPrintable(okA2->error.code + u": "_s + okA2->error.message));
            QCOMPARE(okA2->value->connectionId, connA2);

            const auto log = readResolveLog();
            QCOMPARE(log.size(), 4);
            QCOMPARE(log[3].value(u"connection"_s).toString(), connA2);
            QCOMPARE(log[3].value(u"item"_s).toString(), u"acct-a-secret-key"_s);
            QCOMPARE(log[3].value(u"listing"_s).toString(), QString::fromStdString(lstA));

            std::optional<Async::Result<PlayableSource>> original;
            host.resolver().resolve(trackA, ResolvePurpose::Play, QualityPolicy{},
                [&](auto r) { original = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return original.has_value(); }, 5000));
            QVERIFY(original->ok());
            QCOMPARE(original->value->connectionId, connA2);
            QCOMPARE(readResolveLog().size(), 5);
        }

        checkRestoredQueue(host.activeConnectionId(extId));
        checkPinnedActions(true, host.activeConnectionId(extId));

        // PlaybackSources under returned Account A (connA2): A's own private alternative (lstA)
        // resolves pinned to connA2 and the mismatched alternative stays Unavailable.
        {
            namespace rt = muzaiten::runtime;
            const rt::SourceWindow recAWin{rt::SourceOccurrence{"alt-a-returned", recA, {}, {}}, {}, {}};
            const auto availA = rt::populateServiceAvailability(
                owner.sourceIndex(), recAWin, *host.serviceRouting());
            const auto decA = rt::decideSources(owner.sourceIndex(), recAWin, availA, {});
            QVERIFY(decA[0].has_value());
            QCOMPARE(decA[0]->reason, rt::SourceReason::ServiceAlternative);
            QVERIFY(decA[0]->actual != nullptr);
            QCOMPARE(decA[0]->actual->accepted.id, lstA);
            QCOMPARE(decA[0]->connection, std::optional<std::string>(connA2.toStdString()));
            QCOMPARE(decA[0]->extensionId, std::optional<std::string>(extId.toStdString()));

            const rt::SourceWindow mismatchWin{rt::SourceOccurrence{"alt-mismatch-under-a", recAltMismatch, {}, {}}, {}, {}};
            const auto availMismatch = rt::populateServiceAvailability(
                owner.sourceIndex(), mismatchWin, *host.serviceRouting());
            QVERIFY(!availMismatch.listings.contains(lstAltMismatch));
            const auto decMismatch = rt::decideSources(owner.sourceIndex(), mismatchWin, availMismatch, {});
            QVERIFY(decMismatch[0].has_value());
            QCOMPARE(decMismatch[0]->reason, rt::SourceReason::Unavailable);
        }

        // Signed-out legacy sentinel reports AccountNotSignedIn.
        {
            ExtensionRouteEntry signedOutEntry = *host.serviceRouting()->extension(extId);
            signedOutEntry.activeConnectionId.clear();
            signedOutEntry.activeAccountId.clear();
            signedOutEntry.activeAccountConnectionIds.clear();
            const auto signedOutTable = ServiceRoutingTable::build({signedOutEntry});
            const auto legacySignedOut = signedOutTable->routeAccountListing(
                extId, u"legacy-sentinel-key"_s, extId, u"media"_s, extId + u"/media/recording/recording"_s);
            QCOMPARE(legacySignedOut.status, ServiceRouteResult::Status::AccountNotSignedIn);
            QVERIFY(legacySignedOut.uri.isEmpty());
        }
    }

    // ExtensionCatalogueView preserves the manifest-declared service across both cold
    // first-page arrival (pending detail open) and warm resume (remembered detail) even
    // when the browse page returns items under the primary service (youtube-music vs youtube/channel).
    // Drives four live detail replies through RuntimeFixture and an offline helper process
    // using signal-driven waits (no fixed sleeps; runtime and helper startup bound total cost).
    void catalogueDetailPreservesDeclaredServiceAcrossPageAndResume()
    {
        namespace domain = muzaiten::domain;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        const QString extId = u"example.detailsvc"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));

        const QString detailLogPath = stateRoot.filePath(u"detail_requests.jsonl"_s);
        const QString scriptPath = QDir(extDir).filePath(u"detail_svc_fixture.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys

log_path = pathlib.Path(%1)
binding = {}

def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.detailsvc", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Detail Fixture"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        emit({"type": "notify", "name": "status",
              "data": {**binding, "capability": "catalogue", "state": "ready"}})
    elif t == "request":
        req_id = msg["id"]
        method = msg.get("method", "")
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [{
                "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
                "subject_kind": "recording",
                "listing": {"service": "youtube-music", "item": "video", "key": "dQw4w9WgXcQ",
                            "playable": True, "identifiers": ["youtube/video:dQw4w9WgXcQ"]},
                "fields": {"title": "Home Song", "duration_ms": 213000},
            }]
            pres = {"pm_version": 1, "components": [
                {"type": "heading", "text": "Home"},
                {"type": "list", "rows": [0]},
            ]}
            emit({"type": "reply", "id": req_id,
                  "result": {**binding, "items": items, "next": None, "presentation": pres}})
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            with log_path.open("a", encoding="utf-8") as fh:
                fh.write(json.dumps({
                    "service": ref.get("service", ""),
                    "item": ref.get("item", ""),
                    "key": ref.get("key", ""),
                }) + "\n")
            if ref.get("service") == "youtube" and ref.get("item") == "channel" and ref.get("key") == "UCuAXFkgsw1L7xaCfnd5JJOw":
                root = {
                    "ref": ref,
                    "subject_kind": "artist",
                    "fields": {"name": "Channel Artist"},
                }
                emit({"type": "reply", "id": req_id,
                      "result": {**binding, "item": root, "items": [], "next": None}})
            else:
                emit({"type": "reply", "id": req_id,
                      "error": {**binding, "code": "not_found", "message": "Unexpected service reference"}})
        elif method == "actions.invoke" and params.get("action") == "set-readiness":
            state = (params.get("input") or {}).get("text", "ready")
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": "catalogue", "state": state}})
            emit({"type": "reply", "id": req_id,
                  "result": {**binding, "kind": "message", "text": state}})
        else:
            emit({"type": "reply", "id": req_id, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{detailLogPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile py(scriptPath);
            QVERIFY(py.open(QIODevice::WriteOnly));
            QCOMPARE(py.write(script), script.size());
            py.close();
            QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }

        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Detail Service Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, scriptPath}, {u"args"_s, QJsonArray{}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"actions"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{{u"id"_s, u"set-readiness"_s}, {u"label"_s, u"Set Readiness"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}}}},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
            {u"service_items"_s, QJsonObject{
                {u"release"_s, QJsonObject{{u"item"_s, u"album"_s}}},
                {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
            }},
        };
        {
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
            QCOMPARE(mf.write(bytes), bytes.size());
        }

        const QString oldRoot = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        qputenv("MUZAITEN_STATE_ROOT", stateRoot.path().toUtf8());
        const QScopeGuard restoreEnv([oldRoot] {
            if (oldRoot.isEmpty()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", oldRoot.toUtf8());
        });

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000), qPrintable(runtime.startupError()));
        auto *extHost = runtime.core().extensionHost();
        QVERIFY(extHost != nullptr);

        auto waitSignal = [](auto *sender, auto signal, auto &&pred, int timeoutMs = 5000) -> bool {
            if (pred()) return true;
            QEventLoop loop;
            QTimer timer;
            timer.setSingleShot(true);
            QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
            const auto conn = QObject::connect(sender, signal, &loop, [&] {
                if (pred()) loop.quit();
            });
            timer.start(timeoutMs);
            loop.exec();
            QObject::disconnect(conn);
            return pred();
        };

        auto isCatalogueReady = [&] {
            for (const auto &st : extHost->extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == u"catalogue"_s && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        };

        QVERIFY(waitSignal(extHost, &ExtensionHost::extensionsChanged, [&] {
            return extHost->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY(extHost->setEnabled(extId, true));
        QVERIFY(extHost->handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(waitSignal(extHost, &ExtensionHost::extensionsChanged, isCatalogueReady));

        ExtensionStatus extStatus;
        for (const auto &st : extHost->extensions()) {
            if (st.id == extId) { extStatus = st; break; }
        }
        QCOMPARE(extStatus.id, extId);
        QVERIFY(!extStatus.destinations.isEmpty());

        auto readDetailLog = [&]() -> QVector<QJsonObject> {
            QVector<QJsonObject> rows;
            QFile f(detailLogPath);
            if (!f.open(QIODevice::ReadOnly)) return rows;
            while (!f.atEnd()) {
                const QByteArray line = f.readLine().trimmed();
                if (!line.isEmpty()) rows.append(QJsonDocument::fromJson(line).object());
            }
            return rows;
        };

        ExtensionCatalogueView view(&runtime.client(), nullptr);
        view.setExtensions(extHost->extensions());

        int detailUpdates = 0;
        int failedUpdates = 0;
        QString lastFailure;
        QObject tracker;
        QObject::connect(&runtime.client(), &CoreClient::catalogueUpdated, &tracker,
            [&](const ExtensionCatalogue::Update &u) {
                if (!u.reply.ok()) {
                    ++failedUpdates;
                    lastFailure = u.reply.error.code;
                } else if (u.reply.value && std::holds_alternative<ExtensionCatalogue::Item>(u.reply.value->content)) {
                    ++detailUpdates;
                }
            });

        // Step 1: Cold openItemDetail enqueues pending detail, receives first page with youtube-music items,
        // and must still send catalogue.detail with youtube/channel.
        view.openItemDetail(extStatus, SubjectKind::Artist, u"UCuAXFkgsw1L7xaCfnd5JJOw"_s, u"Channel Artist"_s);
        QVERIFY(waitSignal(&runtime.client(), &CoreClient::catalogueUpdated, [&] { return detailUpdates >= 1; }));
        QVERIFY(std::ranges::any_of(view.findChildren<QLabel *>(), [](QLabel *lbl) {
            return lbl->text() == u"Channel Artist"_s;
        }));
        {
            const auto log = readDetailLog();
            QCOMPARE(log.size(), 1);
            QCOMPARE(log[0].value(u"service"_s).toString(), u"youtube"_s);
            QCOMPARE(log[0].value(u"item"_s).toString(), u"channel"_s);
            QCOMPARE(log[0].value(u"key"_s).toString(), u"UCuAXFkgsw1L7xaCfnd5JJOw"_s);
        }

        // Step 2: Suspend while viewing youtube/channel detail, invalidate the live route via a real
        // readiness dip (preserving m_rememberedDetail), then restore readiness and resumeOrOpen ->
        // cold resume must preserve youtube/channel.
        view.suspend();
        {
            const int failuresBefore = failedUpdates;
            std::optional<Async::Result<ActionResult>> dipped;
            QEventLoop dipLoop;
            QTimer dipTimer;
            dipTimer.setSingleShot(true);
            QObject::connect(&dipTimer, &QTimer::timeout, &dipLoop, &QEventLoop::quit);
            const auto dipReady = [&] { return failedUpdates > failuresBefore && dipped.has_value() && dipped->ok(); };
            const auto dipConn = QObject::connect(&runtime.client(), &CoreClient::catalogueUpdated, &dipLoop, [&] {
                if (dipReady()) dipLoop.quit();
            });
            extHost->invokeAction(extId, u"set-readiness"_s, {{u"text"_s, u"unavailable"_s}},
                [&](auto r) {
                    dipped = std::move(r);
                    if (dipReady()) dipLoop.quit();
                });
            if (!dipReady()) {
                dipTimer.start(5000);
                dipLoop.exec();
            }
            QObject::disconnect(dipConn);
            QVERIFY(dipReady());

            std::optional<Async::Result<ActionResult>> restored;
            QEventLoop restoreLoop;
            QTimer restoreTimer;
            restoreTimer.setSingleShot(true);
            QObject::connect(&restoreTimer, &QTimer::timeout, &restoreLoop, &QEventLoop::quit);
            const auto restoreReady = [&] { return isCatalogueReady() && restored.has_value() && restored->ok(); };
            const auto restoreConn = QObject::connect(extHost, &ExtensionHost::extensionsChanged, &restoreLoop, [&] {
                if (restoreReady()) restoreLoop.quit();
            });
            extHost->invokeAction(extId, u"set-readiness"_s, {{u"text"_s, u"ready"_s}},
                [&](auto r) {
                    restored = std::move(r);
                    if (restoreReady()) restoreLoop.quit();
                });
            if (!restoreReady()) {
                restoreTimer.start(5000);
                restoreLoop.exec();
            }
            QObject::disconnect(restoreConn);
            QVERIFY(restoreReady());
        }
        view.resumeOrOpen(extStatus, extStatus.destinations.first());
        QVERIFY(waitSignal(&runtime.client(), &CoreClient::catalogueUpdated, [&] { return detailUpdates >= 2; }));

        // Step 3: Warm cached-tab resume (m_ready && !m_route.isNull() with cached youtube-music browse items
        // inside resumeOrOpen) -> must also preserve youtube/channel.
        ExtensionCatalogueView warmView(&runtime.client(), nullptr);
        ExtensionStatus staleStatus = extStatus;
        staleStatus.state = ExtensionStatus::State::Disabled;
        warmView.setExtensions({staleStatus});
        int warmDetailUpdates = 0;
        QObject warmTracker;
        QObject::connect(&runtime.client(), &CoreClient::catalogueUpdated, &warmTracker,
            [&](const ExtensionCatalogue::Update &u) {
                if (u.reply.ok() && u.reply.value
                    && std::holds_alternative<ExtensionCatalogue::Item>(u.reply.value->content)) {
                    ++warmDetailUpdates;
                }
            });
        warmView.openItemDetail(staleStatus, SubjectKind::Artist, u"UCuAXFkgsw1L7xaCfnd5JJOw"_s, u"Channel Artist"_s);
        QVERIFY(waitSignal(&runtime.client(), &CoreClient::catalogueUpdated, [&] { return warmDetailUpdates >= 1; }));
        QVERIFY(std::ranges::any_of(warmView.findChildren<QLabel *>(), [](QLabel *lbl) {
            return lbl->text() == u"Channel Artist"_s;
        }));
        warmView.suspend();
        warmView.setExtensions({staleStatus});
        warmView.resumeOrOpen(staleStatus, staleStatus.destinations.first());
        QVERIFY(waitSignal(&runtime.client(), &CoreClient::catalogueUpdated, [&] { return warmDetailUpdates >= 2; }));

        {
            const auto log = readDetailLog();
            QCOMPARE(log.size(), 4);
            for (const auto &entry : log) {
                QCOMPARE(entry.value(u"service"_s).toString(), u"youtube"_s);
                QCOMPARE(entry.value(u"item"_s).toString(), u"channel"_s);
                QCOMPARE(entry.value(u"key"_s).toString(), u"UCuAXFkgsw1L7xaCfnd5JJOw"_s);
            }
        }

        // The warm route belongs to the active account. An item key pinned to
        // another connection must be refused before catalogue.detail is sent.
        const int updatesBefore = detailUpdates + failedUpdates;
        warmView.openItemDetail(staleStatus, SubjectKind::Artist, u"UCuAXFkgsw1L7xaCfnd5JJOw"_s,
            u"Channel Artist"_s, u"another-account-connection"_s);
        QVERIFY(waitSignal(&runtime.client(), &CoreClient::catalogueUpdated,
            [&] { return detailUpdates + failedUpdates > updatesBefore; }));
        QCOMPARE(lastFailure, u"needs_sign_in"_s);
        QCOMPARE(readDetailLog().size(), 4);
    }

    void observationV29UpgradePreservesIdsAndCollisionRows()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);

        const QString extId = u"example.v29"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString resolveLog = stateRoot.filePath(u"v29_resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, extDir, resolveLog, true));
        {
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::ReadWrite));
            auto obj = QJsonDocument::fromJson(mf.readAll()).object();
            obj.insert(u"services"_s, QJsonArray{u"youtube-music"_s});
            obj.insert(u"service_items"_s, QJsonObject{{u"recording"_s, QJsonObject{
                {u"service"_s, u"youtube-music"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}}});
            const auto encoded = QJsonDocument(obj).toJson(QJsonDocument::Compact);
            QVERIFY(mf.resize(0) && mf.seek(0) && mf.write(encoded) == encoded.size());
        }

        SettingsStore v29Settings(stateRoot.filePath(u"v29-settings.sqlite"_s));
        ExtensionHost v29Host(ExtensionHost::defaultPaths(stores.profile()), v29Settings);
        const auto closeV29Host = qScopeGuard([&] {
            bool hostClosed = false;
            v29Host.shutdown(std::chrono::milliseconds(1500), [&](bool) { hostClosed = true; });
            (void)QTest::qWaitFor([&] { return hostClosed; }, 5000);
        });
        QVERIFY(QTest::qWaitFor([&] {
            return v29Host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(v29Host.setEnabled(extId, true), qPrintable(v29Host.lastError()));
        QVERIFY(v29Host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = v29Host.activeConnectionId(extId); return !connA.isEmpty(); }));

        const std::string recOk = md::TypeId::mint("recording").format();
        const std::string lstOk = md::TypeId::mint("listing").format();
        const std::string recColTrack = md::TypeId::mint("recording").format();
        const std::string lstColTrack = md::TypeId::mint("listing").format();
        const std::string recColRec = md::TypeId::mint("recording").format();
        const std::string lstColRec = md::TypeId::mint("listing").format();
        const std::string recPub = md::TypeId::mint("recording").format();
        const std::string lstPub = md::TypeId::mint("listing").format();
        std::string listenerId;
        std::string writerOrigin;

        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);

            const auto snap = domain::CoreStore::open(*corePath);
            QVERIFY(snap);
            const auto install = snap->installation();
            QVERIFY(install);
            listenerId = install->listener;
            writerOrigin = install->writerOrigin;
            const auto nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());

            auto makeAnchor = [](std::string_view eid) {
                auto m = md::object();
                md::setMember(m, "id", md::stringValue(eid));
                return md::encodeRecord(m);
            };
            auto makeListing = [](std::string_view lid, std::string_view scope, std::string_view key,
                                  std::string_view instance) {
                auto m = md::object();
                md::setMember(m, "id", md::stringValue(lid));
                md::setMember(m, "scope", md::stringValue(scope));
                md::setMember(m, "service", md::stringValue("youtube-music"));
                md::setMember(m, "key", md::stringValue(key));
                if (!instance.empty()) md::setMember(m, "instance", md::stringValue(instance));
                return md::encodeRecord(m);
            };
            auto makeLink = [&](std::string_view from, std::string_view to) {
                auto m = md::object();
                md::setMember(m, "id", md::stringValue(md::TypeId::mint("link").format()));
                md::setMember(m, "origin", md::stringValue(writerOrigin));
                md::setMember(m, "from", md::stringValue(from));
                md::setMember(m, "relation", md::stringValue("listing-of"));
                md::setMember(m, "to", md::stringValue(to));
                md::setMember(m, "state", md::stringValue("accepted"));
                md::setMember(m, "at", md::Value{nowMs});
                md::setMember(m, "supersedes", md::Value{md::Value::Array{}});
                return md::encodeRecord(m);
            };

            domain::AdmitCatalogue batch;
            batch.origin = writerOrigin;
            for (const auto &r : {recOk, recColTrack, recColRec, recPub})
                batch.records.push_back({md::RecordKind::Recording, makeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing, makeListing(lstOk, "account", "vid-ok",
                (extId + u"/"_s + connA + u"/video/recording"_s).toStdString())});
            batch.records.push_back({md::RecordKind::Listing, makeListing(lstColTrack, "account", "vid-col",
                (extId + u"/"_s + connA + u"/video/track"_s).toStdString())});
            batch.records.push_back({md::RecordKind::Listing, makeListing(lstColRec, "account", "vid-col",
                (extId + u"/"_s + connA + u"/video/recording"_s).toStdString())});
            batch.records.push_back({md::RecordKind::Listing, makeListing(lstPub, "public", "pub-held-1", {})});
            batch.records.push_back({md::RecordKind::Link, makeLink(lstOk, recOk)});
            batch.records.push_back({md::RecordKind::Link, makeLink(lstColRec, recColRec)});
            batch.records.push_back({md::RecordKind::Link, makeLink(lstPub, recPub)});

            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
            QVERIFY(owner.submit(this, domain::CoreCommand{"v29-seed", std::move(batch), {}},
                [&](auto r) { res = std::move(r); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> rated;
            QVERIFY(owner.submit(this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                domain::EditAnnotation{listenerId, recColRec, static_cast<std::int64_t>(nowMs), domain::RatingEdit{90U}}, {}},
                [&](auto r) { rated = std::move(r); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return rated.has_value(); }));
            QVERIFY2(*rated, rated->error().detail.c_str());

            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        // Downgrade core.sqlite schema to exact v29 layout with both non-colliding and colliding subject_kind rows.
        const auto runSql = [&](const QString &dbFile, const char *sql) {
            sqlite3 *db = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(dbFile).constData(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            char *err = nullptr;
            const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
            const QString msg = err ? QString::fromUtf8(err) : QString{};
            if (err) sqlite3_free(err);
            QVERIFY2(rc == SQLITE_OK, qPrintable(msg));
        };
        const auto queryInt = [&](const QString &dbFile, const char *sql) -> qint64 {
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(QFile::encodeName(dbFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
                return -1;
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
        };

        const QString dbFile = corePath->filePath();
        const QString downgradeSql = QStringLiteral(
            "DROP TABLE ops_observation_identity;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_del;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_del;"
            "DROP TABLE IF EXISTS ops_file_summary_pending;"
            "DROP TABLE ops_observation_identity_v29;"
            "DROP TABLE ops_local_credit_artist;"
            "DROP TABLE IF EXISTS ops_artwork_index;"
            "DELETE FROM ops_portable_listing_key WHERE instance = '';"
            "%1;"
            "INSERT INTO ops_observation_identity VALUES('%2','%3','youtube-music','video','vid-ok',1,'recording','%4');"
            "INSERT INTO ops_observation_identity VALUES('%2','%3','youtube-music','video','vid-ok',1,'listing','%5');"
            "INSERT INTO ops_observation_identity VALUES('%2','%3','youtube-music','video','vid-col',0,'listing','%6');"
            "INSERT INTO ops_observation_identity VALUES('%2','%3','youtube-music','video','vid-col',1,'listing','%7');"
            "PRAGMA user_version = 29;"
            "PRAGMA wal_checkpoint(TRUNCATE);")
            .arg(QString::fromUtf8(domain::detail::observationSchema[0]),
                 extId, connA, QString::fromStdString(recOk), QString::fromStdString(lstOk),
                 QString::fromStdString(lstColTrack), QString::fromStdString(lstColRec));
        runSql(dbFile, downgradeSql.toUtf8().constData());
        QCOMPARE(queryInt(dbFile, "PRAGMA user_version"), qint64(29));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_portable_listing_key WHERE instance = ''"), qint64(0));

        // Read-only open at v29 must succeed without altering database bytes.
        const QByteArray bytesBeforeRo = QCryptographicHash::hash(readFile(dbFile), QCryptographicHash::Sha256);
        {
            const auto ro = domain::CoreStore::open(*corePath);
            QVERIFY2(ro.has_value(), ro ? "" : ro.error().detail.c_str());
            const auto heldOk = ro->find(recOk);
            QVERIFY(heldOk && heldOk->has_value());
            const auto heldPub = ro->recordingForHeldListing(lstPub);
            QVERIFY(heldPub && heldPub->has_value());
            QCOMPARE(**heldPub, recPub);
        }
        QCOMPARE(QCryptographicHash::hash(readFile(dbFile), QCryptographicHash::Sha256), bytesBeforeRo);

        // Writer open upgrades v29 -> v30 losslessly.
        std::optional<domain::CoreResult<void>> upgraded;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto r) { upgraded = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return upgraded.has_value(); }));
        QVERIFY2(*upgraded, upgraded->error().detail.c_str());

        bool flushed = false;
        owner.flush(this, [&](bool) { flushed = true; });
        QVERIFY(QTest::qWaitFor([&] { return flushed; }));
        runSql(dbFile, "PRAGMA wal_checkpoint(TRUNCATE);");

        // Header bytes 60..63 and PRAGMA user_version must both report the current schema version.
        QCOMPARE(queryInt(dbFile, "PRAGMA user_version"), qint64(domain::detail::schemaVersion));
        const QByteArray rawHeader = readFile(dbFile).left(68);
        QCOMPARE(rawHeader.size(), 68);
        const quint32 headerVersion = (static_cast<quint32>(static_cast<unsigned char>(rawHeader[60])) << 24)
            | (static_cast<quint32>(static_cast<unsigned char>(rawHeader[61])) << 16)
            | (static_cast<quint32>(static_cast<unsigned char>(rawHeader[62])) << 8)
            | static_cast<quint32>(static_cast<unsigned char>(rawHeader[63]));
        QCOMPARE(headerVersion, quint32(domain::detail::schemaVersion));

        // Lossless v29 retention preserves all 4 original rows; active table holds only non-colliding scope=1 rows.
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29"), qint64(4));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope = 1"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE opaque_key = 'vid-col'"), qint64(0));
        QCOMPARE(queryInt(dbFile,
            "SELECT count(*) FROM ops_portable_listing_key WHERE service='youtube-music' AND instance='' AND opaque_key='pub-held-1'"),
            qint64(1));

        const auto storeV30 = domain::CoreStore::open(*corePath);
        QVERIFY(storeV30);
        const auto okRecLookup = storeV30->observationIdentity(
            ObservationIdentity::accountCoordinate(extId, connA, {u"youtube-music"_s, u"video"_s, u"vid-ok"_s},
                                                   md::RecordKind::Recording));
        QVERIFY(okRecLookup && okRecLookup->has_value());
        QCOMPARE(**okRecLookup, recOk);
        const auto okLstLookup = storeV30->observationIdentity(
            ObservationIdentity::accountCoordinate(extId, connA, {u"youtube-music"_s, u"video"_s, u"vid-ok"_s},
                                                   md::RecordKind::Listing));
        QVERIFY(okLstLookup && okLstLookup->has_value());
        QCOMPARE(**okLstLookup, lstOk);

        // Collision lookup and observation admission both refuse cleanly, increment counter, and mint zero records.
        const auto refusalsBefore = domain::CoreStore::observationCollisionRefusals();
        const auto frontierBefore = storeV30->installation()->frontier;
        const auto colKey = ObservationIdentity::accountCoordinate(
            extId, connA, {u"youtube-music"_s, u"video"_s, u"vid-col"_s}, md::RecordKind::Listing);
        const auto colLookup = storeV30->observationIdentity(colKey);
        QVERIFY(!colLookup.has_value());
        QCOMPARE(colLookup.error().code, domain::CoreErrorCode::Rejected);
        QCOMPARE(colLookup.error().detail, std::string("observation_identity_collision"));
        QVERIFY(domain::CoreStore::observationCollisionRefusals() > refusalsBefore);

        const auto refusalsBeforeAdmit = domain::CoreStore::observationCollisionRefusals();
        Track colTrack;
        colTrack.path = MediaRef{extId, u"vid-col"_s}.toUri();
        colTrack.title = u"Colliding Track"_s;
        colTrack.extensionConnectionId = connA;
        auto admitCol = v29Host.prepareExtensionTrackObservation(colTrack);
        QVERIFY2(admitCol.has_value(), admitCol ? "" : qPrintable(admitCol.error()));
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> colAdmitRes;
        QVERIFY(owner.submit(this, domain::CoreCommand{"v29-col-admit", std::move(*admitCol), {}},
            [&](auto r) { colAdmitRes = std::move(r); }).has_value());
        QVERIFY(QTest::qWaitFor([&] { return colAdmitRes.has_value(); }));
        QVERIFY(!colAdmitRes->has_value());
        QCOMPARE(colAdmitRes->error().code, domain::CoreErrorCode::Rejected);
        QCOMPARE(colAdmitRes->error().detail, std::string("observation_identity_collision"));
        QVERIFY(domain::CoreStore::observationCollisionRefusals() > refusalsBeforeAdmit);

        const auto storeAfter = domain::CoreStore::open(*corePath);
        QVERIFY(storeAfter);
        QCOMPARE(storeAfter->installation()->frontier, frontierBefore);

        // Held reads, ratings, and held-listing resolution continue working through original IDs.
        const auto heldColRec = storeAfter->recordingForHeldListing(lstColRec);
        QVERIFY(heldColRec && heldColRec->has_value());
        QCOMPARE(**heldColRec, recColRec);
        const auto ratings = storeAfter->activeRatings(listenerId, std::span<const std::string>{&recColRec, 1});
        QVERIFY(ratings && ratings->size() == 1);
        QCOMPARE(ratings->front().score, 90U);

        bool closed = false;
        owner.close([&] { closed = true; });
        QVERIFY(QTest::qWaitFor([&] { return closed; }));

        // Future schema version is refused cleanly with UnknownSchema without mutating the file.
        const auto futureGen = domain::GenerationId::mint();
        const auto futureCore = domain::CorePath::checked(stores.profile(), futureGen);
        QVERIFY(futureCore);
        QVERIFY(QDir().mkpath(QFileInfo(futureCore->filePath()).dir().absolutePath()));
        QVERIFY(QFile::copy(dbFile, futureCore->filePath()));
        const QByteArray futureSql = QByteArray("PRAGMA user_version = ")
            + QByteArray::number(domain::detail::schemaVersion + 1)
            + "; PRAGMA wal_checkpoint(TRUNCATE);";
        runSql(futureCore->filePath(), futureSql.constData());
        const auto refusedFuture = domain::CoreStore::open(*futureCore);
        QVERIFY(!refusedFuture.has_value());
        QCOMPARE(refusedFuture.error().code, domain::CoreErrorCode::UnknownSchema);
    }

    void playbackAdmissionKeepsStatedIsrcAndNameOnlyCredit()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"sample.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString ytmId = u"example.ytm.obs"_s;
        const QString qobuzId = u"example.qobuz.obs"_s;
        const QString helperPath = binDir + u"/obs_helper.py"_s;
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys

mode = sys.argv[1]
ext_id = sys.argv[2]
wav_uri = pathlib.Path(%1).as_uri()
next_req = 1
binding = {}
isrc_calls = 0

def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

def open_account():
    global next_req
    rid = next_req
    next_req += 1
    emit({"type": "request", "id": rid, "method": "connections.open",
          "params": {"account": f"acct-{mode}", "name": f"Account {mode}"}, "deadline_ms": 4000})

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"},
              "capabilities": msg["granted"]})
        if "connections" in msg["granted"]:
            open_account()
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "next": None,
                "items": [{
                    "ref": {"service": "youtube", "item": "video", "key": "PubVid12345"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PubVid12345",
                                "scope": "public", "playable": True,
                                "identifiers": ["youtube/video:PubVid12345"]},
                    "fields": {"title": "Public Proved Song", "identifiers": ["isrc:GBARL9300135"]}
                }]
            }})
        elif m == "media.resolve":
            item = p.get("item", "")
            if mode == "qobuz":
                meta = {"title": "Qobuz Track", "artist": "Qobuz Name Artist", "duration_ms": 210000, "isrc": "USRC17607839"}
            elif item == "IsrcBackfill":
                isrc_calls += 1
                meta = {"title": "Same Title", "artist": "Same Artist", "duration_ms": 123000}
                if isrc_calls >= 2:
                    meta["isrc"] = "GBARL9300135"
            elif item == "PubVid12345":
                meta = {"title": "Public Proved Song", "artist": "Public Name Artist", "duration_ms": 200000, "isrc": "GBARL9300135"}
            else:
                meta = {"title": "Observed Track", "artist": "Local Only Artist", "duration_ms": 195000, "isrc": "GBARL9300135"}
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": meta,
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1))).toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }

        const auto writeManifest = [&](const QString &extId, const QString &mode, const QJsonArray &services,
                                       const QJsonObject &serviceItems, const QJsonArray &caps,
                                       const QJsonArray &optCaps) {
            QJsonObject m{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{mode, extId}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, caps}, {u"optional_capabilities"_s, optCaps},
                {u"services"_s, services}, {u"service_items"_s, serviceItems},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        writeManifest(ytmId, u"ytm"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s},
            QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
            },
            QJsonArray{u"connections"_s, u"media.resolve"_s}, QJsonArray{capability});
        writeManifest(qobuzId, u"qobuz"_s, QJsonArray{u"qobuz"_s},
            QJsonObject{
                {u"track"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
            },
            QJsonArray{u"connections"_s, u"media.resolve"_s}, QJsonArray{});

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(ytmId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY2(host.setEnabled(qobuzId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, ytmId}}).value(u"ok"_s).toBool());
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, qobuzId}}).value(u"ok"_s).toBool());
        QString ytmConn, qobuzConn;
        QVERIFY(QTest::qWaitFor([&] {
            ytmConn = host.activeConnectionId(ytmId);
            qobuzConn = host.activeConnectionId(qobuzId);
            return !ytmConn.isEmpty() && !qobuzConn.isEmpty();
        }));

        const QString dbFile = corePath->filePath();
        const auto queryStr = [&](const QString &sql) -> QString {
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(QFile::encodeName(dbFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
                return {};
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, sql.toUtf8().constData(), -1, &stmt, nullptr) != SQLITE_OK) return {};
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            if (sqlite3_step(stmt) != SQLITE_ROW) return {};
            const auto *txt = sqlite3_column_text(stmt, 0);
            return txt ? QString::fromUtf8(reinterpret_cast<const char *>(txt)) : QString{};
        };

        // Part A: Unproved YTM playback -> account scope (connA), stated ISRC preserved, name-only credit in
        // ops_local_credit_artist, zero host-minted IDs, zero case-folded artist rows, accepted listing-of, no identified-by.
        Track unproved;
        unproved.path = MediaRef{ytmId, u"UnprovedVid"_s}.toUri();
        unproved.extensionConnectionId = ytmConn;
        player.resetQueue({unproved});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return player.currentTrack().isrc == u"GBARL9300135"_s; }));
        QCOMPARE(player.currentTrack().artistName, u"Local Only Artist"_s);

        QString acctRecId, acctLstId;
        QVERIFY(QTest::qWaitFor([&] {
            acctRecId = queryStr(QStringLiteral(
                "SELECT public_id FROM ops_observation_identity "
                "WHERE scope=1 AND extension='%1' AND account='%2' AND service='youtube' AND item='video' "
                "AND opaque_key='UnprovedVid' AND record_kind='recording'").arg(ytmId, ytmConn));
            acctLstId = queryStr(QStringLiteral(
                "SELECT public_id FROM ops_observation_identity "
                "WHERE scope=1 AND extension='%1' AND account='%2' AND service='youtube-music' AND item='video' "
                "AND opaque_key='UnprovedVid' AND record_kind='listing'").arg(ytmId, ytmConn));
            return acctRecId.startsWith(u"recording_"_s) && acctLstId.startsWith(u"listing_"_s);
        }));
        QCOMPARE(queryStr(u"SELECT count(*) FROM ops_observation_identity WHERE record_kind='artist'"_s), u"0"_s);
        QCOMPARE(queryStr(u"SELECT count(*) FROM ops_observation_identity WHERE account='media'"_s), u"0"_s);
        QCOMPARE(queryStr(u"SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='UnprovedVid'"_s), u"0"_s);

        const QString localArtistId = queryStr(QStringLiteral(
            "SELECT artist_id FROM ops_local_credit_artist WHERE subject_id='%1' AND slot_index=0 AND credit_name='Local Only Artist'")
            .arg(acctRecId));
        QVERIFY(localArtistId.startsWith(u"artist_"_s));

        std::string listingOfLinkId;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto artistHolding = core->find(localArtistId.toStdString());
            QVERIFY(artistHolding && *artistHolding);
            const auto artistBody = md::decodeRecord((*artistHolding)->body);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(artistBody, "name"))), u"Local Only Artist"_s);

            const auto evs = core->evidenceFor(acctRecId.toStdString(), "private-metadata/1", 10);
            QVERIFY(evs && !evs->empty());
            const auto evBody = md::decodeRecord(evs->front().body);
            const auto *val = md::member(evBody, "value");
            QVERIFY(val && !md::member(*val, "supplier"));
            const auto *fields = md::member(*val, "fields");
            QVERIFY(fields);
            const auto *ids = md::get<md::Value::Array>(md::member(*fields, "identifiers"));
            QVERIFY(ids && ids->size() == 1);
            QCOMPARE(QString::fromStdString(std::string(md::text(&ids->front()))), u"isrc:GBARL9300135"_s);

            const auto head = core->linkHeads({acctLstId.toStdString(), "listing-of",
                                               domain::EntityTarget{acctRecId.toStdString()}});
            QVERIFY(head && head->state == domain::LinkState::Accepted && head->heads.ids.size() == 1);
            listingOfLinkId = head->heads.ids.front();
            QCOMPARE(queryStr(u"SELECT count(*) FROM link_key WHERE relation='identified-by'"_s), u"0"_s);
        }

        // Verify URI-only cache and queue hints carry no new identifier evidence (no ISRC written there).
        bool queueFlushed = false;
        runtime.core().queueSession()->flushCoreQueue([&](bool ok) { queueFlushed = ok; });
        QVERIFY(QTest::qWaitFor([&] { return queueFlushed; }));
        const QByteArray uriCacheBytes = readFile(stores.profile().cache + u"/extension-metadata-v1.json"_s);
        QVERIFY(!uriCacheBytes.contains("GBARL9300135"));
        QVERIFY(!uriCacheBytes.contains("\"isrc\""));
        QCOMPARE(queryStr(u"SELECT count(*) FROM ops_queue_occurrence_hint WHERE instr(cast(body as text),'GBARL9300135')>0"_s), u"0"_s);

        // Verify ISRC-only backfill notification fires in PlayerCore when resolve #2 supplies only ISRC.
        {
            Track isrcOnly;
            isrcOnly.path = MediaRef{ytmId, u"IsrcBackfill"_s}.toUri();
            isrcOnly.title = u"Same Title"_s;
            isrcOnly.artistName = u"Same Artist"_s;
            isrcOnly.durationMs = 123000;
            isrcOnly.extensionConnectionId = ytmConn;
            player.resetQueue({isrcOnly});
            player.playAt(0);
            QVERIFY(QTest::qWaitFor([&] { return player.currentTrack().title == u"Same Title"_s
                && player.activeSource().connectionId == ytmConn; }));
            QVERIFY(player.currentTrack().isrc.isEmpty());

            QSignalSpy backfilled(&player, &PlayerCore::extensionTrackMetadataBackfilled);
            player.playAt(0);
            QVERIFY(QTest::qWaitFor([&] { return player.currentTrack().isrc == u"GBARL9300135"_s; }));
            QVERIFY(backfilled.size() >= 1);
        }

        // Part B: Checked public catalogue proof -> public observation (scope=0), catalogue-metadata/1,
        // accepted listing-of, candidate identified-by from stated ISRC.
        ExtensionConnectionRef ytmConnRef;
        for (const auto &st : host.extensions()) {
            if (st.id != ytmId) continue;
            for (const auto &c : st.connections) {
                if (c.connected && !c.retired) { ytmConnRef = c.ref; break; }
            }
        }
        QVERIFY(!ytmConnRef.id.isEmpty());
        {
            QObject browseOwner;
            Replies browse;
            host.requestCatalogue(browseOwner, ytmId, ytmConnRef, Browse{u"library"_s, {}}, browse.receive());
            QVERIFY2(browse.ready() && browse.page(), qPrintable(browse.error()));
        }

        Track pubTrack;
        pubTrack.path = MediaRef{ytmId, u"PubVid12345"_s}.toUri();
        pubTrack.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s,
            .key = u"PubVid12345"_s,
            .ownerExtension = {},
            .ownerAccount = {},
            .instance = {},
            .accountScoped = false,
        };
        pubTrack.title = u"Public Proved Song"_s;
        pubTrack.artistName = u"Public Name Artist"_s;
        pubTrack.isrc = u"GBARL9300135"_s;
        player.resetQueue({pubTrack});
        player.playAt(0);

        QString pubRecQ, pubLstQ;
        QVERIFY(QTest::qWaitFor([&] {
            pubRecQ = queryStr(u"SELECT public_id FROM ops_observation_identity "
                               "WHERE scope=0 AND extension='' AND account='' AND service='youtube' AND item='video' "
                               "AND opaque_key='PubVid12345' AND record_kind='recording'"_s);
            pubLstQ = queryStr(u"SELECT public_id FROM ops_observation_identity "
                               "WHERE scope=0 AND extension='' AND account='' AND service='youtube-music' AND item='video' "
                               "AND opaque_key='PubVid12345' AND record_kind='listing'"_s);
            return pubRecQ.startsWith(u"recording_"_s) && pubLstQ.startsWith(u"listing_"_s);
        }));
        const std::string pubRecId = pubRecQ.toStdString();
        const std::string pubLstId = pubLstQ.toStdString();
        std::string pubIdByLinkId;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto lstHolding = core->find(pubLstId);
            QVERIFY(lstHolding && *lstHolding);
            const auto lstBody = md::decodeRecord((*lstHolding)->body);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(lstBody, "scope"))), u"public"_s);
            QVERIFY(!md::member(lstBody, "instance"));

            const auto catEv = core->evidenceFor(pubRecId, "catalogue-metadata/1", 10);
            QVERIFY(catEv && !catEv->empty());
            const auto catBody = md::decodeRecord(catEv->front().body);
            QVERIFY(!md::member(catBody, "class"));
            const auto *attr = md::member(catBody, "attribution");
            QVERIFY(attr);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*attr, "scope"))), u"public"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*attr, "key"))), u"youtube/video:PubVid12345"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*attr, "ref"))), QString::fromStdString(pubLstId));

            const auto loHead = core->linkHeads({pubLstId, "listing-of", domain::EntityTarget{pubRecId}});
            QVERIFY(loHead && loHead->state == domain::LinkState::Accepted);
            const auto idHead = core->linkHeads({pubRecId, "identified-by", domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(idHead && idHead->state == domain::LinkState::Candidate && idHead->heads.ids.size() == 1);
            pubIdByLinkId = idHead->heads.ids.front();
        }

        // Part C: Explicitly stated, directly registered Qobuz qobuz/track tuple admits publicly without needing
        // a prior browse reply and emits zero host-minted qobuz: identifiers; a bare Qobuz media URI without
        // stated public provenance stays account-scoped.
        {
            Track qTrack;
            qTrack.path = MediaRef{qobuzId, u"12345678"_s}.toUri();
            qTrack.title = u"Qobuz Track"_s;
            qTrack.artistName = u"Qobuz Name Artist"_s;
            qTrack.isrc = u"USRC17607839"_s;
            qTrack.extensionListing = TrackListingIdentity{
                .service = u"qobuz"_s, .key = u"12345678"_s,
                .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
            };
            player.resetQueue({qTrack});
            player.playAt(0);
            QString qRecQ;
            QVERIFY(QTest::qWaitFor([&] {
                qRecQ = queryStr(u"SELECT public_id FROM ops_observation_identity "
                                 "WHERE scope=0 AND extension='' AND account='' AND service='qobuz' AND item='track' "
                                 "AND opaque_key='12345678' AND record_kind='recording'"_s);
                return qRecQ.startsWith(u"recording_"_s);
            }));
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto idHead = core->linkHeads({qRecQ.toStdString(), "identified-by", domain::LiteralTarget{"isrc:USRC17607839"}});
            QVERIFY(idHead && idHead->state == domain::LinkState::Candidate);
            QCOMPARE(queryStr(u"SELECT count(*) FROM link_key WHERE relation='identified-by' AND to_term LIKE 'qobuz:%'"_s), u"0"_s);
            QCOMPARE(queryStr(u"SELECT count(*) FROM link_key WHERE relation='identified-by' AND to_term LIKE 'youtube:%'"_s), u"0"_s);

            // Bare media reference control (no extensionListing, no catalogue proof) stays account-scoped.
            Track qBare;
            qBare.path = MediaRef{qobuzId, u"87654321"_s}.toUri();
            player.resetQueue({qBare});
            player.playAt(0);
            QString qBareRec;
            QVERIFY(QTest::qWaitFor([&] {
                qBareRec = queryStr(QStringLiteral(
                    "SELECT public_id FROM ops_observation_identity "
                    "WHERE scope=1 AND extension='%1' AND account='%2' AND service='qobuz' AND item='track' "
                    "AND opaque_key='87654321' AND record_kind='recording'").arg(qobuzId, qobuzConn));
                return qBareRec.startsWith(u"recording_"_s);
            }));
            QCOMPARE(queryStr(u"SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='87654321'"_s), u"0"_s);
        }

        // Prepare repeat account + public observations before stopping runtime, then reject both links
        // and submit the repeat observations: IDs and local credit artist reuse without reviving rejected edges!
        Track repeatAcct = unproved;
        repeatAcct.title = u"Observed Track"_s;
        repeatAcct.artistName = u"Local Only Artist"_s;
        repeatAcct.isrc = u"GBARL9300135"_s;
        auto prepRepeatAcct = host.prepareExtensionTrackObservation(repeatAcct);
        QVERIFY2(prepRepeatAcct.has_value(), prepRepeatAcct ? "" : qPrintable(prepRepeatAcct.error()));
        auto prepRepeatPub = host.prepareExtensionTrackObservation(pubTrack);
        QVERIFY2(prepRepeatPub.has_value(), prepRepeatPub ? "" : qPrintable(prepRepeatPub.error()));

        QVERIFY(runtime.shutdown());

        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }) && *opened);
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto install = core->installation();
            QVERIFY(install);

            auto makeRejection = [&](const std::string &from, std::string_view rel,
                                     const std::string &to, const std::string &supersedes) {
                auto m = md::object();
                md::setMember(m, "id", md::stringValue(md::TypeId::mint("link").format()));
                md::setMember(m, "origin", md::stringValue(install->writerOrigin));
                md::setMember(m, "from", md::stringValue(from));
                md::setMember(m, "relation", md::stringValue(rel));
                md::setMember(m, "to", md::stringValue(to));
                md::setMember(m, "state", md::stringValue("rejected"));
                md::setMember(m, "at", md::Value{static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch())});
                md::Value::Array sup;
                sup.push_back(md::stringValue(supersedes));
                md::setMember(m, "supersedes", md::Value{std::move(sup)});
                return md::encodeRecord(m);
            };
            domain::AdmitCatalogue rejBatch;
            rejBatch.origin = install->writerOrigin;
            rejBatch.records.push_back({md::RecordKind::Link,
                makeRejection(acctLstId.toStdString(), "listing-of", acctRecId.toStdString(), listingOfLinkId)});
            rejBatch.records.push_back({md::RecordKind::Link,
                makeRejection(pubRecId, "identified-by", "isrc:GBARL9300135", pubIdByLinkId)});
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> rejRes;
            QVERIFY(owner.submit(this, domain::CoreCommand{"reject-both", std::move(rejBatch), {}},
                [&](auto r) { rejRes = std::move(r); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return rejRes.has_value(); }) && *rejRes);

            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> repAcctRes;
            QVERIFY(owner.submit(this, domain::CoreCommand{"repeat-acct", std::move(*prepRepeatAcct), {}},
                [&](auto r) { repAcctRes = std::move(r); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return repAcctRes.has_value(); }) && *repAcctRes);
            QCOMPARE(QString::fromStdString((*repAcctRes)->observation->subject), acctRecId);
            QCOMPARE(QString::fromStdString((*repAcctRes)->observation->listing), acctLstId);
            QCOMPARE(queryStr(QStringLiteral("SELECT count(*) FROM ops_local_credit_artist WHERE subject_id='%1'").arg(acctRecId)), u"1"_s);

            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> repPubRes;
            QVERIFY(owner.submit(this, domain::CoreCommand{"repeat-pub", std::move(*prepRepeatPub), {}},
                [&](auto r) { repPubRes = std::move(r); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return repPubRes.has_value(); }) && *repPubRes);
            QCOMPARE((*repPubRes)->observation->subject, pubRecId);
            QCOMPARE((*repPubRes)->observation->listing, pubLstId);

            const auto afterCore = domain::CoreStore::open(*corePath);
            QVERIFY(afterCore);
            const auto loAfter = afterCore->linkHeads({acctLstId.toStdString(), "listing-of",
                                                       domain::EntityTarget{acctRecId.toStdString()}});
            QVERIFY(loAfter && loAfter->state == domain::LinkState::Rejected);
            const auto idAfter = afterCore->linkHeads({pubRecId, "identified-by",
                                                       domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(idAfter && idAfter->state == domain::LinkState::Rejected);

            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }
    }

    void legacyMediaRoutesByPinOrSingleAccount()
    {
        const QString extId = u"example.legacyroute"_s;
        const QString legacyInstance = extId + u"/media/recording/recording"_s;
        const QString extOwnedInstance = extId + u"/@extension/video/recording"_s;

        // 1. Pure routing table checks for legacy media and @extension ownership.
        ExtensionRouteEntry singleAcct;
        singleAcct.id = extId;
        singleAcct.name = u"Legacy Route Ext"_s;
        singleAcct.valid = true;
        singleAcct.enabled = true;
        singleAcct.declaresMediaResolve = true;
        singleAcct.grantedMediaResolve = true;
        singleAcct.usesConnections = true;
        singleAcct.services = {u"youtube-music"_s, u"youtube"_s};
        singleAcct.activeConnectionId = u"conn-a"_s;
        singleAcct.activeAccountId = u"acct-a"_s;
        singleAcct.activeAccountConnectionIds = {u"conn-a"_s};
        singleAcct.connectedAccountIds = {u"acct-a"_s};
        singleAcct.accountPinsByConnection.insert(u"conn-a"_s, u"acct-a"_s);

        ExtensionRouteEntry multiAcct = singleAcct;
        multiAcct.connectedAccountIds = {u"acct-a"_s, u"acct-b"_s};
        multiAcct.accountPinsByConnection.insert(u"conn-b"_s, u"acct-b"_s);

        ExtensionRouteEntry connless = singleAcct;
        connless.usesConnections = false;
        connless.activeConnectionId.clear();
        connless.activeAccountId.clear();
        connless.activeAccountConnectionIds.clear();
        connless.connectedAccountIds.clear();
        connless.accountPinsByConnection.clear();

        // Case 1: Saved revalidated pin routes to pinned account; inactive/mismatched/reserved pin fails closed.
        const auto multiTable = ServiceRoutingTable::build({multiAcct});
        const auto pinnedOk = multiTable->routeAccountListing(extId, u"k1"_s, extId, u"media"_s, legacyInstance, u"conn-a"_s);
        QCOMPARE(pinnedOk.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(pinnedOk.connectionId, u"conn-a"_s);
        const auto pinnedInactive = multiTable->routeAccountListing(extId, u"k1"_s, extId, u"media"_s, legacyInstance, u"conn-b"_s);
        QCOMPARE(pinnedInactive.status, ServiceRouteResult::Status::AccountNotSignedIn);
        const auto pinnedReserved = multiTable->routeAccountListing(extId, u"k1"_s, extId, u"media"_s, legacyInstance, u"@extension"_s);
        QCOMPARE(pinnedReserved.status, ServiceRouteResult::Status::AccountNotSignedIn);

        // Case 2: No saved pin + single eligible account routes there and returns the connection pin.
        const auto singleTable = ServiceRoutingTable::build({singleAcct});
        const auto soleRoute = singleTable->routeAccountListing(extId, u"k2"_s, extId, u"media"_s, legacyInstance);
        QCOMPARE(soleRoute.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(soleRoute.connectionId, u"conn-a"_s);

        // Case 3: No saved pin + multiple eligible accounts stops with ChooseAccount (never unpinned).
        const auto chooseRoute = multiTable->routeAccountListing(extId, u"k3"_s, extId, u"media"_s, legacyInstance);
        QCOMPARE(chooseRoute.status, ServiceRouteResult::Status::ChooseAccount);
        QVERIFY(chooseRoute.uri.isEmpty());
        QVERIFY(chooseRoute.connectionId.isEmpty());

        // Extension-owned @extension coordinates route unpinned only while connectionless, then follow pin/single/choose-account rules.
        const auto connlessTable = ServiceRoutingTable::build({connless});
        const auto extOwnedConnless = connlessTable->routeAccountListing(
            u"youtube-music"_s, u"k4"_s, extId, u"@extension"_s, extOwnedInstance);
        QCOMPARE(extOwnedConnless.status, ServiceRouteResult::Status::Routed);
        QVERIFY(extOwnedConnless.connectionId.isEmpty());

        const auto extOwnedSingle = singleTable->routeAccountListing(
            u"youtube-music"_s, u"k4"_s, extId, u"@extension"_s, extOwnedInstance);
        QCOMPARE(extOwnedSingle.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(extOwnedSingle.connectionId, u"conn-a"_s);

        const auto extOwnedMultiNoPin = multiTable->routeAccountListing(
            u"youtube-music"_s, u"k4"_s, extId, u"@extension"_s, extOwnedInstance);
        QCOMPARE(extOwnedMultiNoPin.status, ServiceRouteResult::Status::ChooseAccount);
        QVERIFY(extOwnedMultiNoPin.uri.isEmpty());

        const auto extOwnedMultiPinned = multiTable->routeAccountListing(
            u"youtube-music"_s, u"k4"_s, extId, u"@extension"_s, extOwnedInstance, u"conn-a"_s);
        QCOMPARE(extOwnedMultiPinned.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(extOwnedMultiPinned.connectionId, u"conn-a"_s);

        // Host refuses @extension as a connection ID, account, or pin.
        QVERIFY(!ExtensionConnectionRef::read(QJsonObject{{u"connection"_s, u"@extension"_s}, {u"generation"_s, 1}}).has_value());
        QVERIFY(!multiTable->connectionForAccountPin(extId, u"@extension"_s).has_value());
        Track reservedPinTrack;
        reservedPinTrack.path = MediaRef{extId, u"k-bad"_s}.toUri();
        reservedPinTrack.extensionConnectionId = u"@extension"_s;
        QCOMPARE(multiTable->routeTrack(reservedPinTrack).status, ServiceRouteResult::Status::AccountNotSignedIn);

        // 2. End-to-end live PlayerCore + ExtensionHost check: sole account records pin onto the row,
        //    and after a second account exists, an unpinned legacy media row blocks playback visibly
        //    with "choose_account" without sending an unpinned resolve to the helper.
        QTemporaryDir root;
        QVERIFY(root.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(root.path()));
        const QString resolveLog = root.filePath(u"resolves.jsonl"_s);
        const QString extDir = root.filePath(u"data/extensions"_s);
        QVERIFY(writeAccountRoutingHelper(root, extId, extDir, resolveLog, true));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &player = *runtime.core().player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        // Sole account: playing unpinned legacy media row resolves on connA and records connA pin on the queue row.
        Track legacySole;
        legacySole.path = MediaRef{extId, u"legacy-sole-key"_s}.toUri();
        legacySole.title = u"Legacy Sole"_s;
        legacySole.extensionListing = TrackListingIdentity{
            .service = extId, .key = u"legacy-sole-key"_s,
            .ownerExtension = extId, .ownerAccount = u"media"_s,
            .instance = legacyInstance, .accountScoped = true,
        };
        player.resetQueue({legacySole});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return player.currentTrack().extensionConnectionId == connA; }));

        // Switch to Account B so two eligible accounts exist.
        std::optional<Async::Result<ActionResult>> switched;
        host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-B"_s}}, [&](auto r) { switched = std::move(r); });
        QString connB;
        QVERIFY(QTest::qWaitFor([&] {
            connB = host.activeConnectionId(extId);
            return !connB.isEmpty() && connB != connA;
        }));
        const auto readResolveCount = [&]() -> int {
            QFile f(resolveLog);
            if (!f.open(QIODevice::ReadOnly)) return 0;
            int n = 0;
            while (!f.atEnd()) if (!f.readLine().trimmed().isEmpty()) ++n;
            return n;
        };
        const int resolvesBeforeChoose = readResolveCount();

        // Unpinned legacy media row with 2 accounts stops visibly with choose_account and never resolves unpinned.
        QSignalSpy blockedSpy(&player, &PlayerCore::trackStartBlocked);
        Track legacyMulti = legacySole;
        legacyMulti.extensionConnectionId.clear();
        QCOMPARE(host.serviceRouting()->routeTrack(legacyMulti).status, ServiceRouteResult::Status::ChooseAccount);
        player.resetQueue({legacyMulti});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return !blockedSpy.isEmpty(); }));
        QCOMPARE(blockedSpy.last().size(), 1);
        QVERIFY2(blockedSpy.last().at(0).toString().contains(u"Choose an account"_s),
                 qPrintable(blockedSpy.last().at(0).toString()));
        QCOMPARE(readResolveCount(), resolvesBeforeChoose);
    }

    void heldMahafPublicListingSupportsRateFlagAndListenWithoutMinting()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.mahaf.pub"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, extDir, resolveLog, false));
        {
            QFile sf(stateRoot.filePath(u"bin/conn_iso_helper.py"_s));
            QVERIFY(sf.open(QIODevice::ReadWrite));
            QByteArray content = sf.readAll();
            const QByteArray anchor = "\"report_context\": {}}}})";
            const QByteArray repl = "\"report_context\": {}}, \"metadata\": {\"title\": \"Mahaf Public Track\", \"artist\": \"Mahaf Artist\", \"duration_ms\": 180000}}})";
            QVERIFY(content.contains(anchor));
            content.replace(anchor, repl);
            QVERIFY(sf.resize(0) && sf.seek(0) && sf.write(content) == content.size());
        }
        {
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::ReadWrite));
            auto obj = QJsonDocument::fromJson(mf.readAll()).object();
            obj.insert(u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s});
            obj.insert(u"service_items"_s, QJsonObject{{u"recording"_s, QJsonObject{
                {u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}}});
            const auto encoded = QJsonDocument(obj).toJson(QJsonDocument::Compact);
            QVERIFY(mf.resize(0) && mf.seek(0) && mf.write(encoded) == encoded.size());
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);

        const std::string recMahaf = md::TypeId::mint("recording").format();
        const std::string lstMahaf = md::TypeId::mint("listing").format();
        std::string listenerId;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto snap = domain::CoreStore::open(*corePath);
            QVERIFY(snap);
            const auto install = snap->installation();
            QVERIFY(install);
            listenerId = install->listener;
            const auto nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());

            auto r = md::object();
            md::setMember(r, "id", md::stringValue(recMahaf));
            md::setMember(r, "title", md::stringValue("Mahaf Public Track"));
            auto l = md::object();
            md::setMember(l, "id", md::stringValue(lstMahaf));
            md::setMember(l, "scope", md::stringValue("public"));
            md::setMember(l, "service", md::stringValue("youtube-music"));
            md::setMember(l, "key", md::stringValue("MahafVid123"));
            auto link = md::object();
            md::setMember(link, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(link, "origin", md::stringValue(install->writerOrigin));
            md::setMember(link, "from", md::stringValue(lstMahaf));
            md::setMember(link, "relation", md::stringValue("listing-of"));
            md::setMember(link, "to", md::stringValue(recMahaf));
            md::setMember(link, "state", md::stringValue("accepted"));
            md::setMember(link, "at", md::Value{nowMs});
            md::setMember(link, "supersedes", md::Value{md::Value::Array{}});

            domain::AdmitCatalogue batch;
            batch.origin = install->writerOrigin;
            batch.records = {
                {md::RecordKind::Recording, md::encodeRecord(r)},
                {md::RecordKind::Listing, md::encodeRecord(l)},
                {md::RecordKind::Link, md::encodeRecord(link)},
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> seeded;
            QVERIFY(seed.submit(this, domain::CoreCommand{"mahaf-seed", std::move(batch), {}},
                [&](auto res) { seeded = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return seeded.has_value(); }) && *seeded);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        const auto countObs = [&]() -> qint64 {
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(QFile::encodeName(corePath->filePath()).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
                return -1;
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT count(*) FROM ops_observation_identity", -1, &stmt, nullptr) != SQLITE_OK) return -1;
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
        };
        const auto countListensFor = [&](const std::string &recId) -> qint64 {
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(QFile::encodeName(historyPath->filePath()).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
                return -1;
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT body FROM history_record WHERE kind='listen'", -1, &stmt, nullptr) != SQLITE_OK) return -1;
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            qint64 matched = 0;
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto *blob = static_cast<const std::uint8_t *>(sqlite3_column_blob(stmt, 0));
                const int size = sqlite3_column_bytes(stmt, 0);
                if (!blob || size <= 0) continue;
                try {
                    const auto body = md::decodeRecord(md::ByteView{blob, static_cast<std::size_t>(size)});
                    if (md::textMember(body, "recording") == recId) ++matched;
                } catch (const md::CodecError &) {
                }
            }
            return matched;
        };
        QCOMPARE(countObs(), qint64(0));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));

        // Play through the held Mahaf public listing (no localCatalogue pre-populated, zero ops_observation_identity rows).
        Track mahafTrack;
        mahafTrack.path = MediaRef{extId, u"MahafVid123"_s}.toUri();
        mahafTrack.title = u"Mahaf Public Track"_s;
        mahafTrack.artistName = u"Mahaf Artist"_s;
        mahafTrack.extensionListingId = QString::fromStdString(lstMahaf);
        mahafTrack.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"MahafVid123"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({mahafTrack});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().localCatalogue.has_value()
                && player.currentTrack().localCatalogue->recording == QString::fromStdString(recMahaf);
        }));
        QCOMPARE(countObs(), qint64(0));

        // 1. Rate the track against the held Mahaf recording without minting.
        {
            QVERIFY(app.ipc() != nullptr && !app.ipc()->serverPath().isEmpty());
            QLocalSocket ipcSock;
            ipcSock.connectToServer(app.ipc()->serverPath());
            QVERIFY(QTest::qWaitFor([&] { return ipcSock.state() == QLocalSocket::ConnectedState; }, 5000));
            const QJsonObject rateReq{
                {u"command"_s, u"rate"_s},
                {u"args"_s, QJsonObject{{u"rating"_s, 80}}},
            };
            const QByteArray reqLine = QJsonDocument(rateReq).toJson(QJsonDocument::Compact) + '\n';
            QCOMPARE(ipcSock.write(reqLine), reqLine.size());
            ipcSock.flush();
            QByteArray ipcBuf;
            QVERIFY(QTest::qWaitFor([&] {
                ipcBuf.append(ipcSock.readAll());
                return ipcBuf.contains('\n');
            }, 5000));
            const QJsonObject rateReply = QJsonDocument::fromJson(ipcBuf.left(ipcBuf.indexOf('\n'))).object();
            QVERIFY2(!rateReply.contains(u"error"_s),
                     QJsonDocument(rateReply).toJson(QJsonDocument::Compact).constData());
        }
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto ratings = core->activeRatings(listenerId, std::span<const std::string>{&recMahaf, 1});
            return ratings && ratings->size() == 1 && ratings->front().score == 80U;
        }));
        QCOMPARE(countObs(), qint64(0));

        // 2. Flag the track (never_radio) against the held Mahaf recording without minting.
        QStringList changed;
        QVERIFY(app.setTrackFlagForSong(mahafTrack.path, u"never_radio"_s, true, &changed));
        QCOMPARE(changed, QStringList{mahafTrack.path});
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto flags = core->allActiveRadioFlags(listenerId);
            return flags && flags->neverRadio.contains(recMahaf);
        }));
        QCOMPARE(countObs(), qint64(0));

        // 3. Record a listen against the held Mahaf recording without minting.
        emit app.listenTracker()->listenReached(player.currentTrack(), 1700000200);
        QVERIFY(QTest::qWaitFor([&] { return countListensFor(recMahaf) == 1; }));
        QCOMPARE(countObs(), qint64(0));
    }

    void checkedPublicProvenanceExcludesAccountOnlyPlaybackFacts()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"sample.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString ytmId = u"example.ytm.pubiso"_s;
        const QString helperPath = binDir + u"/pubiso_helper.py"_s;
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = %2
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"},
              "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-A", "name": "Account A"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "next": None,
                "items": [{
                    "ref": {"service": "youtube", "item": "video", "key": "PubAcctVid1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PubAcctVid1",
                                "scope": "public", "playable": True,
                                "identifiers": ["youtube/video:PubAcctVid1"]},
                    "fields": {
                        "title": "Public Checked Title",
                        "released": "2021",
                        "duration_ms": 180000,
                        "credits": [{"name": "Public Checked Artist",
                                     "artist": {"service": "youtube", "item": "channel", "key": "UCaaaaaaaaaaaaaaaaaaaaaa",
                                                "scope": "public"}}],
                        "identifiers": ["isrc:GBARL9300135"],
                    }
                }]
            }})
        elif m == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {
                    "title": "Account Only Title",
                    "artist": "Account Only Artist",
                    "artist_key": "UCprivartist000000000000",
                    "album_key": "MPREb_priv0000000",
                    "date": "2025",
                    "duration_ms": 222000,
                    "like_status": "like",
                    "isrc": "USRC17607839",
                },
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
          QString::fromUtf8(QJsonDocument(QJsonArray{ytmId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject m{
                {u"manifest_version"_s, 1}, {u"id"_s, ytmId}, {u"name"_s, ytmId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(ytmId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(ytmId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, ytmId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(ytmId); return !connA.isEmpty(); }));

        ExtensionConnectionRef connRef;
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != ytmId) continue;
                bool catReady = false;
                for (const auto &r : st.readiness) {
                    if (r.capability == capability && r.state == ExtensionReadiness::State::Ready)
                        catReady = true;
                }
                if (!catReady) return false;
                for (const auto &c : st.connections) {
                    if (c.connected && !c.retired) { connRef = c.ref; return true; }
                }
            }
            return false;
        }));
        QVERIFY(!connRef.id.isEmpty());

        // 1. Browse the checked public item so its checked public facts are cached.
        {
            QObject browseOwner;
            Replies browse;
            host.requestCatalogue(browseOwner, ytmId, connRef, Browse{u"library"_s, {}}, browse.receive());
            QVERIFY2(browse.ready() && browse.page(), qPrintable(browse.error()));
        }

        // 2. Play an account-scoped track with the same URI and valid connection pin (no TrackListingIdentity),
        //    matching AppCore.cpp:5068-5085 for an account item, carrying account-only facts.
        const QString sharedUri = MediaRef{ytmId, u"PubAcctVid1"_s}.toUri();
        Track privTrack;
        privTrack.path = sharedUri;
        privTrack.extensionConnectionId = connA;
        privTrack.title = u"Account Only Title"_s;
        privTrack.artistName = u"Account Only Artist"_s;
        privTrack.date = u"2025"_s;
        privTrack.isrc = u"USRC17607839"_s;

        auto prepPriv = host.prepareExtensionTrackObservation(privTrack);
        QVERIFY2(prepPriv.has_value(), prepPriv ? "" : qPrintable(prepPriv.error()));
        QVERIFY(prepPriv->selection() != nullptr);
        QCOMPARE(prepPriv->selection()->effectiveScope(), ObservationScope::Account);
        QCOMPARE(prepPriv->selection()->subjectIdentity().account, connA);

        // Playing the private track primes the metadata cache and admits under account scope only.
        Track privPlay;
        privPlay.path = sharedUri;
        privPlay.extensionConnectionId = connA;
        player.resetQueue({privPlay});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return player.currentTrack().isrc == u"USRC17607839"_s; }));
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto rec = core->observationIdentity(ObservationIdentity::accountCoordinate(
                ytmId, connA, {u"youtube"_s, u"video"_s, u"PubAcctVid1"_s}, md::RecordKind::Recording));
            return rec && *rec && !(*rec)->empty();
        }));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto pubRec = core->observationIdentity(ObservationIdentity::publicCoordinate(
                {u"youtube"_s, u"video"_s, u"PubAcctVid1"_s}, md::RecordKind::Recording));
            QVERIFY(pubRec && !pubRec->has_value());
            const auto privIsrcLinks = core->identifierLookup("isrc:USRC17607839");
            QVERIFY(!privIsrcLinks || (privIsrcLinks->matches.empty() && privIsrcLinks->candidates.empty()));
        }

        // 3. Hydrating a fresh public track takes only held public catalogue metadata (never
        //    account-primed cache entries), and playing a public track through an authenticated
        //    media.resolve must not prime the public metadata cache with account-only playback fields.
        Track freshPub;
        freshPub.path = sharedUri;
        freshPub.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"PubAcctVid1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        QVector<Track> toHydrate{freshPub};
        app.hydrateExtensionTracks(toHydrate);
        QVERIFY(toHydrate.first().title != u"Account Only Title"_s);
        QCOMPARE(toHydrate.first().title, u"Public Checked Title"_s);
        QVERIFY(toHydrate.first().durationMs != qint64{222000});
        QCOMPARE(toHydrate.first().durationMs, qint64{180000});
        QVERIFY2(toHydrate.first().artistName.isEmpty(), qPrintable(toHydrate.first().artistName));

        QSignalSpy pubBackfilled(&player, &PlayerCore::extensionTrackMetadataBackfilled);
        Track freshPubSibling = freshPub;
        player.resetQueue({freshPub, freshPubSibling});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return pubBackfilled.size() >= 1
                && player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == u"Account Only Title"_s;
        }));
        // Playing public row accepts display-only title/duration with account provenance;
        // likes, identifiers, keys, credits, and dates from the authenticated reply never land.
        QCOMPARE(player.currentTrack().durationMs, qint64{222000});
        QCOMPARE(player.currentTrack().extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
        QVERIFY(player.currentTrack().artistName.isEmpty());
        QVERIFY(player.currentTrack().date.isEmpty());
        QVERIFY(player.currentTrack().isrc.isEmpty());
        QVERIFY(player.currentTrack().extensionLikeStatus.isEmpty());
        QVERIFY(player.currentTrack().extensionArtistKey.isEmpty());
        QVERIFY(player.currentTrack().extensionAlbumKey.isEmpty());
        QVERIFY(player.currentTrack().extensionConnectionId.isEmpty());
        // Public same-URI sibling receives nothing from the authenticated reply.
        QVERIFY(player.queue().at(1).title.isEmpty());
        QCOMPARE(player.queue().at(1).durationMs, qint64{0});
        QVERIFY(!player.queue().at(1).hasAccountDisplayMetadata());
        QVERIFY(player.queue().at(1).artistName.isEmpty());
        QVERIFY(player.queue().at(1).isrc.isEmpty());
        QVERIFY(player.queue().at(1).extensionLikeStatus.isEmpty());
        QVERIFY(player.queue().at(1).extensionArtistKey.isEmpty());
        QVERIFY(player.queue().at(1).extensionAlbumKey.isEmpty());

        // Requeue the backfilled playing public row and hydrate/observe it: account-provenance display
        // fields must neither seed the public metadata cache nor reach public evidence; only held
        // public catalogue metadata may appear in the public cache.
        const Track backfilledPub = player.queue().at(0);
        QVector<Track> requeued{backfilledPub};
        app.hydrateExtensionTracks(requeued);
        QVector<Track> rehydratePub{freshPub};
        app.hydrateExtensionTracks(rehydratePub);
        QVERIFY(rehydratePub.first().title != u"Account Only Title"_s);
        QCOMPARE(rehydratePub.first().title, u"Public Checked Title"_s);
        QVERIFY(rehydratePub.first().durationMs != qint64{222000});
        QCOMPARE(rehydratePub.first().durationMs, qint64{180000});
        QVERIFY2(rehydratePub.first().artistName.isEmpty(), qPrintable(rehydratePub.first().artistName));

        // 4. Observing the requeued backfilled row (and a public Track carrying account-only fields)
        //    takes fields strictly from the checked public catalogue source and never emits account-only
        //    ISRC, title, duration, or credits.
        Track taintedPub = backfilledPub;
        taintedPub.artistName = u"Account Only Artist"_s;
        taintedPub.date = u"2025"_s;
        taintedPub.isrc = u"USRC17607839"_s;

        std::optional<AppCore::LocalFileAdmissionResult> pubAdmit;
        app.admitExtensionTracks(&app, {taintedPub}, [&](AppCore::LocalFileAdmissionResult r) {
            pubAdmit = std::move(r);
        });
        QVERIFY(QTest::qWaitFor([&] { return pubAdmit.has_value(); }));
        QCOMPARE(pubAdmit->items.size(), 1);
        QVERIFY2(pubAdmit->items.first().track.has_value(), qPrintable(pubAdmit->items.first().error));
        const std::string pubRecId = pubAdmit->items.first().track->localCatalogue->recording.toStdString();
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto catEv = core->evidenceFor(pubRecId, "catalogue-metadata/1", 10);
            QVERIFY(catEv && !catEv->empty());
            const auto evBody = md::decodeRecord(catEv->front().body);
            const auto *val = md::member(evBody, "value");
            QVERIFY(val);
            const auto *fields = md::member(*val, "fields");
            QVERIFY(fields);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*fields, "title"))), u"Public Checked Title"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*fields, "released"))), u"2021"_s);
            const auto *ids = md::get<md::Value::Array>(md::member(*fields, "identifiers"));
            QVERIFY(ids && ids->size() == 1);
            QCOMPARE(QString::fromStdString(std::string(md::text(&ids->front()))), u"isrc:GBARL9300135"_s);

            const auto badIdHead = core->linkHeads({pubRecId, "identified-by", domain::LiteralTarget{"isrc:USRC17607839"}});
            QVERIFY(!badIdHead || badIdHead->heads.ids.empty());
            const auto goodIdHead = core->linkHeads({pubRecId, "identified-by", domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(goodIdHead && goodIdHead->state == domain::LinkState::Candidate);
        }
    }

    void resolvedPlaybackIsolatesAccountAndPublicQueueRows()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.merge.iso"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, extDir, resolveLog, true));
        {
            QFile sf(stateRoot.filePath(u"bin/conn_iso_helper.py"_s));
            QVERIFY(sf.open(QIODevice::ReadWrite));
            QByteArray content = sf.readAll();
            const QByteArray anchor = "\"report_context\": {}}}})";
            const QByteArray repl = "\"report_context\": {}}, \"metadata\": {\"title\": \"Resolved Title\", \"artist\": \"Resolved Artist\", \"artist_key\": \"priv-art-A\", \"album_key\": \"priv-alb-A\", \"isrc\": \"USRC17607839\", \"duration_ms\": 185000}}})";
            QVERIFY(content.contains(anchor));
            content.replace(anchor, repl);
            QVERIFY(sf.resize(0) && sf.seek(0) && sf.write(content) == content.size());
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        const QString sharedUri = MediaRef{extId, u"SharedMergeVid"_s}.toUri();

        // Admit a private A row so Core holds a real account-scoped listing lstA -> recA.
        Track seedPriv;
        seedPriv.path = sharedUri;
        seedPriv.extensionConnectionId = connA;
        seedPriv.title = u"Private A"_s;
        std::optional<AppCore::LocalFileAdmissionResult> admittedA;
        app.admitExtensionTracks(&app, {seedPriv}, [&](AppCore::LocalFileAdmissionResult r) {
            admittedA = std::move(r);
        });
        QVERIFY(QTest::qWaitFor([&] { return admittedA.has_value(); }));
        QVERIFY(admittedA->items.size() == 1 && admittedA->items.first().track.has_value());
        const QString lstA = admittedA->items.first().track->extensionListingId;
        const QString recA = admittedA->items.first().track->localCatalogue->recording;
        QVERIFY(lstA.startsWith(u"listing_"_s) && recA.startsWith(u"recording_"_s));

        // 1. Queue Private A (row 0) and Public catalogue item (row 1, no held listing ID) with the same URI.
        Track privRow;
        privRow.path = sharedUri;
        privRow.extensionConnectionId = connA;
        privRow.extensionListingId = lstA;
        privRow.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"SharedMergeVid"_s,
            .ownerExtension = extId, .ownerAccount = connA,
            .instance = extId + u"/"_s + connA + u"/recording/recording"_s, .accountScoped = true,
        };
        Track pubRow;
        pubRow.path = sharedUri;
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube-music"_s, .key = u"SharedMergeVid"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };

        player.resetQueue({privRow, pubRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return player.currentTrack().isrc == u"USRC17607839"_s; }));

        // Row 0 received private metadata; row 1 (public) MUST NOT receive lstA, artistKey, albumKey, or ISRC.
        QCOMPARE(player.queue().at(0).extensionListingId, lstA);
        QCOMPARE(player.queue().at(0).isrc, u"USRC17607839"_s);
        QVERIFY2(player.queue().at(1).extensionListingId.isEmpty(),
                 qPrintable(player.queue().at(1).extensionListingId));
        QVERIFY2(player.queue().at(1).extensionArtistKey.isEmpty(),
                 qPrintable(player.queue().at(1).extensionArtistKey));
        QVERIFY2(player.queue().at(1).extensionAlbumKey.isEmpty(),
                 qPrintable(player.queue().at(1).extensionAlbumKey));
        QVERIFY2(player.queue().at(1).isrc.isEmpty(),
                 qPrintable(player.queue().at(1).isrc));

        // 2. Reverse direction: playing Public row (row 0, with a public listing ID) keeps account-only
        //    identifiers/keys off the public row and never copies into Private A row (row 1).
        Track pubPlay = pubRow;
        pubPlay.extensionListingId = u"listing_01publicheld00000000000000"_s;
        Track privClean;
        privClean.path = sharedUri;
        privClean.extensionConnectionId = connA;
        player.resetQueue({pubPlay, privClean});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == u"Resolved Title"_s;
        }));
        QCOMPARE(player.currentTrack().extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
        QVERIFY(player.currentTrack().isrc.isEmpty());
        QVERIFY(player.currentTrack().artistName.isEmpty());
        QVERIFY(player.currentTrack().extensionArtistKey.isEmpty());
        QVERIFY(player.currentTrack().extensionAlbumKey.isEmpty());
        QVERIFY2(player.queue().at(1).extensionListingId.isEmpty(),
                 qPrintable(player.queue().at(1).extensionListingId));
        QVERIFY2(player.queue().at(1).isrc.isEmpty(),
                 qPrintable(player.queue().at(1).isrc));
        QVERIFY2(player.queue().at(1).title.isEmpty(),
                 qPrintable(player.queue().at(1).title));

        // 3. mergeExtensionTrackMetadata must not feed an account-scoped update onto a public queue row.
        Track acctUpdate;
        acctUpdate.path = sharedUri;
        acctUpdate.extensionConnectionId = connA;
        acctUpdate.extensionListingId = lstA;
        acctUpdate.extensionArtistKey = u"priv-art-A"_s;
        acctUpdate.extensionAlbumKey = u"priv-alb-A"_s;
        acctUpdate.isrc = u"USRC17607839"_s;
        player.resetQueue({pubRow});
        (void)player.mergeExtensionTrackMetadata({acctUpdate});
        QVERIFY(player.queue().at(0).extensionListingId.isEmpty());
        QVERIFY(player.queue().at(0).extensionArtistKey.isEmpty());
        QVERIFY(player.queue().at(0).extensionAlbumKey.isEmpty());
        QVERIFY(player.queue().at(0).isrc.isEmpty());

        // 4. Held-listing lookup in resolveExtensionObservation must reject an account-scoped stored listing
        //    when the Track claims public scope (even after switching accounts).
        Track spoofedPub = pubRow;
        spoofedPub.extensionListingId = lstA;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto match = resolveExtensionObservation(*core, *host.serviceRouting(), spoofedPub);
            QVERIFY2(!match.found() || match.listingId != lstA.toStdString(),
                     "Held account listing must never be accepted as public");
        }
    }

    void connectionlessLegacyMediaRoutesAndFindsMigratedRecording()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(root.path()));
        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);

        const QString extId = u"example.connless.legacy"_s;
        const std::string recLeg = md::TypeId::mint("recording").format();
        const std::string lstLeg = md::TypeId::mint("listing").format();
        const QString legacyInstance = extId + u"/media/recording/recording"_s;
        std::string playlistId;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto snap = domain::CoreStore::open(*corePath);
            QVERIFY(snap);
            const auto install = snap->installation();
            QVERIFY(install);

            auto r = md::object();
            md::setMember(r, "id", md::stringValue(recLeg));
            md::setMember(r, "title", md::stringValue("Connless Legacy Song"));
            auto l = md::object();
            md::setMember(l, "id", md::stringValue(lstLeg));
            md::setMember(l, "scope", md::stringValue("account"));
            md::setMember(l, "service", md::stringValue(extId.toStdString()));
            md::setMember(l, "key", md::stringValue("connless-leg-1"));
            md::setMember(l, "instance", md::stringValue(legacyInstance.toStdString()));
            auto lo = md::object();
            md::setMember(lo, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(lo, "origin", md::stringValue(install->writerOrigin));
            md::setMember(lo, "from", md::stringValue(lstLeg));
            md::setMember(lo, "relation", md::stringValue("listing-of"));
            md::setMember(lo, "to", md::stringValue(recLeg));
            md::setMember(lo, "state", md::stringValue("accepted"));
            md::setMember(lo, "at", md::Value{static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch())});
            md::setMember(lo, "supersedes", md::Value{md::Value::Array{}});

            domain::AdmitCatalogue batch;
            batch.origin = install->writerOrigin;
            batch.records = {
                {md::RecordKind::Recording, md::encodeRecord(r)},
                {md::RecordKind::Listing, md::encodeRecord(l)},
                {md::RecordKind::Link, md::encodeRecord(lo)},
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> admitted;
            QVERIFY(owner.submit(this, domain::CoreCommand{"connless-leg-seed", std::move(batch), {}},
                [&](auto res) { admitted = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }) && *admitted);

            // Seed migrated v29 media observation rows for recording + listing.
            sqlite3 *rawDb = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(corePath->filePath()).constData(), &rawDb,
                                     SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(rawDb); });
            QCOMPARE(sqlite3_busy_timeout(rawDb, 5000), SQLITE_OK);
            const auto insertObs = [&](const char *kind, const std::string &pubId) {
                sqlite3_stmt *stmt = nullptr;
                QCOMPARE(sqlite3_prepare_v2(rawDb,
                    "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                    "VALUES(1,?1,'media',?1,'recording','connless-leg-1',?2,?3)", -1, &stmt, nullptr), SQLITE_OK);
                const auto extUtf8 = extId.toUtf8();
                QCOMPARE(sqlite3_bind_text(stmt, 1, extUtf8.constData(), extUtf8.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 3, pubId.c_str(), static_cast<int>(pubId.size()), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_step(stmt), SQLITE_DONE);
                sqlite3_finalize(stmt);
            };
            insertObs("recording", recLeg);
            insertObs("listing", lstLeg);

            // Create a Core playlist occurrence bound to lstLeg.
            auto occ = md::object();
            md::setMember(occ, "recording", md::stringValue(recLeg));
            md::setMember(occ, "bound_to", md::stringValue(lstLeg));
            md::setMember(occ, "status", md::stringValue("resolved"));
            auto disp = md::object();
            md::setMember(disp, "title", md::stringValue("Connless Legacy Song"));
            md::setMember(occ, "display", std::move(disp));
            domain::CreatePlaylist create;
            create.name = "Connless Legacy Playlist";
            create.occurrences = {{md::encodeRecord(occ)}};
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> created;
            QVERIFY(owner.submit(this, domain::CoreCommand{"connless-leg-pl", domain::PlaylistCommand{std::move(create)}, {}},
                [&](auto res) { created = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return created.has_value(); }) && *created);
            playlistId = *(*created)->playlistId;

            ExtensionRouteEntry connlessExt;
            connlessExt.id = extId;
            connlessExt.name = extId;
            connlessExt.valid = true;
            connlessExt.enabled = true;
            connlessExt.declaresMediaResolve = true;
            connlessExt.grantedMediaResolve = true;
            connlessExt.usesConnections = false;
            const auto routing = ServiceRoutingTable::build({connlessExt});

            // 1. Direct routeAccountListing routes unpinned for connectionless legacy media.
            const auto route = routing->routeAccountListing(extId, u"connless-leg-1"_s, extId, u"media"_s, legacyInstance);
            QCOMPARE(route.status, ServiceRouteResult::Status::Routed);
            QVERIFY(route.connectionId.isEmpty());
            QCOMPARE(route.uri, (MediaRef{extId, u"connless-leg-1"_s}.toUri()));

            // 2. PlaybackSources selects the connectionless legacy media listing.
            namespace rt = muzaiten::runtime;
            const rt::SourceWindow window{rt::SourceOccurrence{"occ-leg", recLeg,
                rt::OccurrenceSource{lstLeg, std::nullopt, std::nullopt}, {}}, {}, {}};
            const auto avail = rt::populateServiceAvailability(owner.sourceIndex(), window, *routing);
            const auto decisions = rt::decideSources(owner.sourceIndex(), window, avail, {});
            QVERIFY(decisions[0].has_value());
            QCOMPARE(decisions[0]->reason, rt::SourceReason::Original);
            QVERIFY(decisions[0]->actual != nullptr);
            QCOMPARE(decisions[0]->actual->accepted.id, lstLeg);
            QCOMPARE(decisions[0]->extensionId, std::optional<std::string>(extId.toStdString()));

            // 3. Bare lookup finds the migrated legacy media recording.
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto bareMatch = resolveExtensionObservation(*core, *routing, MediaRef{extId, u"connless-leg-1"_s});
            QVERIFY(bareMatch.found());
            QCOMPARE(bareMatch.recordingId, recLeg);
            QCOMPARE(bareMatch.listingId, lstLeg);

            // 4. LibraryReader::corePlaylists returns Matched with playable URI and empty connection pin.
            const StoreFile libFile = StoreFixtureFile::at(root.filePath(u"library.sqlite"_s));
            {
                Database initDb(u"connless-leg-lib"_s);
                QVERIFY(initDb.open(libFile.path()));
            }
            LibraryReader::Paths readerPaths{libFile, {}, {}, {}};
            LibraryReader reader(readerPaths, std::make_shared<const domain::CorePath>(*corePath), nullptr);
            const auto closeReader = qScopeGuard([&] {
                bool stopped = false;
                QObject ctx;
                QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
                reader.stop();
                (void)QTest::qWaitFor([&] { return stopped; }, 5000);
            });
            reader.setServiceRouting(routing);
            QObject reqCtx;
            std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapRes;
            reader.corePlaylists(&reqCtx, 1, QString::fromStdString(playlistId), true,
                [&](auto res) { snapRes = std::move(res); });
            QVERIFY(QTest::qWaitFor([&] { return snapRes.has_value(); }, 5000));
            QVERIFY(snapRes->ok() && snapRes->value.has_value());
            const auto &items = snapRes->value->items.value(snapRes->value->playlists.first().id);
            QCOMPARE(items.size(), 1);
            QCOMPARE(items[0].status, PlaylistItemStatus::Matched);
            QCOMPARE(items[0].trackPath, (MediaRef{extId, u"connless-leg-1"_s}.toUri()));
            QVERIFY(snapRes->value->tracks.value(items[0].occurrenceId).extensionConnectionId.isEmpty());

            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }
    }

    void enrichmentReusesRatedV29MediaObservationWithoutMinting()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.v29.enrich"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, extDir, resolveLog, true));
        {
            QFile sf(stateRoot.filePath(u"bin/conn_iso_helper.py"_s));
            QVERIFY(sf.open(QIODevice::ReadWrite));
            QByteArray content = sf.readAll();
            const QByteArray anchor = "\"report_context\": {}}}})";
            const QByteArray repl = "\"report_context\": {}}, \"metadata\": {\"title\": \"Backfilled Legacy Title\", \"artist\": \"Legacy Artist\", \"duration_ms\": 201000, \"isrc\": \"GBARL9300135\"}}})";
            QVERIFY(content.contains(anchor));
            content.replace(anchor, repl);
            QVERIFY(sf.resize(0) && sf.seek(0) && sf.write(content) == content.size());
        }
        {
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::ReadWrite));
            auto obj = QJsonDocument::fromJson(mf.readAll()).object();
            obj.insert(u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s});
            obj.insert(u"service_items"_s, QJsonObject{{u"recording"_s, QJsonObject{
                {u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}}});
            const auto encoded = QJsonDocument(obj).toJson(QJsonDocument::Compact);
            QVERIFY(mf.resize(0) && mf.seek(0) && mf.write(encoded) == encoded.size());
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);

        const std::string recV29 = md::TypeId::mint("recording").format();
        const std::string lstV29 = md::TypeId::mint("listing").format();
        std::string listenerId;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto snap = domain::CoreStore::open(*corePath);
            QVERIFY(snap);
            const auto install = snap->installation();
            QVERIFY(install);
            listenerId = install->listener;

            auto r = md::object();
            md::setMember(r, "id", md::stringValue(recV29));
            md::setMember(r, "title", md::stringValue("Rated V29 Track"));
            auto l = md::object();
            md::setMember(l, "id", md::stringValue(lstV29));
            md::setMember(l, "scope", md::stringValue("account"));
            md::setMember(l, "service", md::stringValue(extId.toStdString()));
            md::setMember(l, "key", md::stringValue("RatedV29Vid"));
            md::setMember(l, "instance", md::stringValue((extId + u"/media/recording/recording"_s).toStdString()));
            domain::AdmitCatalogue batch;
            batch.origin = install->writerOrigin;
            batch.records = {
                {md::RecordKind::Recording, md::encodeRecord(r)},
                {md::RecordKind::Listing, md::encodeRecord(l)},
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> admitted;
            QVERIFY(seed.submit(this, domain::CoreCommand{"v29-enrich-seed", std::move(batch), {}},
                [&](auto res) { admitted = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }) && *admitted);

            // Rate and flag recV29 so it carries user annotations.
            domain::EditAnnotation rateCmd{listenerId, recV29, QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{90U}};
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> rated;
            QVERIFY(seed.submit(this, domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(rateCmd), {}},
                [&](auto res) { rated = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return rated.has_value(); }));
            QVERIFY2(rated->has_value(), rated->has_value() ? "" : rated->error().detail.c_str());

            domain::EditRadioAnnotations flagCmd{domain::RadioAnnotation::NeverRadio,
                QDateTime::currentMSecsSinceEpoch(), {{recV29, true}}};
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> flagged;
            QVERIFY(seed.submit(this, domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(flagCmd), {}},
                [&](auto res) { flagged = std::move(res); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return flagged.has_value(); }));
            QVERIFY2(flagged->has_value(), flagged->has_value() ? "" : flagged->error().detail.c_str());

            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));

            // Seed migrated v29 media observation rows after closing the coordinator.
            sqlite3 *rawDb = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(corePath->filePath()).constData(), &rawDb,
                                     SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(rawDb); });
            QCOMPARE(sqlite3_busy_timeout(rawDb, 5000), SQLITE_OK);
            const auto insertObs = [&](const char *kind, const std::string &pubId) {
                sqlite3_stmt *stmt = nullptr;
                QCOMPARE(sqlite3_prepare_v2(rawDb,
                    "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                    "VALUES(1,?1,'media',?1,'recording','RatedV29Vid',?2,?3)", -1, &stmt, nullptr), SQLITE_OK);
                const auto extUtf8 = extId.toUtf8();
                QCOMPARE(sqlite3_bind_text(stmt, 1, extUtf8.constData(), extUtf8.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 3, pubId.c_str(), static_cast<int>(pubId.size()), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_step(stmt), SQLITE_DONE);
                sqlite3_finalize(stmt);
            };
            insertObs("recording", recV29);
            insertObs("listing", lstV29);
        }

        const auto countObsForKey = [&]() -> qint64 {
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(QFile::encodeName(corePath->filePath()).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
                return -1;
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT count(*) FROM ops_observation_identity WHERE opaque_key='RatedV29Vid'", -1, &stmt, nullptr) != SQLITE_OK)
                return -1;
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
        };
        QCOMPARE(countObsForKey(), qint64(2));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        // Play unbound URI with no held listing on the Track; backfill triggers enrichExtensionTrackObservation.
        Track unbound;
        unbound.path = MediaRef{extId, u"RatedV29Vid"_s}.toUri();
        QSignalSpy backfilled(&player, &PlayerCore::extensionTrackMetadataBackfilled);
        player.resetQueue({unbound});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return backfilled.size() >= 1 && player.currentTrack().title == u"Backfilled Legacy Title"_s;
        }));
        // Drain any asynchronous Core admission that enrichment might have submitted.
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().localCatalogue.has_value()
                || countObsForKey() > 2;
        }, 1500));

        // Enrichment must reuse recV29/lstV29 and mint zero fresh observation rows.
        QCOMPARE(countObsForKey(), qint64(2));
        QVERIFY(player.currentTrack().localCatalogue.has_value());
        QCOMPARE(player.currentTrack().localCatalogue->recording, QString::fromStdString(recV29));
        QCOMPARE(player.currentTrack().extensionListingId, QString::fromStdString(lstV29));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto match = resolveExtensionObservation(*core, *host.serviceRouting(), player.currentTrack());
            QVERIFY(match.found());
            QCOMPARE(match.recordingId, recV29);
            const auto ratings = core->activeRatings(listenerId, std::span<const std::string>{&match.recordingId, 1});
            QVERIFY(ratings && ratings->size() == 1 && ratings->front().score == 90U);
            const auto flags = core->allActiveRadioFlags(listenerId);
            QVERIFY(flags && flags->neverRadio.contains(match.recordingId));
        }

        // Even if a fresher unannotated manifest/account pair also exists in ops_observation_identity,
        // lookup must still prefer the annotated held legacy recording recV29.
        const std::string recFresh = md::TypeId::mint("recording").format();
        const std::string lstFresh = md::TypeId::mint("listing").format();
        {
            sqlite3 *rawDb = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(corePath->filePath()).constData(), &rawDb,
                                     SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(rawDb); });
            QCOMPARE(sqlite3_busy_timeout(rawDb, 5000), SQLITE_OK);
            const auto insertFresh = [&](const char *service, const char *kind, const std::string &pubId) {
                sqlite3_stmt *stmt = nullptr;
                QCOMPARE(sqlite3_prepare_v2(rawDb,
                    "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                    "VALUES(1,?1,?2,?3,'video','RatedV29Vid',?4,?5)", -1, &stmt, nullptr), SQLITE_OK);
                const auto extUtf8 = extId.toUtf8();
                const auto connUtf8 = connA.toUtf8();
                QCOMPARE(sqlite3_bind_text(stmt, 1, extUtf8.constData(), extUtf8.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 2, connUtf8.constData(), connUtf8.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 3, service, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 4, kind, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 5, pubId.c_str(), static_cast<int>(pubId.size()), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_step(stmt), SQLITE_DONE);
                sqlite3_finalize(stmt);
            };
            insertFresh("youtube", "recording", recFresh);
            insertFresh("youtube-music", "listing", lstFresh);
        }
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            Track bareLookup;
            bareLookup.path = MediaRef{extId, u"RatedV29Vid"_s}.toUri();
            bareLookup.extensionConnectionId = connA;
            const auto match = resolveExtensionObservation(*core, *host.serviceRouting(), bareLookup);
            QVERIFY(match.found());
            QCOMPARE(match.recordingId, recV29);
        }
    }

    // Exercises the live MainWindow + RightSidebar flag dispatch path across an account switch (~3.8 s
    // due to two-account helper setup, full MainWindow construction, and Core commit round trips).
    void flagEditTargetsSelectedOccurrenceOwnerNotCurrentTrack()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.flag.iso"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, extDir, resolveLog, true));

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        std::string listenerId;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto snap = domain::CoreStore::open(*corePath);
            QVERIFY(snap && snap->installation());
            listenerId = snap->installation()->listener;
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        NavigationFixture nav;
        QVERIFY2(nav.start({}, 10000, &gen), qPrintable(nav.startupError()));
        auto windowOwner = nav.makeWindow();
        MainWindow &window = *windowOwner;
        auto *sidebar = window.findChild<RightSidebar *>();
        QVERIFY(sidebar != nullptr);

        auto &app = nav.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        const QString sharedUri = MediaRef{extId, u"SameUriFlag"_s}.toUri();

        // Admit Account A's occurrence.
        Track seedA;
        seedA.path = sharedUri;
        seedA.title = u"Same URI A"_s;
        seedA.extensionConnectionId = connA;
        std::optional<AppCore::LocalFileAdmissionResult> admA;
        app.admitExtensionTracks(&app, {seedA}, [&](auto r) { admA = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return admA.has_value(); }));
        QVERIFY(admA->items.size() == 1 && admA->items.first().track.has_value());
        Track rowA = *admA->items.first().track;
        const std::string recA = rowA.localCatalogue->recording.toStdString();

        // Switch to Account B and admit Account B's occurrence with the SAME URI.
        std::optional<Async::Result<ActionResult>> swB;
        host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-B"_s}}, [&](auto r) { swB = std::move(r); });
        QString connB;
        QVERIFY(QTest::qWaitFor([&] {
            connB = host.activeConnectionId(extId);
            return swB.has_value() && !connB.isEmpty() && connB != connA;
        }));
        Track seedB;
        seedB.path = sharedUri;
        seedB.title = u"Same URI B"_s;
        seedB.extensionConnectionId = connB;
        std::optional<AppCore::LocalFileAdmissionResult> admB;
        app.admitExtensionTracks(&app, {seedB}, [&](auto r) { admB = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return admB.has_value(); }));
        QVERIFY(admB->items.size() == 1 && admB->items.first().track.has_value());
        Track rowB = *admB->items.first().track;
        const std::string recB = rowB.localCatalogue->recording.toStdString();
        QVERIFY(recA != recB);

        // Switch back to Account A and play A's occurrence while B's retained occurrence stays in the queue.
        std::optional<Async::Result<ActionResult>> swA;
        host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-A"_s}}, [&](auto r) { swA = std::move(r); });
        QString connA2;
        QVERIFY(QTest::qWaitFor([&] {
            connA2 = host.activeConnectionId(extId);
            return swA.has_value() && !connA2.isEmpty() && connA2 != connB;
        }));
        rowA.extensionConnectionId = connA2;
        player.resetQueue({rowA, rowB});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.activeSource().connectionId == connA2;
        }));
        const Track queuedB = player.queue().at(1);

        // Toggle never_radio on B's retained occurrence via MainWindow's live signal path while A is playing.
        emit sidebar->trackFlagChanged(queuedB, u"never_radio"_s, true);
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto flags = core->allActiveRadioFlags(listenerId);
            return flags && (flags->neverRadio.contains(recB) || flags->neverRadio.contains(recA));
        }));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto flags = core->allActiveRadioFlags(listenerId);
            QVERIFY(flags);
            QVERIFY2(flags->neverRadio.contains(recB), "B's retained recording must receive never_radio");
            QVERIFY2(!flags->neverRadio.contains(recA), "A's currently playing recording must NOT receive B's never_radio edit");
        }

        // Synchronous owner-aware setTrackFlagForSong(Track, ...) also targets B without touching A.
        QVERIFY(app.setTrackFlagForSong(queuedB, u"no_learn"_s, true));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto flags = core->allActiveRadioFlags(listenerId);
            QVERIFY(flags);
            QVERIFY(flags->noLearn.contains(recB));
            QVERIFY(!flags->noLearn.contains(recA));
        }

        // An unheld inactive-account occurrence for another account (conn-inactive-c) refuses instead of
        // falling back to active A's currentTrack, while an unheld edit carrying B's owner key resolves to recB only.
        Track unheldOther;
        unheldOther.path = sharedUri;
        unheldOther.extensionConnectionId = u"conn-inactive-c"_s;
        QVERIFY(!app.setTrackFlagForSong(unheldOther, u"never_radio"_s, true));
        Track unheldB;
        unheldB.path = sharedUri;
        unheldB.extensionConnectionId = connB;
        QVERIFY(app.setTrackFlagForSong(unheldB, u"no_learn"_s, false));
        QVERIFY(app.setTrackFlagForSong(unheldB, u"no_learn"_s, true));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto flags = core->allActiveRadioFlags(listenerId);
            QVERIFY(flags);
            QVERIFY(!flags->neverRadio.contains(recA));
            QVERIFY(!flags->noLearn.contains(recA));
            QVERIFY(flags->neverRadio.contains(recB));
            QVERIFY(flags->noLearn.contains(recB));
        }

        // LibraryReader::trackFlags keys same-URI occurrences by full owner key and keeps flags distinct.
        const auto routing = app.serviceRouting();
        const QString keyA = trackFlagCacheKey(player.queue().at(0), routing.get());
        const QString keyB = trackFlagCacheKey(queuedB, routing.get());
        QVERIFY(!keyA.isEmpty() && !keyB.isEmpty() && keyA != keyB);
        std::optional<Async::Result<LibraryReader::TrackFlagBatch>> batchRes;
        nav.reader()->trackFlags(&window, 1, {player.queue().at(0), queuedB},
                                 [&](Async::Result<LibraryReader::TrackFlagBatch> r) { batchRes = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return batchRes.has_value(); }));
        QVERIFY(batchRes->ok() && batchRes->value.has_value());
        QVERIFY(!batchRes->value->value(keyA).neverRadio);
        QVERIFY(!batchRes->value->value(keyA).noLearn);
        QVERIFY(batchRes->value->value(keyB).neverRadio);
        QVERIFY(batchRes->value->value(keyB).noLearn);

        // CatalogueTrackTable rating updates isolate unrated same-URI rows by ownerKey.
        CatalogueTrackTable catTable;
        CatalogueTrackRow catRowA;
        catRowA.sourceIndex = 0;
        catRowA.mediaKey = sharedUri;
        catRowA.ownerKey = keyA;
        CatalogueTrackRow catRowB;
        catRowB.sourceIndex = 1;
        catRowB.mediaKey = sharedUri;
        catRowB.ownerKey = keyB;
        catTable.setRows({catRowA, catRowB});
        catTable.updateTrackRating(sharedUri, QString::fromStdString(recA), 80, true, keyA);
        QCOMPARE(catTable.rowAt(0)->rating0To100, 80);
        QCOMPARE(catTable.rowAt(0)->recordingSubject, QString::fromStdString(recA));
        QCOMPARE(catTable.rowAt(1)->rating0To100, StarRating::unset);
        QVERIFY(catTable.rowAt(1)->recordingSubject.isEmpty());
    }

    // Exercises the live MainWindow + QueuePlaylistDiffDialog apply and fork flows across an account switch
    // (~2.8 s due to full MainWindow construction, extension helper startup, and modal dialog runs).
    void queuePlaylistApplyAndForkPreservePerOccurrenceBindings()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.plapply.iso"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, extDir, resolveLog, true));

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        std::string backingPlId;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            domain::CreatePlaylist create;
            create.name = "Backing Mix";
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> created;
            QVERIFY(seed.submit(this, domain::CoreCommand{"plapply-create", domain::PlaylistCommand{std::move(create)}, {}},
                [&](auto r) { created = std::move(r); }).has_value());
            QVERIFY(QTest::qWaitFor([&] { return created.has_value(); }) && *created);
            backingPlId = *(*created)->playlistId;
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        NavigationFixture nav;
        QVERIFY2(nav.start({}, 10000, &gen), qPrintable(nav.startupError()));
        auto windowOwner = nav.makeWindow();
        MainWindow &window = *windowOwner;
        auto *navBar = window.findChild<NavigationBar *>();
        QVERIFY(navBar != nullptr);
        emit navBar->sectionRequested(NavigationBar::Section::Queue);
        QCoreApplication::processEvents();
        auto *queueScreen = window.findChild<QueueScreen *>();
        QVERIFY(queueScreen != nullptr);

        auto &app = nav.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *session = app.queueSession();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        const QString sharedUri = MediaRef{extId, u"SameUriPlaylist"_s}.toUri();

        // Admit Account A row so it is already bound (recA, lstA).
        Track seedA;
        seedA.path = sharedUri;
        seedA.title = u"Bound A"_s;
        seedA.extensionConnectionId = connA;
        std::optional<AppCore::LocalFileAdmissionResult> admA;
        app.admitExtensionTracks(&app, {seedA}, [&](auto r) { admA = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return admA.has_value(); }));
        QVERIFY(admA->items.size() == 1 && admA->items.first().track.has_value());
        Track boundA = *admA->items.first().track;
        const std::string recA = boundA.localCatalogue->recording.toStdString();
        const std::string lstA = boundA.extensionListingId.toStdString();

        // Switch to Account B and construct an UNBOUND Account B row with the SAME URI.
        std::optional<Async::Result<ActionResult>> swB;
        host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-B"_s}}, [&](auto r) { swB = std::move(r); });
        QString connB;
        QVERIFY(QTest::qWaitFor([&] {
            connB = host.activeConnectionId(extId);
            return swB.has_value() && !connB.isEmpty() && connB != connA;
        }));
        Track unboundB;
        unboundB.path = sharedUri;
        unboundB.title = u"Unbound B"_s;
        unboundB.extensionConnectionId = connB;

        // Backing playlist starts with boundA; live queue has {boundA, unboundB}.
        auto *snapshotStore = window.findChild<QueueSnapshotStore *>();
        QVERIFY(snapshotStore != nullptr);
        player.resetQueue({boundA, unboundB}, 0);
        const QVector<Track> liveQ = player.queue();
        snapshotStore->setQueueIdentity(u"playlist:1"_s, u"playlist"_s, 1, u"Backing Mix"_s,
                                        QString::fromStdString(backingPlId));
        snapshotStore->setBasePlaylistTracks({liveQ.at(0)});
        QVERIFY(nav.drain());

        // 1. ApplySelected through the real QueuePlaylistDiffDialog on MainWindow.
        {
            QTimer clickTimer;
            clickTimer.setInterval(10);
            QObject::connect(&clickTimer, &QTimer::timeout, &window, [&] {
                for (QWidget *w : QApplication::topLevelWidgets()) {
                    if (auto *dlg = qobject_cast<QueuePlaylistDiffDialog *>(w); dlg && dlg->isVisible()) {
                        for (QPushButton *btn : dlg->findChildren<QPushButton *>()) {
                            if (btn->text().startsWith(u"Apply "_s)) {
                                clickTimer.stop();
                                btn->click();
                                return;
                            }
                        }
                    }
                }
            });
            clickTimer.start();
            emit queueScreen->reviewPlaylistDiffRequested();
            QVERIFY(QTest::qWaitFor([&] {
                const auto core = domain::CoreStore::open(*corePath);
                if (!core) return false;
                const auto rows = core->playlistOccurrences(backingPlId);
                return rows && rows->size() == 2;
            }, 5000));
            clickTimer.stop();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto rows = core->playlistOccurrences(backingPlId);
            QVERIFY(rows && rows->size() == 2);
            const std::string row0Rec = std::string(md::textMember(rows->at(0).body, "recording"));
            const std::string row0Lst = std::string(md::textMember(rows->at(0).body, "bound_to"));
            const std::string row1Rec = std::string(md::textMember(rows->at(1).body, "recording"));
            const std::string row1Lst = std::string(md::textMember(rows->at(1).body, "bound_to"));
            QCOMPARE(row0Rec, recA);
            QCOMPARE(row0Lst, lstA);
            QVERIFY(!row1Rec.empty() && row1Rec != recA);
            QVERIFY(!row1Lst.empty() && row1Lst != lstA);
        }

        // 2. ForkAsNewPlaylist through the real QueuePlaylistDiffDialog on MainWindow.
        player.resetQueue({boundA, unboundB}, 0);
        snapshotStore->setBasePlaylistTracks({player.queue().at(0)});
        QVERIFY(nav.drain());
        {
            bool clickedFork = false;
            QTimer clickTimer;
            clickTimer.setInterval(10);
            QObject::connect(&clickTimer, &QTimer::timeout, &window, [&] {
                if (!clickedFork) {
                    for (QWidget *w : QApplication::topLevelWidgets()) {
                        if (auto *dlg = qobject_cast<QueuePlaylistDiffDialog *>(w); dlg && dlg->isVisible()) {
                            for (QPushButton *btn : dlg->findChildren<QPushButton *>()) {
                                if (btn->text().startsWith(u"Fork as New Playlist"_s)) {
                                    clickedFork = true;
                                    QMetaObject::invokeMethod(btn, &QPushButton::click, Qt::QueuedConnection);
                                    return;
                                }
                            }
                        }
                    }
                } else {
                    for (QWidget *top : QApplication::topLevelWidgets()) {
                        if (auto *input = qobject_cast<QInputDialog *>(top); input && input->isVisible()) {
                            clickTimer.stop();
                            input->setTextValue(u"Forked Same URI Mix"_s);
                            input->accept();
                            return;
                        }
                    }
                }
            });
            clickTimer.start();
            emit queueScreen->reviewPlaylistDiffRequested();
            std::string forkedPlId;
            QVERIFY(QTest::qWaitFor([&] {
                const auto core = domain::CoreStore::open(*corePath);
                if (!core) return false;
                const auto pls = core->playlists();
                if (!pls) return false;
                for (const auto &pl : *pls) {
                    if (md::textMember(pl.header, "name") == "Forked Same URI Mix") {
                        forkedPlId = std::string(md::textMember(pl.header, "playlist"));
                        return true;
                    }
                }
                return false;
            }, 5000));
            clickTimer.stop();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto rows = core->playlistOccurrences(forkedPlId);
            QVERIFY(rows && rows->size() == 2);
            const std::string row0Rec = std::string(md::textMember(rows->at(0).body, "recording"));
            const std::string row0Lst = std::string(md::textMember(rows->at(0).body, "bound_to"));
            const std::string row1Rec = std::string(md::textMember(rows->at(1).body, "recording"));
            const std::string row1Lst = std::string(md::textMember(rows->at(1).body, "bound_to"));
            QCOMPARE(row0Rec, recA);
            QCOMPARE(row0Lst, lstA);
            QVERIFY(!row1Rec.empty() && row1Rec != recA);
            QVERIFY(!row1Lst.empty() && row1Lst != lstA);
        }
    }

    void reservedExtensionOwnerTokenRefusedOnWireAndHost()
    {
        // 1. Wire decoder uses the real "connection" field: refuses "@extension" and accepts a valid 32-hex ID.
        QVERIFY(!ExtensionConnectionRef::read(
            QJsonObject{{u"connection"_s, u"@extension"_s}, {u"generation"_s, 1}}).has_value());
        const auto validRef = ExtensionConnectionRef::read(
            QJsonObject{{u"connection"_s, u"0123456789abcdef0123456789abcdef"_s}, {u"generation"_s, 1}});
        QVERIFY(validRef.has_value());
        QCOMPARE(validRef->id, u"0123456789abcdef0123456789abcdef"_s);

        // 2. Host wire connections.open and switchAccount refuse "@extension".
        QTemporaryDir root;
        QVERIFY(root.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(root.path()));
        const QString extId = u"example.reserved.wire"_s;
        const QString resolveLog = root.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(root, extId, root.filePath(u"data/extensions"_s), resolveLog, true));

        // Wire connections.open with account="@extension" (via helper's switch action) is rejected by host.
        {
            QFile sf(root.filePath(u"bin/conn_iso_helper.py"_s));
            QVERIFY(sf.open(QIODevice::ReadWrite));
            QByteArray content = sf.readAll();
            const QByteArray anchor = "emit({\"type\": \"reply\", \"id\": caller_req,\n                      \"error\": msg.get(\"error\") or {\"code\": \"switch_failed\"}})";
            const QByteArray repl = "emit({\"type\": \"reply\", \"id\": caller_req,\n                      \"result\": {**binding, \"kind\": \"message\", \"text\": (msg.get(\"error\") or {}).get(\"code\", \"switch_failed\")}})";
            QVERIFY(content.contains(anchor));
            content.replace(anchor, repl);
            QVERIFY(sf.resize(0) && sf.seek(0) && sf.write(content) == content.size());
        }
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        std::optional<Async::Result<ActionResult>> wireRes;
        host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"@extension"_s}},
                          [&](auto r) { wireRes = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return wireRes.has_value(); }));
        QVERIFY(wireRes->ok() && wireRes->value.has_value());
        QCOMPARE(wireRes->value->message, u"invalid_connection"_s);
        QCOMPARE(host.activeConnectionId(extId), connA);

        // Host entry point switchAccount refuses "@extension" immediately.
        std::optional<Async::Result<QJsonObject>> switchRes;
        host.switchAccount(extId, u"@extension"_s, {}, {}, [&](auto r) { switchRes = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return switchRes.has_value(); }));
        QVERIFY(!switchRes->ok());
        QCOMPARE(switchRes->error.code, u"invalid_connection"_s);

        // Host preparer refuses "@extension" as an explicit account pin.
        Track badPin;
        badPin.path = MediaRef{extId, u"vid-1"_s}.toUri();
        badPin.extensionConnectionId = u"@extension"_s;
        const auto prepared = host.prepareExtensionTrackObservation(badPin);
        QVERIFY(!prepared.has_value());
    }

    void authenticatedPlaybackIsolatesPublicRowsSiblingsAndCacheMiss()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"pubiso.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString ytmId = u"org.muzaiten.pubiso.ytm"_s;
        const QString qobuzId = u"org.muzaiten.pubiso.qobuz"_s;
        const QString helperPath = QDir(binDir).filePath(u"pubiso_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = sys.argv[1]
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-A", "name": "Account A"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "next": None,
                "items": [{
                    "ref": {"service": "youtube", "item": "video", "key": "PubR3Vid001"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PubR3Vid001",
                                "scope": "public", "playable": True,
                                "identifiers": ["youtube/video:PubR3Vid001"]},
                    "fields": {
                        "title": "Public Checked Title",
                        "released": "2021",
                        "duration_ms": 180000,
                        "identifiers": ["isrc:GBARL9300135"],
                    }
                }]
            }})
        elif m == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {
                    "title": "Account Resolved Title",
                    "artist": "Account Resolved Artist",
                    "artist_key": "UCprivartist000000000000",
                    "album_key": "MPREb_priv0000000",
                    "date": "2025",
                    "duration_ms": 222000,
                    "like_status": "like",
                    "isrc": "USRC17607839",
                },
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        auto writeManifest = [&](const QString &ext, const QJsonArray &services, const QJsonObject &serviceItems) {
            const QJsonObject m{
                {u"manifest_version"_s, 1}, {u"id"_s, ext}, {u"name"_s, ext}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{ext}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, services},
                {u"service_items"_s, serviceItems},
            };
            QFile mf(QDir(extDir).filePath(ext + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        writeManifest(ytmId, {u"youtube-music"_s, u"youtube"_s}, QJsonObject{
            {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
            {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
        });
        writeManifest(qobuzId, {u"qobuz"_s}, QJsonObject{
            {u"track"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
        });

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        auto connectExt = [&](const QString &ext) -> ExtensionConnectionRef {
            if (!host.setEnabled(ext, true, false, {capability})) return {};
            if (!host.handleIpc(u"extensions-connect"_s, {{u"id"_s, ext}}).value(u"ok"_s).toBool()) return {};
            ExtensionConnectionRef ref;
            if (!QTest::qWaitFor([&] {
                for (const auto &st : host.extensions()) {
                    if (st.id != ext) continue;
                    const bool catReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                        return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                    });
                    if (!catReady) return false;
                    for (const auto &c : st.connections) {
                        if (c.connected && !c.retired) { ref = c.ref; return true; }
                    }
                }
                return false;
            })) return {};
            return ref;
        };
        const auto ytmConn = connectExt(ytmId);
        const auto qobuzConn = connectExt(qobuzId);
        QVERIFY(!ytmConn.id.isEmpty() && !qobuzConn.id.isEmpty());

        // 1. Checked-provenance public row + same-URI public sibling + requeue + observation.
        {
            QObject owner;
            Replies browse;
            host.requestCatalogue(owner, ytmId, ytmConn, Browse{u"library"_s, {}}, browse.receive());
            QVERIFY2(browse.ready() && browse.page(), qPrintable(browse.error()));
        }
        Track pubYtm;
        pubYtm.path = MediaRef{ytmId, u"PubR3Vid001"_s}.toUri();
        pubYtm.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"PubR3Vid001"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({pubYtm, pubYtm});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == u"Account Resolved Title"_s;
        }));
        // Playing public row holds only display-only title/duration with account provenance.
        QCOMPARE(player.queue().at(0).durationMs, qint64{222000});
        QCOMPARE(player.queue().at(0).extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
        QVERIFY(player.queue().at(0).artistName.isEmpty());
        QVERIFY(player.queue().at(0).date.isEmpty());
        QVERIFY(player.queue().at(0).isrc.isEmpty());
        QVERIFY(player.queue().at(0).extensionLikeStatus.isEmpty());
        QVERIFY(player.queue().at(0).extensionArtistKey.isEmpty());
        QVERIFY(player.queue().at(0).extensionAlbumKey.isEmpty());
        QVERIFY(player.queue().at(0).extensionConnectionId.isEmpty());
        // Same-URI public sibling receives nothing from the account-authenticated reply.
        QVERIFY(player.queue().at(1).title.isEmpty());
        QCOMPARE(player.queue().at(1).durationMs, qint64{0});
        QVERIFY(!player.queue().at(1).hasAccountDisplayMetadata());
        QVERIFY(player.queue().at(1).artistName.isEmpty());
        QVERIFY(player.queue().at(1).isrc.isEmpty());
        QVERIFY(player.queue().at(1).extensionLikeStatus.isEmpty());
        QVERIFY(player.queue().at(1).extensionArtistKey.isEmpty());
        QVERIFY(player.queue().at(1).extensionAlbumKey.isEmpty());

        // Requeue the backfilled playing row, hydrate, and observe: the public cache takes only
        // held public metadata (never account-supplied title/duration), and public evidence uses
        // checked public facts exclusively.
        const Track requeuedYtm = player.queue().at(0);
        {
            QVector<Track> hydrateRequeued{requeuedYtm};
            app.hydrateExtensionTracks(hydrateRequeued);
            QVector<Track> hydrateFresh{pubYtm};
            app.hydrateExtensionTracks(hydrateFresh);
            QVERIFY(hydrateFresh.first().title != u"Account Resolved Title"_s);
            QCOMPARE(hydrateFresh.first().title, u"Public Checked Title"_s);
            QVERIFY(hydrateFresh.first().durationMs != qint64{222000});
            QCOMPARE(hydrateFresh.first().durationMs, qint64{180000});
            QVERIFY(hydrateFresh.first().artistName.isEmpty());
        }
        {
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {requeuedYtm}, [&](auto r) { res = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }));
            QVERIFY(res->items.size() == 1 && res->items.first().track.has_value());
            const std::string recId = res->items.first().track->localCatalogue->recording.toStdString();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto ev = core->evidenceFor(recId, "catalogue-metadata/1", 10);
            QVERIFY(ev && !ev->empty());
            const auto body = md::decodeRecord(ev->front().body);
            const auto *fields = md::member(*md::member(body, "value"), "fields");
            QVERIFY(fields);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*fields, "title"))), u"Public Checked Title"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*fields, "released"))), u"2021"_s);
            const auto badIsrc = core->linkHeads({recId, "identified-by", domain::LiteralTarget{"isrc:USRC17607839"}});
            QVERIFY(!badIsrc || badIsrc->heads.ids.empty());
        }

        // 2. Sibling: direct registered tuple (qobuz/track) with provenance cache miss (never browsed).
        //    Requeuing and observing the backfilled public row must never promote account-provenance
        //    display fields or any account playback fields into public evidence.
        Track pubQobuz;
        pubQobuz.path = MediaRef{qobuzId, u"12345678"_s}.toUri();
        pubQobuz.extensionListing = TrackListingIdentity{
            .service = u"qobuz"_s, .key = u"12345678"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({pubQobuz, pubQobuz});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == u"Account Resolved Title"_s;
        }));
        QCOMPARE(player.queue().at(0).extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
        QVERIFY(player.queue().at(0).isrc.isEmpty());
        QVERIFY(player.queue().at(0).extensionLikeStatus.isEmpty());
        QVERIFY(player.queue().at(1).title.isEmpty());
        QVERIFY(player.queue().at(1).isrc.isEmpty());
        QVERIFY(player.queue().at(1).extensionLikeStatus.isEmpty());

        const Track requeuedQobuz = player.queue().at(0);
        {
            QVector<Track> hydrateRequeued{requeuedQobuz};
            app.hydrateExtensionTracks(hydrateRequeued);
            QVector<Track> hydrateFresh{pubQobuz};
            app.hydrateExtensionTracks(hydrateFresh);
            QVERIFY(hydrateFresh.first().title.isEmpty());
            QCOMPARE(hydrateFresh.first().durationMs, qint64{0});
        }
        {
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {requeuedQobuz}, [&](auto r) { res = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }));
            QVERIFY(res->items.size() == 1 && res->items.first().track.has_value());
            const std::string recId = res->items.first().track->localCatalogue->recording.toStdString();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto ev = core->evidenceFor(recId, "catalogue-metadata/1", 10);
            QVERIFY(ev && !ev->empty());
            const auto body = md::decodeRecord(ev->front().body);
            const auto *fields = md::member(*md::member(body, "value"), "fields");
            QVERIFY(fields);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*fields, "title"))), u"12345678"_s);
            QVERIFY(md::member(*fields, "duration_ms") == nullptr);
            QVERIFY(md::member(*fields, "credits") == nullptr);
            QVERIFY(md::member(*fields, "released") == nullptr);
            QVERIFY(md::member(*fields, "identifiers") == nullptr);
            const auto badIsrc = core->linkHeads({recId, "identified-by", domain::LiteralTarget{"isrc:USRC17607839"}});
            QVERIFY(!badIsrc || badIsrc->heads.ids.empty());
        }
    }

    void invalidPublicKeyCatalogueProjectionKeepsAccountPin()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.pinproj"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"pinproj.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString scriptPath = QDir(binDir).filePath(u"pinproj_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
log_path = pathlib.Path(%2)
next_req = 1
pending_switch = {}
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
def open_acct(acct, on_req=None):
    global next_req
    rid = next_req; next_req += 1
    if on_req is not None: pending_switch[rid] = on_req
    emit({"type": "request", "id": rid, "method": "connections.open",
          "params": {"account": acct, "name": f"Acct {acct}"}, "deadline_ms": 4000})
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.pinproj", "version": "1.0"}, "capabilities": msg["granted"]})
        open_acct("acct-A")
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        rid = msg.get("id")
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue", "actions"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
        if rid in pending_switch:
            caller = pending_switch.pop(rid)
            emit({"type": "reply", "id": caller, "result": {**binding, "kind": "message", "text": "switched"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "next": None,
                "items": [
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "bad-public-key-too-long"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "bad-public-key-too-long",
                                    "scope": "public", "playable": True},
                        "fields": {"title": "Invalid Public Key Song"},
                    },
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "ValidPub001"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "ValidPub001",
                                    "scope": "public", "playable": True,
                                    "identifiers": ["youtube/video:ValidPub001"]},
                        "fields": {"title": "Valid Public Key Song"},
                    },
                ],
                "presentation": {
                    "pm_version": 1,
                    "components": [
                        {"type": "action", "action": "enqueue", "label": "enqueue-bad", "subject": {"row": 0}},
                        {"type": "action", "action": "enqueue", "label": "enqueue-valid", "subject": {"row": 1}},
                    ],
                },
            }})
        elif m == "media.resolve":
            with log_path.open("a", encoding="utf-8") as fh:
                fh.write(json.dumps({"connection": params_conn if (params_conn := p.get("connection", "")) else "",
                                     "item": p.get("item", "")}) + "\n")
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
            }})
        elif m == "actions.invoke" and p.get("action") == "switch":
            open_acct((p.get("input") or {}).get("account", "acct-B"), on_req=rid)
        elif m == "actions.invoke" and p.get("action") == "enqueue-bad-action":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "kind": "enqueue",
                "items": [{"item": "bad-public-key-too-long", "service": "youtube",
                           "scope": "public", "title": "Action Bad Key"}],
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
          QString::fromUtf8(QJsonDocument(QJsonArray{resolveLog}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(scriptPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject m{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, scriptPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s, u"actions"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
                {u"actions"_s, QJsonArray{
                    QJsonObject{{u"id"_s, u"switch"_s}, {u"label"_s, u"Switch"_s},
                        {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}},
                    QJsonObject{{u"id"_s, u"enqueue-bad-action"_s}, {u"label"_s, u"Enqueue Bad"_s},
                        {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] {
            connA = host.activeConnectionId(extId);
            if (connA.isEmpty()) return false;
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"library"_s);
        QVERIFY(route.ready());
        const auto session = route.reply->value->session;
        const Reference badRef{u"youtube"_s, u"video"_s, u"bad-public-key-too-long"_s};
        const Reference validRef{u"youtube"_s, u"video"_s, u"ValidPub001"_s};

        // 1. submitCatalogueAction Enqueue on invalid-key "public" item must keep Account A's pin.
        {
            std::optional<QJsonObject> reply;
            app.submitCatalogueAction(
                ActionSelection{route.route, route.serial, false, session, 1, badRef, player.queueRevision()},
                {}, [&](QJsonObject r) { reply = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return reply.has_value(); }));
            QVERIFY2(!reply->contains(u"error"_s), qPrintable(reply->value(u"error"_s).toString()));
        }
        // Control: valid-key public item projects as public without an account pin.
        {
            std::optional<QJsonObject> reply;
            app.submitCatalogueAction(
                ActionSelection{route.route, route.serial, false, session, 2, validRef, player.queueRevision()},
                {}, [&](QJsonObject r) { reply = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return reply.has_value(); }));
            QVERIFY2(!reply->contains(u"error"_s), qPrintable(reply->value(u"error"_s).toString()));
        }
        QCOMPARE(player.queue().size(), 2);
        const Track queuedBad = player.queue().at(0);
        const Track queuedValid = player.queue().at(1);
        QVERIFY(!queuedBad.extensionListing.has_value());
        QCOMPARE(queuedBad.extensionConnectionId, connA);
        QVERIFY(queuedValid.extensionListing.has_value() && !queuedValid.extensionListing->accountScoped);
        QVERIFY(queuedValid.extensionConnectionId.isEmpty());

        // Sibling projections: submitDirectCatalogueAction and actions.invoke also keep Account A's pin.
        {
            DirectActionSelection direct;
            direct.route = route.route;
            direct.serial = route.serial;
            direct.detail = false;
            direct.session = session;
            direct.items = {DirectActionItem::fromItem(route.page().items.at(0), 0)};
            direct.action = u"enqueue"_s;
            direct.revision = player.queueRevision();
            std::optional<QJsonObject> reply;
            app.submitDirectCatalogueAction(direct, [&](QJsonObject r) { reply = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return reply.has_value(); }));
            QVERIFY2(!reply->contains(u"error"_s), qPrintable(reply->value(u"error"_s).toString()));
            QCOMPARE(player.queue().size(), 3);
            QVERIFY(!player.queue().at(2).extensionListing.has_value());
            QCOMPARE(player.queue().at(2).extensionConnectionId, connA);
        }
        {
            std::optional<Async::Result<ActionResult>> actRes;
            host.invokeAction(extId, u"enqueue-bad-action"_s, {}, [&](auto r) { actRes = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return actRes.has_value(); }));
            QVERIFY(actRes->ok() && actRes->value && actRes->value->tracks.size() == 1);
            QVERIFY(!actRes->value->tracks.first().extensionListing.has_value());
            QCOMPARE(actRes->value->tracks.first().extensionConnectionId, connA);
        }

        auto switchAcct = [&](const QString &acct, const QString &fromConn) -> QString {
            std::optional<Async::Result<ActionResult>> r;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, acct}}, [&](auto rep) { r = std::move(rep); });
            if (!QTest::qWaitFor([&] {
                    const auto cur = host.activeConnectionId(extId);
                    const auto ext = host.serviceRouting()->extension(extId);
                    return r && !cur.isEmpty() && cur != fromConn && ext && ext->activeConnectionId == cur;
                })) return {};
            return host.activeConnectionId(extId);
        };
        auto readResolves = [&]() -> QVector<QJsonObject> {
            QVector<QJsonObject> out;
            for (const auto &line : readFile(resolveLog).split('\n')) {
                if (line.trimmed().isEmpty()) continue;
                out.append(QJsonDocument::fromJson(line).object());
            }
            return out;
        };

        // 2. Switch to Account B: invalid-key row stops visibly and NEVER resolves through Account B;
        //    valid-key public control resolves through Account B.
        const QString connB = switchAcct(u"acct-B"_s, connA);
        QVERIFY(!connB.isEmpty());
        QCOMPARE(host.serviceRouting()->routeTrack(player.queue().at(0)).status,
                 ServiceRouteResult::Status::AccountNotSignedIn);
        QSignalSpy blockedSpy(&player, &PlayerCore::trackStartBlocked);
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return blockedSpy.count() >= 1; }));
        QVERIFY(!blockedSpy.first().first().toString().isEmpty());
        QVERIFY(readResolves().isEmpty());

        player.playAt(1);
        QVERIFY(QTest::qWaitFor([&] { return readResolves().size() == 1; }));
        QCOMPARE(readResolves().last().value(u"item"_s).toString(), u"ValidPub001"_s);
        QCOMPARE(readResolves().last().value(u"connection"_s).toString(), connB);

        // 3. Switch back to Account A: invalid-key row resolves through Account A and never B.
        const QString connA2 = switchAcct(u"acct-A"_s, connB);
        QVERIFY(!connA2.isEmpty());
        const auto routeA2 = host.serviceRouting()->routeTrack(player.queue().at(0));
        QCOMPARE(routeA2.status, ServiceRouteResult::Status::Routed);
        QCOMPARE(routeA2.connectionId, connA2);
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            const auto logs = readResolves();
            return std::ranges::any_of(logs, [&](const QJsonObject &obj) {
                return obj.value(u"item"_s).toString() == u"bad-public-key-too-long"_s
                    && obj.value(u"connection"_s).toString() == connA2;
            });
        }));
        for (const QJsonObject &obj : readResolves()) {
            if (obj.value(u"item"_s).toString() == u"bad-public-key-too-long"_s) {
                QCOMPARE(obj.value(u"connection"_s).toString(), connA2);
            }
        }
    }

    void committedCoreRatingUpdatesOnlyBoundOwnerOrRecording()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.rateiso"_s;
        const QString resolveLog = stateRoot.filePath(u"resolves.jsonl"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extId, stateRoot.filePath(u"data/extensions"_s), resolveLog, true));

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *ratingSync = app.ratingSyncService();
        QVERIFY(ratingSync != nullptr);
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extId); return !connA.isEmpty(); }));

        const QString sharedUri = MediaRef{extId, u"SharedRateKey"_s}.toUri();
        auto admitFor = [&](const QString &conn) -> std::pair<QString, QString> {
            Track t;
            t.path = sharedUri;
            t.extensionConnectionId = conn;
            t.title = u"Shared Rate Song"_s;
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {t}, [&](auto r) { res = std::move(r); });
            if (!QTest::qWaitFor([&] { return res.has_value(); }) || res->items.size() != 1
                || !res->items.first().track || !res->items.first().track->localCatalogue) return {};
            return {res->items.first().track->localCatalogue->recording, res->items.first().track->extensionListingId};
        };

        const auto [recA, lstA] = admitFor(connA);
        QVERIFY(!recA.isEmpty() && !lstA.isEmpty());

        QString connB;
        {
            std::optional<Async::Result<ActionResult>> r;
            host.invokeAction(extId, u"switch"_s, {{u"account"_s, u"acct-B"_s}}, [&](auto rep) { r = std::move(rep); });
            QVERIFY(QTest::qWaitFor([&] {
                connB = host.activeConnectionId(extId);
                return r && !connB.isEmpty() && connB != connA;
            }));
        }
        const auto [recB, lstB] = admitFor(connB);
        QVERIFY(!recB.isEmpty() && !lstB.isEmpty() && recA != recB);

        // Queue four same-URI rows: bound A, bound B, unbound owner A, unbound owner B.
        Track boundA;
        boundA.path = sharedUri;
        boundA.extensionConnectionId = connA;
        boundA.extensionListingId = lstA;
        boundA.localCatalogue = LocalCatalogueIdentity{};
        boundA.localCatalogue->recording = recA;
        boundA.localCatalogue->canonicalRecording = recA;
        boundA.localCatalogue->observedRecording = recA;
        boundA.effectiveRating0To100 = Rating::unset;

        Track boundB;
        boundB.path = sharedUri;
        boundB.extensionConnectionId = connB;
        boundB.extensionListingId = lstB;
        boundB.localCatalogue = LocalCatalogueIdentity{};
        boundB.localCatalogue->recording = recB;
        boundB.localCatalogue->canonicalRecording = recB;
        boundB.localCatalogue->observedRecording = recB;
        boundB.effectiveRating0To100 = 40;
        boundB.hasUserRating = true;

        Track unboundA;
        unboundA.path = sharedUri;
        unboundA.extensionConnectionId = connA;
        unboundA.effectiveRating0To100 = Rating::unset;

        Track unboundB;
        unboundB.path = sharedUri;
        unboundB.extensionConnectionId = connB;
        unboundB.effectiveRating0To100 = 60;
        unboundB.hasUserRating = true;

        player.resetQueue({boundA, boundB, unboundA, unboundB});
        const ExtensionTrackOwnerKey ownerA{sharedUri, ObservationScope::Account, extId, connA};

        // 1. Commit rating 80 for recording A via RatingSyncService::editPersonalAnnotation.
        {
            std::optional<QString> err;
            ratingSync->editPersonalAnnotation(recA, {}, 80, std::nullopt,
                [&](QString, std::vector<std::string>, QString error) { err = std::move(error); },
                0, ownerA);
            QVERIFY(QTest::qWaitFor([&] { return err.has_value(); }));
            QVERIFY2(err->isEmpty(), qPrintable(*err));
        }
        QCOMPARE(player.queue().at(0).effectiveRating0To100, 80);
        QVERIFY(player.queue().at(0).hasUserRating);
        QCOMPARE(player.queue().at(2).effectiveRating0To100, 80);
        QVERIFY(player.queue().at(2).hasUserRating);
        // Independently bound recording B and unbound owner B must remain untouched.
        QCOMPARE(player.queue().at(1).effectiveRating0To100, 40);
        QVERIFY(player.queue().at(1).hasUserRating);
        QCOMPARE(player.queue().at(3).effectiveRating0To100, 60);
        QVERIFY(player.queue().at(3).hasUserRating);

        // 2. Sibling: clearing recording A's rating clears only A's bound/unbound rows, never B's.
        {
            std::optional<QString> err;
            ratingSync->editPersonalAnnotation(recA, {}, Rating::unset, std::nullopt,
                [&](QString, std::vector<std::string>, QString error) { err = std::move(error); },
                0, ownerA);
            QVERIFY(QTest::qWaitFor([&] { return err.has_value(); }));
            QVERIFY2(err->isEmpty(), qPrintable(*err));
        }
        QCOMPARE(player.queue().at(0).effectiveRating0To100, Rating::unset);
        QVERIFY(!player.queue().at(0).hasUserRating);
        QCOMPARE(player.queue().at(2).effectiveRating0To100, Rating::unset);
        QVERIFY(!player.queue().at(2).hasUserRating);
        QCOMPARE(player.queue().at(1).effectiveRating0To100, 40);
        QVERIFY(player.queue().at(1).hasUserRating);
        QCOMPARE(player.queue().at(3).effectiveRating0To100, 60);
        QVERIFY(player.queue().at(3).hasUserRating);
    }

    void fencedExtensionAnnotation_data()
    {
        QTest::addColumn<bool>("staleBeforeCommit");
        QTest::addColumn<bool>("removeAfterCommit");
        QTest::addColumn<bool>("preference");
        QTest::newRow("stale-before-commit") << true << false << false;
        QTest::newRow("valid-rating") << false << false << false;
        QTest::newRow("valid-preference") << false << false << true;
        QTest::newRow("removed-after-commit") << false << true << false;
    }

    void fencedExtensionAnnotation()
    {
        QFETCH(bool, staleBeforeCommit);
        QFETCH(bool, removeAfterCommit);
        QFETCH(bool, preference);

        QTemporaryDir root;
        QVERIFY(root.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(root.path()));
        const auto extension = u"example.annotation.atomic"_s;
        QVERIFY(writeAccountRoutingHelper(root, extension, root.filePath(u"data/extensions"_s),
            root.filePath(u"resolves.jsonl"_s), true));

        const auto generation = domain::GenerationId::mint();
        const auto profile = StoreGeneration::select().profile();
        const auto corePath = domain::CorePath::checked(profile, generation);
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto result) { ready = std::move(result); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &generation), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extension, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extension}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] { return !host.activeConnectionId(extension).isEmpty(); }));

        Track track;
        track.path = MediaRef{extension, u"FreshAnnotation01"_s}.toUri();
        track.title = u"Fresh annotation"_s;
        track.extensionConnectionId = host.activeConnectionId(extension);
        player.resetQueue({track});
        const auto revision = player.queueRevision();
        const auto occurrence = player.queue().front().queueOccurrenceId;
        QVERIFY(!occurrence.isEmpty());
        QVERIFY(!player.queue().front().localCatalogue);

        const auto heldCounts = [&] {
            return querySqlStr(corePath->filePath(), uR"(
                SELECT (SELECT count(*) FROM record) || ',' ||
                       (SELECT count(*) FROM ops_observation_identity) || ',' ||
                       (SELECT count(*) FROM ops_command WHERE kind='annotation') || ',' ||
                       (SELECT count(*) FROM ops_source_group) || ',' ||
                       (SELECT revision FROM ops_catalogue_revision)
            )"_s);
        };
        const auto before = heldCounts();
        QVERIFY(!before.isEmpty());

        struct CommitBarrier {
            std::binary_semaphore staged{0}, resume{0};
        };
        const auto barrier = std::make_shared<CommitBarrier>();
        bool released = false;
        const auto previousHook = domain::setObservationAnnotationCommitHookForTesting(staleBeforeCommit
            ? domain::ObservationAnnotationCommitHook([barrier] {
                barrier->staged.release();
                barrier->resume.acquire();
              })
            : domain::ObservationAnnotationCommitHook{});
        const QScopeGuard restoreHook([&] {
            if (!released && staleBeforeCommit) barrier->resume.release();
            domain::setObservationAnnotationCommitHookForTesting(previousHook);
        });

        bool removedAtProjection = false;
        std::optional<unsigned> ratingAtProjection;
        QObject projectionWitness;
        if (removeAfterCommit) {
            QObject::connect(&player, &PlayerCore::queueChanged, &projectionWitness, [&] {
                if (removedAtProjection || player.queue().isEmpty()) return;
                const auto &queued = player.queue().front();
                if (!queued.localCatalogue) return;
                if (const auto core = domain::CoreStore::open(*corePath); core) {
                    const auto installation = core->installation();
                    const std::array subjects{queued.localCatalogue->recording.toStdString()};
                    if (installation) {
                        const auto ratings = core->activeRatings(installation->listener, subjects);
                        if (ratings && ratings->size() == 1) ratingAtProjection = ratings->front().score;
                    }
                }
                removedAtProjection = true;
                player.resetQueue({});
            });
        }

        QVERIFY(app.ipc() && !app.ipc()->serverPath().isEmpty());
        QLocalSocket socket;
        socket.connectToServer(app.ipc()->serverPath());
        QVERIFY(QTest::qWaitFor([&] { return socket.state() == QLocalSocket::ConnectedState; }));
        QJsonObject args{{u"occurrence"_s, occurrence}, {u"revision"_s, static_cast<qint64>(revision)}};
        if (preference) args.insert(u"preference"_s, u"like"_s);
        else args.insert(u"rating"_s, 71);
        const QJsonObject request{{u"command"_s, preference ? u"prefer"_s : u"rate"_s}, {u"args"_s, args}};
        const auto line = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        QCOMPARE(socket.write(line), line.size());
        socket.flush();

        if (staleBeforeCommit) {
            QVERIFY(QTest::qWaitFor([&] { return barrier->staged.try_acquire(); }));
            QCOMPARE(heldCounts(), before);
            player.resetQueue({});
            QVERIFY(player.queueRevision() > revision);
            released = true;
            barrier->resume.release();
        }

        QByteArray buffer;
        QVERIFY(QTest::qWaitFor([&] {
            buffer += socket.readAll();
            return buffer.contains('\n');
        }));
        const auto reply = QJsonDocument::fromJson(buffer.left(buffer.indexOf('\n'))).object();
        socket.disconnectFromServer();

        const auto core = domain::CoreStore::open(*corePath);
        QVERIFY(core);
        const auto observation = resolveExtensionObservation(*core, *app.serviceRouting(), track);
        if (staleBeforeCommit) {
            QVERIFY(!reply.value(u"ok"_s).toBool());
            QCOMPARE(reply.value(u"error"_s).toString(), u"Queue revision is stale or invalid"_s);
            QVERIFY(!observation.found());
            QCOMPARE(heldCounts(), before);
            QVERIFY(player.queue().isEmpty());
            return;
        }

        QVERIFY2(reply.value(u"ok"_s).toBool(), buffer.constData());
        const auto receipt = reply.value(preference ? u"preferenceEdit"_s : u"ratingEdit"_s).toObject();
        QVERIFY(receipt.value(u"id"_s).toString().startsWith(u"edit_"_s));
        QVERIFY(observation.found());
        const auto recording = core->find(observation.recordingId);
        const auto listing = core->find(observation.listingId);
        QVERIFY(recording && *recording && listing && *listing);
        QCOMPARE(receipt.value(preference ? u"subject"_s : u"recording"_s).toString(),
            QString::fromStdString(observation.recordingId));
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_source_group"_s), u"1"_s);
        const auto installation = core->installation();
        QVERIFY(installation);
        if (preference) {
            const auto view = core->preferenceView(installation->listener, observation.recordingId);
            QVERIFY(view && view->value == domain::Preference::Like);
            QCOMPARE(receipt.value(u"value"_s).toString(), u"like"_s);
        } else {
            const std::array subjects{observation.recordingId};
            const auto ratings = core->activeRatings(installation->listener, subjects);
            QVERIFY(ratings && ratings->size() == 1 && ratings->front().score == 71u);
            QCOMPARE(receipt.value(u"value"_s).toInt(), 71);
        }
        if (removeAfterCommit) {
            QVERIFY(removedAtProjection);
            QCOMPARE(ratingAtProjection, std::optional(71u));
            QVERIFY(player.queueRevision() > revision && player.queue().isEmpty());
        } else {
            QCOMPARE(player.queueRevision(), revision);
            QCOMPARE(player.queue().size(), 1);
            const auto &queued = player.queue().front();
            QCOMPARE(queued.queueOccurrenceId, occurrence);
            QVERIFY(queued.localCatalogue);
            QCOMPARE(queued.localCatalogue->recording, QString::fromStdString(observation.recordingId));
            QCOMPARE(queued.extensionListingId, QString::fromStdString(observation.listingId));
            if (!preference) {
                QVERIFY(queued.hasUserRating);
                QCOMPARE(queued.effectiveRating0To100, 71);
            }
        }
    }

    void unpinnedConnectedAndConnectionlessAdmissionMatchPlayerOwner()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extConn = u"example.ownerkey.conn"_s;
        const QString extConnless = u"example.ownerkey.connless"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(writeAccountRoutingHelper(stateRoot, extConn, extDir,
                                          stateRoot.filePath(u"conn_resolves.jsonl"_s), /*connected=*/true));
        QVERIFY(writeAccountRoutingHelper(stateRoot, extConnless, extDir,
                                          stateRoot.filePath(u"connless_resolves.jsonl"_s), /*connected=*/false));
        // Give each extension its own helper script path so both can run concurrently.
        {
            const QString srcScript = stateRoot.filePath(u"bin/conn_iso_helper.py"_s);
            const QString connlessScript = stateRoot.filePath(u"bin/connless_helper.py"_s);
            QVERIFY(QFile::copy(srcScript, connlessScript));
            QVERIFY(QFile::setPermissions(connlessScript, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
            // Rewrite conn_iso_helper.py back for extConn and point extConnless manifest to connlessScript.
            QVERIFY(writeAccountRoutingHelper(stateRoot, extConn, extDir,
                                              stateRoot.filePath(u"conn_resolves.jsonl"_s), /*connected=*/true));
            QFile mf(extDir + u"/"_s + extConnless + u".extension.json"_s);
            QVERIFY(mf.open(QIODevice::ReadWrite));
            auto obj = QJsonDocument::fromJson(mf.readAll()).object();
            obj.insert(u"executable"_s, connlessScript);
            QVERIFY(mf.resize(0) && mf.seek(0));
            mf.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extConn, true), qPrintable(host.lastError()));
        QVERIFY2(host.setEnabled(extConnless, true), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extConn}}).value(u"ok"_s).toBool());
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(extConn); return !connA.isEmpty(); }));

        // 1. Unpinned bare URI on a connected extension: admission and PlayerCore share the active
        //    account owner key, so patchExtensionIdentity binds the live row and currentTrack.
        Track bareConn;
        bareConn.path = MediaRef{extConn, u"BareConnKey"_s}.toUri();
        bareConn.title = u"Unpinned Connected Song"_s;
        const auto connOwner = extensionTrackOwnerKey(bareConn, host.serviceRouting().get());
        QVERIFY(connOwner.has_value() && !connOwner->isPublic());
        QCOMPARE(connOwner->account, connA);

        player.resetQueue({bareConn});
        player.presentTrack(player.queue().at(0));
        QVERIFY(!player.queue().at(0).localCatalogue.has_value());
        {
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {bareConn}, [&](auto r) { res = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }));
            QVERIFY2(res->items.size() == 1 && res->items.first().track.has_value(),
                     qPrintable(res->items.first().error));
            const QString recId = res->items.first().track->localCatalogue->recording;
            const QString lstId = res->items.first().track->extensionListingId;
            QVERIFY(recId.startsWith(u"recording_"_s) && lstId.startsWith(u"listing_"_s));
            QVERIFY(player.queue().at(0).localCatalogue.has_value());
            QCOMPARE(player.queue().at(0).localCatalogue->recording, recId);
            QCOMPARE(player.queue().at(0).extensionListingId, lstId);
            QVERIFY(player.currentTrack().localCatalogue.has_value());
            QCOMPARE(player.currentTrack().localCatalogue->recording, recId);

            // Subject-only rating update hits the bound live row and currentTrack.
            player.updateTrackRating(QString{}, 90, true, false, recId);
            QCOMPARE(player.queue().at(0).effectiveRating0To100, 90);
            QCOMPARE(player.currentTrack().effectiveRating0To100, 90);
        }

        // 2. Sibling: unpinned bare URI on an actually connectionless extension resolves to @extension
        //    in both admission and PlayerCore and binds cleanly.
        Track bareConnless;
        bareConnless.path = MediaRef{extConnless, u"BareConnlessKey"_s}.toUri();
        bareConnless.title = u"Connectionless Song"_s;
        const auto connlessOwner = extensionTrackOwnerKey(bareConnless, host.serviceRouting().get());
        QVERIFY(connlessOwner.has_value() && !connlessOwner->isPublic());
        QCOMPARE(connlessOwner->account, QString(ExtensionCatalogue::extensionOwnerAccountToken));

        player.resetQueue({bareConnless});
        player.presentTrack(player.queue().at(0));
        {
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {bareConnless}, [&](auto r) { res = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }));
            QVERIFY2(res->items.size() == 1 && res->items.first().track.has_value(),
                     qPrintable(res->items.first().error));
            const QString recId = res->items.first().track->localCatalogue->recording;
            const QString lstId = res->items.first().track->extensionListingId;
            QVERIFY(player.queue().at(0).localCatalogue.has_value());
            QCOMPARE(player.queue().at(0).localCatalogue->recording, recId);
            QCOMPARE(player.queue().at(0).extensionListingId, lstId);
            player.updateTrackRating(QString{}, 70, true, false, recId);
            QCOMPARE(player.queue().at(0).effectiveRating0To100, 70);
            QCOMPARE(player.currentTrack().effectiveRating0To100, 70);
        }
    }

    void dualAnnotatedV29LegacyPairWinsAndNoPathMintsNewPair()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extId = u"example.v29dual"_s;
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"v29dual.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }
        const QString scriptPath = QDir(binDir).filePath(u"v29dual_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.v29dual", "version": "1.0"}, "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-A", "name": "Account A"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "next": None,
                "items": [
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "DualV29Vid1"},
                        "subject_kind": "recording", "scope": "account",
                        "listing": {"service": "youtube-music", "item": "video", "key": "DualV29Vid1",
                                    "scope": "account", "playable": True},
                        "fields": {"title": "Dual Rated Song"},
                    },
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "SoloV29Vid3"},
                        "subject_kind": "recording", "scope": "account",
                        "listing": {"service": "youtube-music", "item": "video", "key": "SoloV29Vid3",
                                    "scope": "account", "playable": True},
                        "fields": {"title": "Solo V29 Song"},
                    },
                ],
            }})
        elif m == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {"title": "Dual Rated Song", "artist": "V29 Artist", "date": "2024"},
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(scriptPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject m{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, scriptPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);

        const std::string recV29Rated = md::TypeId::mint("recording").format();
        const std::string lstV29Rated = md::TypeId::mint("listing").format();
        const std::string recNew1 = md::TypeId::mint("recording").format();
        const std::string lstNew1 = md::TypeId::mint("listing").format();

        const std::string recV29Listened = md::TypeId::mint("recording").format();
        const std::string lstV29Listened = md::TypeId::mint("listing").format();
        const std::string recNew2 = md::TypeId::mint("recording").format();
        const std::string lstNew2 = md::TypeId::mint("listing").format();

        const std::string recV29Solo = md::TypeId::mint("recording").format();
        const std::string lstV29Solo = md::TypeId::mint("listing").format();

        // First boot once to establish the single authorized account connection ID.
        QString connA;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator init(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            init.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }
        {
            RuntimeFixture boot;
            QVERIFY2(boot.start({}, 10000, &gen), qPrintable(boot.startupError()));
            auto &bootHost = *boot.core().extensionHost();
            QVERIFY(QTest::qWaitFor([&] {
                return bootHost.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
            }));
            QVERIFY2(bootHost.setEnabled(extId, true, false, {capability}), qPrintable(bootHost.lastError()));
            QVERIFY(bootHost.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
            QVERIFY(QTest::qWaitFor([&] { connA = bootHost.activeConnectionId(extId); return !connA.isEmpty(); }));
            QVERIFY(boot.shutdown());
        }

        // Seed all three test pairs, annotations, and history listen.
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto snap = domain::CoreStore::open(*corePath);
            QVERIFY(snap && snap->installation());
            const std::string listener = snap->installation()->listener;

            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            auto addPair = [&](const std::string &recId, const std::string &lstId,
                               const QString &service, const QString &key, const QString &inst) {
                md::Value r{md::Value::Map{}}, l{md::Value::Map{}};
                md::setMember(r, "id", md::stringValue(recId));
                md::setMember(l, "id", md::stringValue(lstId));
                md::setMember(l, "service", md::stringValue(service.toStdString()));
                md::setMember(l, "key", md::stringValue(key.toStdString()));
                md::setMember(l, "scope", md::stringValue("account"));
                md::setMember(l, "instance", md::stringValue(inst.toStdString()));
                batch.records.push_back({md::RecordKind::Recording, md::encodeRecord(r)});
                batch.records.push_back({md::RecordKind::Listing, md::encodeRecord(l)});
            };
            const QString legacyInst = extId + u"/media/recording/recording"_s;
            const QString acctInst = extId + u"/"_s + connA + u"/video/recording"_s;
            addPair(recV29Rated, lstV29Rated, extId, u"DualV29Vid1"_s, legacyInst);
            addPair(recNew1, lstNew1, u"youtube-music"_s, u"DualV29Vid1"_s, acctInst);
            addPair(recV29Listened, lstV29Listened, extId, u"DualV29Vid2"_s, legacyInst);
            addPair(recNew2, lstNew2, u"youtube-music"_s, u"DualV29Vid2"_s, acctInst);
            addPair(recV29Solo, lstV29Solo, extId, u"SoloV29Vid3"_s, legacyInst);

            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
            QVERIFY(seed.submit(nullptr, domain::CoreCommand{"seed-v29dual", std::move(batch), {}},
                [&](auto r) { res = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

            // Rate recV29Rated (80) and set no_learn on recNew1 and recNew2.
            res.reset();
            QVERIFY(seed.submit(nullptr, domain::CoreCommand{
                md::TypeId::mint("edit").format(),
                domain::EditAnnotation{listener, recV29Rated, 1000, domain::RatingEdit{80u}, {}}, {}},
                [&](auto r) { res = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

            res.reset();
            QVERIFY(seed.submit(nullptr, domain::CoreCommand{
                "seed-nolearn",
                domain::EditRadioAnnotations{domain::RadioAnnotation::NoLearn, 2000,
                    {{recNew1, true}, {recNew2, true}}}, {}},
                [&](auto r) { res = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }) && *res);

            // Record ONLY a history listen for recV29Listened (zero ratings/flags/preferences in Core).
            std::optional<domain::CoreResult<domain::NativeListenOutcome>> listened;
            QVERIFY(seed.submit(nullptr, domain::ListenCommand{
                md::TypeId::mint("listen").format(), recV29Listened,
                md::buildTwinRecord("{\"utc\":1770012345000,\"precision\":\"millisecond\",\"anchor\":\"start\"}\n"),
                {}, {}}, [&](auto r) { listened = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return listened.has_value(); }) && *listened);

            bool flushed = false;
            seed.flush(nullptr, [&](bool) { flushed = true; });
            QVERIFY(QTest::qWaitFor([&] { return flushed; }));

            // Insert ops_observation_identity rows for legacy v29 pairs and pre-existing newer account pairs.
            sqlite3 *rawDb = nullptr;
            QCOMPARE(sqlite3_open_v2(corePath->filePath().toUtf8().constData(), &rawDb, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(rawDb); });
            auto insertCoord = [&](const QString &acct, const QString &svc, const char *item,
                                   const char *key, const char *kind, const std::string &pubId) {
                sqlite3_stmt *stmt = nullptr;
                QCOMPARE(sqlite3_prepare_v2(rawDb,
                    "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                    "VALUES(1,?1,?2,?3,?4,?5,?6,?7)", -1, &stmt, nullptr), SQLITE_OK);
                const auto e = extId.toUtf8();
                const auto a = acct.toUtf8();
                const auto s = svc.toUtf8();
                QCOMPARE(sqlite3_bind_text(stmt, 1, e.constData(), e.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 3, s.constData(), s.size(), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 4, item, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 5, key, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 6, kind, -1, SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_bind_text(stmt, 7, pubId.c_str(), static_cast<int>(pubId.size()), SQLITE_TRANSIENT), SQLITE_OK);
                QCOMPARE(sqlite3_step(stmt), SQLITE_DONE);
                sqlite3_finalize(stmt);
            };
            insertCoord(u"media"_s, extId, "recording", "DualV29Vid1", "recording", recV29Rated);
            insertCoord(u"media"_s, extId, "recording", "DualV29Vid1", "listing", lstV29Rated);
            insertCoord(connA, u"youtube"_s, "video", "DualV29Vid1", "recording", recNew1);
            insertCoord(connA, u"youtube-music"_s, "video", "DualV29Vid1", "listing", lstNew1);

            insertCoord(u"media"_s, extId, "recording", "DualV29Vid2", "recording", recV29Listened);
            insertCoord(u"media"_s, extId, "recording", "DualV29Vid2", "listing", lstV29Listened);
            insertCoord(connA, u"youtube"_s, "video", "DualV29Vid2", "recording", recNew2);
            insertCoord(connA, u"youtube-music"_s, "video", "DualV29Vid2", "listing", lstNew2);

            insertCoord(u"media"_s, extId, "recording", "SoloV29Vid3", "recording", recV29Solo);
            insertCoord(u"media"_s, extId, "recording", "SoloV29Vid3", "listing", lstV29Solo);

            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            if (host.activeConnectionId(extId).isEmpty()) return false;
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        // 1. Migrated v29 rating vs newer account pair with no_learn: legacy wins and counts conflict.
        const std::uint64_t conflictsBefore = observationPairConflictCount();
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            Track lookupTrack;
            lookupTrack.path = MediaRef{extId, u"DualV29Vid1"_s}.toUri();
            lookupTrack.extensionConnectionId = connA;
            const auto match = resolveExtensionObservation(*core, *host.serviceRouting(), lookupTrack);
            QVERIFY(match.found());
            QCOMPARE(match.recordingId, recV29Rated);
            QCOMPARE(match.listingId, lstV29Rated);
            QVERIFY(match.pairConflict);
            QCOMPARE(observationPairConflictCount(), conflictsBefore + 1);
        }

        // Enrichment on the dual-annotated track attaches recV29Rated to the live queue row.
        Track liveRow;
        liveRow.path = MediaRef{extId, u"DualV29Vid1"_s}.toUri();
        liveRow.extensionConnectionId = connA;
        player.resetQueue({liveRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.queue().at(0).localCatalogue.has_value()
                && player.queue().at(0).localCatalogue->recording == QString::fromStdString(recV29Rated);
        }));

        // 2. Sibling 1: migrated v29 pair carrying ONLY a recorded listen in HistoryStore beats
        //    an annotated newer pair and counts observation_pair_conflict.
        const std::uint64_t conflictsBeforeListen = observationPairConflictCount();
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            Track listenLookup;
            listenLookup.path = MediaRef{extId, u"DualV29Vid2"_s}.toUri();
            listenLookup.extensionConnectionId = connA;
            const auto match = resolveExtensionObservation(*core, *host.serviceRouting(), listenLookup);
            QVERIFY(match.found());
            QCOMPARE(match.recordingId, recV29Listened);
            QCOMPARE(match.listingId, lstV29Listened);
            QVERIFY(match.pairConflict);
            QCOMPARE(observationPairConflictCount(), conflictsBeforeListen + 1);
        }

        // 3. Sibling 2: catalogue item lookup prefers recV29Rated, and ExtensionHost::admitCatalogue
        //    on SoloV29Vid3 reuses recV29Solo/lstV29Solo without minting a newer observation pair.
        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"library"_s);
        QVERIFY(route.ready());
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto catRec = resolveCatalogueItemObservation(
                *core, *host.serviceRouting(), route.reply->value->session,
                route.page().items.at(0), md::RecordKind::Recording);
            QVERIFY(catRec.has_value());
            QCOMPARE(*catRec, recV29Rated);
        }
        const QUuid admitAct = QUuid::createUuid();
        {
            std::optional<AdmissionResult> admitted;
            host.admitCatalogue({route.select(1), admitAct}, [&](auto r) { admitted = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }));
            QVERIFY2(admitted->has_value() && (*admitted)->observation.has_value(),
                     admitted->has_value() ? "" : admitted->error().detail.c_str());
            QCOMPARE((*admitted)->observation->subject, recV29Solo);
            QCOMPARE((*admitted)->observation->listing, lstV29Solo);
        }
        // Replay with the same command UUID succeeds idempotently.
        {
            std::optional<AdmissionResult> replayed;
            host.admitCatalogue({route.select(1), admitAct}, [&](auto r) { replayed = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return replayed.has_value(); }));
            QVERIFY(*replayed && (*replayed)->replayed && (*replayed)->observation);
            QCOMPARE((*replayed)->observation->subject, recV29Solo);
        }
        // Verify ZERO newer ops_observation_identity row was minted for SoloV29Vid3.
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const QString curConn = host.activeConnectionId(extId);
            const auto newerRec = core->observationIdentity(ObservationIdentity::accountCoordinate(
                extId, curConn, {u"youtube"_s, u"video"_s, u"SoloV29Vid3"_s}, md::RecordKind::Recording));
            QVERIFY(newerRec && !newerRec->has_value());
            const auto newerLst = core->observationIdentity(ObservationIdentity::accountCoordinate(
                extId, curConn, {u"youtube"_s, u"video"_s, u"SoloV29Vid3"_s}, md::RecordKind::Listing));
            QVERIFY(newerLst && !newerLst->has_value());
        }
    }

    // Playing a public listing through an authenticated account fills masked display fields that
    // stay present in the user's private sinks (history, scrobble payloads, queue snapshots,
    // playlists, clipboard, local radio state, and private exports) while being dropped at every
    // shared boundary (catalogue-metadata/public evidence in every export, public caches, public
    // sibling merges, and extension-facing reads or radio seeds for a different extension or
    // account). Account-pinned rows retain those fields across all sinks.
    void publicPlaybackAccountDisplayStaysPrivateAndDropsAtSharedBoundaries()
    {
        namespace md = muzaiten::musicdata;
        namespace domain = muzaiten::domain;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"publeak.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }
        const QString reportLogPath = stateRoot.filePath(u"playback-reports.jsonl"_s);

        const QString extId = u"org.muzaiten.publeak.ytm"_s;
        const QString otherExtId = u"org.muzaiten.publeak.other"_s;
        const QString helperPath = QDir(binDir).filePath(u"publeak_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
report_log = pathlib.Path(%2)
ext_id = sys.argv[1]
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-A", "name": "Account A"}, "deadline_ms": 4000})
    elif t == "event":
        with report_log.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(msg, separators=(",", ":")) + "\n")
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "next": None,
                "items": [{
                    "ref": {"service": "youtube", "item": "video", "key": "PubLeakVid1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PubLeakVid1",
                                "scope": "public", "playable": True,
                                "identifiers": ["youtube/video:PubLeakVid1"]},
                    "fields": {
                        "title": "Public Checked Title",
                        "released": "2021",
                        "duration_ms": 180000,
                        "identifiers": ["isrc:GBARL9300135"],
                    }
                }]
            }})
        elif m == "media.resolve":
            item_key = msg.get("params", {}).get("item", "")
            if item_key == "AcctPinVid1":
                meta = {
                    "title": "Account Pin Allowed Title",
                    "artist": "Account Pin Allowed Artist",
                    "album": "Account Pin Allowed Album",
                    "duration_ms": 234000,
                    "like_status": "like",
                    "isrc": "USRC17607839",
                }
            else:
                meta = {
                    "title": "Account Leak Secret Title",
                    "artist": "Account Leak Secret Artist",
                    "album": "Account Leak Secret Album",
                    "duration_ms": 222000,
                    "like_status": "like",
                    "isrc": "USRC17607839",
                }
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {"opaque": item_key}},
                "metadata": meta,
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY")
            .arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
                 QString::fromUtf8(QJsonDocument(QJsonArray{reportLogPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1))
            .toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        for (const QString &manifestId : {extId, otherExtId}) {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, manifestId}, {u"name"_s, manifestId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{manifestId}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s, u"playback.report"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(manifestId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *tracker = app.findChild<ListenTracker *>();
        auto *playEvents = app.findChild<PlayEventRecorder *>();
        QVERIFY(tracker && playEvents);

        // Keep scrobble uploads strictly offline while staging owed listen reports in ScrobbleDeliveryStore.
        app.setScrobbleOffline(true);
        ScrobbleDestinationSet scrobbleDests = ScrobbleDestinationConfig::defaults();
        QVERIFY(scrobbleDests.setEnabled(ScrobbleDestinationConfig::lastFmId(), true));
        QVERIFY(scrobbleDests.setEnabled(ScrobbleDestinationConfig::listenBrainzId(), true));
        app.setScrobbleDestinations(scrobbleDests);

        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        ExtensionConnectionRef conn;
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                const bool catReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
                if (!catReady) return false;
                for (const auto &c : st.connections) {
                    if (c.connected && !c.retired) { conn = c.ref; return true; }
                }
            }
            return false;
        }));
        QVERIFY(!conn.id.isEmpty());

        // Populate checked public provenance for PubLeakVid1 so public playback admission writes
        // a scope=public listing, recording, and catalogue-metadata/1 evidence from checked fields.
        {
            QObject owner;
            Replies browse;
            host.requestCatalogue(owner, extId, conn, Browse{u"library"_s, {}}, browse.receive());
            QVERIFY2(browse.ready() && browse.page(), qPrintable(browse.error()));
        }

        const auto flushQueue = [&]() {
            bool done = false;
            bool ok = false;
            app.queueSession()->flushCoreQueue([&](bool saved) { ok = saved; done = true; });
            QVERIFY(QTest::qWaitFor([&] { return done; }));
            QVERIFY(ok);
        };
        struct ExportInspection {
            QString fullText;
            QString catalogueMetadataText;
            int catalogueMetadataCount = 0;
        };
        const auto inspectPortableFile = [](const QString &filePath) -> ExportInspection {
            ExportInspection info;
            std::ifstream in(QFile::encodeName(filePath).constData(), std::ios::binary);
            if (!in) return info;
            md::FrameReader reader(in);
            while (auto frame = reader.nextFrame()) {
                md::ByteView remaining(*frame);
                while (!remaining.empty()) {
                    const std::size_t len = md::recordSize(remaining);
                    const md::ByteView slice = remaining.subspan(0, len);
                    const QString dumped = QString::fromStdString(md::dumpTwinRecord(slice));
                    info.fullText += dumped;
                    try {
                        const auto decoded = md::decodeRecord(slice);
                        if (const auto *outer = md::get<md::Value::Map>(&decoded); outer && outer->size() == 1) {
                            const auto &body = outer->front().second;
                            if (md::asText(outer->front().first) == "evidence"
                                && md::textMember(body, "kind") == "catalogue-metadata/1") {
                                ++info.catalogueMetadataCount;
                                info.catalogueMetadataText += dumped;
                            }
                        }
                    } catch (const md::CodecError &) {
                    }
                    remaining = remaining.subspan(len);
                }
            }
            return info;
        };
        const auto exportPortable = [&](md::Carrier carrier, const QString &selection, bool sharing,
                                        const QString &fileName, bool includePersonal = false) -> ExportInspection {
            const QString outFile = stateRoot.filePath(fileName);
            std::optional<QJsonObject> reply;
            app.exportPortable(&app, domain::ExportPortable{
                carrier, QFile::encodeName(outFile).constData(), selection.toStdString(), {}, sharing, {}, includePersonal},
                [&](QJsonObject r) { reply = std::move(r); });
            if (!QTest::qWaitFor([&] { return reply.has_value(); })) return {};
            if (!reply->value(u"error"_s).toString().isEmpty()) return {};
            return inspectPortableFile(outFile);
        };

        const QString pubSecretTitle = u"Account Leak Secret Title"_s;
        const QString pubSecretDuration = u"222000"_s;
        const QString pubCheckedTitle = u"Public Checked Title"_s;
        const QString pubCheckedDuration = u"180000"_s;
        const QString otherConnId = u"connection_other_account"_s;
        const QString otherExtConnId = u"connection_other_ext"_s;
        const qint64 startedAt = 1765000000;

        // 1. Public row played through authenticated account.
        Track pubRow;
        pubRow.path = MediaRef{extId, u"PubLeakVid1"_s}.toUri();
        pubRow.artistName = u"Public Artist"_s;
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"PubLeakVid1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({pubRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == pubSecretTitle;
        }));

        // Wait for public playback admission (enrichExtensionTrackObservation) to commit the public
        // listing + recording + catalogue-metadata/1 evidence, then re-bind the live row to it.
        QString pubListingId;
        QString pubRecordingId;
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto lst = core->observationIdentity(ObservationIdentity::publicCoordinate(
                {u"youtube-music"_s, u"video"_s, u"PubLeakVid1"_s}, md::RecordKind::Listing));
            const auto rec = core->observationIdentity(ObservationIdentity::publicCoordinate(
                {u"youtube"_s, u"video"_s, u"PubLeakVid1"_s}, md::RecordKind::Recording));
            if (!lst || !*lst || !rec || !*rec) return false;
            pubListingId = QString::fromStdString(**lst);
            pubRecordingId = QString::fromStdString(**rec);
            return !pubListingId.isEmpty() && !pubRecordingId.isEmpty();
        }));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto heldLst = core->find(pubListingId.toStdString());
            QVERIFY(heldLst && *heldLst);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(md::decodeRecord((*heldLst)->body), "scope"))),
                     u"public"_s);
        }
        // Re-trigger enrichment lookup so PlayerCore patches the committed public listing/recording IDs onto the queue row.
        emit player.extensionTrackMetadataBackfilled(player.currentTrack());
        QVERIFY(QTest::qWaitFor([&] {
            return player.queue().at(0).extensionListingId == pubListingId
                && player.queue().at(0).localCatalogue.has_value()
                && player.queue().at(0).localCatalogue->recording == pubRecordingId;
        }));

        // On-screen playing row shows the masked display fields with explicit supplier provenance.
        const Track playingPub = player.currentTrack();
        QCOMPARE(playingPub.extensionListingId, pubListingId);
        QCOMPARE(playingPub.title, pubSecretTitle);
        QCOMPARE(playingPub.durationMs, qint64{222000});
        QCOMPARE(playingPub.extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
        QCOMPARE(playingPub.extensionAccountDisplayExtension, extId);
        QCOMPARE(playingPub.extensionAccountDisplayAccount, conn.id);

        // Live-queue fallback path of ExtensionLibrary::executeRead (before saveQueueState writes Core currentQueue):
        // same extension + same account with intact mask keeps private display; another account receives
        // only Core's held public catalogue-metadata/1 values, never the account-supplied display.
        {
            ExtensionLibrary::ReadRequest libReq;
            libReq.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;

            const auto sameRes = ExtensionLibrary::executeRead(
                *corePath, extId, conn.id, libReq, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(sameRes.has_value());
            QCOMPARE(sameRes->items.size(), 1);
            QCOMPARE(sameRes->items.at(0).toObject().value(u"title"_s).toString(), pubSecretTitle);
            QCOMPARE(sameRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(), qint64{222000});

            const auto otherAcctRes = ExtensionLibrary::executeRead(
                *corePath, extId, otherConnId, libReq, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(otherAcctRes.has_value());
            QCOMPARE(otherAcctRes->items.size(), 1);
            QVERIFY(otherAcctRes->items.at(0).toObject().value(u"title"_s).toString() != pubSecretTitle);
            QVERIFY(otherAcctRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1) != qint64{222000});
            QCOMPARE(otherAcctRes->items.at(0).toObject().value(u"title"_s).toString(), pubCheckedTitle);
            QCOMPARE(otherAcctRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1), qint64{180000});
        }

        // Trigger a real native listen + play event on the playing public row.
        emit tracker->listenReached(playingPub, startedAt);
        QVERIFY(QTest::qWaitFor([&] {
            const auto history = domain::HistoryStore::open(*historyPath);
            if (!history) return false;
            const auto count = history->nativeListenCount();
            return count && *count >= 1;
        }));
        playEvents->flushSessionEnd();
        QVERIFY(QTest::qWaitFor([&] {
            const auto history = domain::HistoryStore::open(*historyPath);
            if (!history) return false;
            const auto rows = history->recentRuntimeRecords("play-event/1", 10);
            return rows && !rows->empty();
        }));

        // Private history sinks (Core Listen display + native snapshot + play-event/1) MUST keep masked fields.
        QString listenerId;
        {
            const auto history = domain::HistoryStore::open(*historyPath);
            QVERIFY(history);
            const auto inst = history->installation();
            QVERIFY(inst);
            listenerId = QString::fromStdString(inst->listener);
            const auto listens = history->recentNativeListens(10);
            QVERIFY(listens && listens->size() == 1);
            const auto &row = listens->front();
            const auto body = md::decodeRecord(row.listen.body);
            const auto *display = md::member(body, "display");
            QVERIFY(display);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*display, "title"))), pubSecretTitle);
            const auto *dur = md::get<std::uint64_t>(md::member(*display, "duration_ms"));
            QVERIFY(dur && *dur == 222000);
            const QString snapText = QString::fromUtf8(row.snapshot);
            QVERIFY2(snapText.contains(pubSecretTitle), qPrintable(snapText));
            QVERIFY2(snapText.contains(pubSecretDuration), qPrintable(snapText));

            const auto playEvs = history->recentRuntimeRecords("play-event/1", 10);
            QVERIFY(playEvs && !playEvs->empty());
            const QString peText = QString::fromUtf8(playEvs->front().body);
            QVERIFY2(peText.contains(pubSecretTitle), qPrintable(peText));
            QVERIFY2(peText.contains(pubSecretDuration), qPrintable(peText));
            const QJsonObject peObj = QJsonDocument::fromJson(playEvs->front().body).object();
            QCOMPARE(peObj.value(u"duration_ms"_s).toInteger(-1), qint64{222000});
            QVERIFY(!peObj.value(u"completion"_s).isNull());
        }

        // Legacy ListenHistoryStore trackSnapshot (Private) MUST keep masked fields.
        {
            const QString legacySnap = QString::fromUtf8(
                QJsonDocument(ListenHistoryStore::trackSnapshot(playingPub)).toJson(QJsonDocument::Compact));
            QVERIFY2(legacySnap.contains(pubSecretTitle), qPrintable(legacySnap));
            QVERIFY2(legacySnap.contains(pubSecretDuration), qPrintable(legacySnap));
        }

        // Private scrobble sinks MUST keep masked fields; extension playback.report outbox carries none.
        {
            const ScrobbleDeliveryStore delivery({stores.scrobbleDelivery(), QString::fromStdString(gen.text())});
            QVERIFY(delivery.isOpen());
            for (const QString &destId : {ScrobbleDestinationConfig::lastFmId(), ScrobbleDestinationConfig::listenBrainzId()}) {
                QList<ScrobbleDeliveryStore::Listen> staged;
                QVERIFY(QTest::qWaitFor([&] {
                    staged = delivery.unsent(destId, 10);
                    return staged.size() == 1;
                }));
                QCOMPARE(staged.front().track.title, pubSecretTitle);
                QCOMPARE(staged.front().track.durationMs, qint64{222000});
            }
            sqlite3 *sdb = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(stores.scrobbleDelivery().path()).constData(), &sdb, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            auto closeSdb = qScopeGuard([&] { if (sdb) sqlite3_close(sdb); });
            sqlite3_stmt *stmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(sdb, "SELECT CAST(track AS TEXT) FROM scrobble_delivery", -1, &stmt, nullptr), SQLITE_OK);
            auto finStmt = qScopeGuard([&] { if (stmt) sqlite3_finalize(stmt); });
            int rowCount = 0;
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                ++rowCount;
                const QString blob = QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
                QVERIFY2(blob.contains(pubSecretTitle), qPrintable(blob));
                QVERIFY2(blob.contains(pubSecretDuration), qPrintable(blob));
            }
            QCOMPARE(rowCount, 2);

            // LastFmApi (Private) keeps masked title and duration.
            QVERIFY(LastFmApi::hasMinimumMetadata(playingPub));
            const auto lfm = LastFmApi::scrobbleFromTrack(playingPub, startedAt);
            QCOMPARE(lfm.track, pubSecretTitle);
            QCOMPARE(lfm.durationSecs, 222);

            // ListenBrainzScrobbler (Private) submits playing_now carrying masked title and duration over loopback.
            QTcpServer lbServer;
            QVERIFY(lbServer.listen(QHostAddress::LocalHost, 0));
            QVector<QByteArray> lbBodies;
            QObject::connect(&lbServer, &QTcpServer::newConnection, &lbServer, [&] {
                while (QTcpSocket *sock = lbServer.nextPendingConnection()) {
                    auto buf = std::make_shared<QByteArray>();
                    QObject::connect(sock, &QTcpSocket::readyRead, sock, [sock, buf, &lbBodies] {
                        buf->append(sock->readAll());
                        const int sep = buf->indexOf("\r\n\r\n");
                        if (sep < 0) return;
                        const QByteArray hdr = buf->left(sep).toLower();
                        int cl = 0;
                        if (const int p = hdr.indexOf("content-length:"); p >= 0) {
                            const int e = hdr.indexOf("\r\n", p);
                            cl = hdr.mid(p + 15, e < 0 ? -1 : e - p - 15).trimmed().toInt();
                        }
                        if (buf->size() < sep + 4 + cl) return;
                        lbBodies.append(buf->mid(sep + 4, cl));
                        sock->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 15\r\nConnection: close\r\n\r\n{\"status\":\"ok\"}");
                        sock->disconnectFromHost();
                    });
                }
            });
            ListenBrainzScrobbler lb;
            lb.configure(u"lb-test"_s, u"LB"_s,
                         QStringLiteral("http://127.0.0.1:%1").arg(lbServer.serverPort()),
                         true, true, u"tok"_s, StoreFile{}, {});
            lb.trackStarted(playingPub);
            QVERIFY(QTest::qWaitFor([&] { return lbBodies.size() == 1; }));
            const QString lbPayload = QString::fromUtf8(lbBodies.front());
            QVERIFY2(lbPayload.contains(pubSecretTitle), qPrintable(lbPayload));
            QVERIFY2(lbPayload.contains(pubSecretDuration), qPrintable(lbPayload));

            // Extension outbox (`playback.report`) payloads must exist and contain none of the account-only fields.
            QVERIFY(QTest::qWaitFor([&] { return !readFile(reportLogPath).isEmpty(); }));
            const QString reportsText = QString::fromUtf8(readFile(reportLogPath));
            QVERIFY2(!reportsText.contains(pubSecretTitle), qPrintable(reportsText));
            QVERIFY2(!reportsText.contains(pubSecretDuration), qPrintable(reportsText));

            const QString outboxPath = stateRoot.filePath(u"state/extensions.sqlite"_s);
            sqlite3 *odb = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(outboxPath).constData(), &odb, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            auto closeOdb = qScopeGuard([&] { if (odb) sqlite3_close(odb); });
            sqlite3_stmt *ostmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(odb, "SELECT CAST(payload AS TEXT) FROM events", -1, &ostmt, nullptr), SQLITE_OK);
            auto finOstmt = qScopeGuard([&] { if (ostmt) sqlite3_finalize(ostmt); });
            int outboxEvents = 0;
            while (sqlite3_step(ostmt) == SQLITE_ROW) {
                ++outboxEvents;
                const QString evPayload = QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(ostmt, 0)));
                QVERIFY2(!evPayload.contains(pubSecretTitle), qPrintable(evPayload));
                QVERIFY2(!evPayload.contains(pubSecretDuration), qPrintable(evPayload));
            }
            QVERIFY(outboxEvents >= 1);
        }

        // Queue snapshot persistence (Private): Core currentQueue, savedQueues, and JSON snapshots MUST keep masked fields.
        app.queueSession()->saveQueueState();
        app.queueSession()->saveCurrentQueueAs(u"Pub Queue Snapshot"_s);
        flushQueue();
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto curQ = core->currentQueue();
            QVERIFY(curQ && *curQ && (*curQ)->occurrences.size() == 1);
            const auto *curDisp = md::member((*curQ)->occurrences.front().body, "display");
            QVERIFY(curDisp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*curDisp, "title"))), pubSecretTitle);
            const auto *curDur = md::get<std::uint64_t>(md::member(*curDisp, "duration_ms"));
            QVERIFY(curDur && *curDur == 222000);

            const auto savedQs = core->savedQueues();
            QVERIFY(savedQs && !savedQs->empty());
            bool foundPubSnap = false;
            for (const auto &doc : *savedQs) {
                if (doc.metadata.name == "Pub Queue Snapshot") {
                    foundPubSnap = true;
                    QCOMPARE(doc.occurrences.size(), std::size_t{1});
                    const auto *disp = md::member(doc.occurrences.front().body, "display");
                    QVERIFY(disp);
                    QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), pubSecretTitle);
                    const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
                    QVERIFY(dur && *dur == 222000);
                }
            }
            QVERIFY(foundPubSnap);

            for (const bool coreMode : {true, false}) {
                const QJsonObject snapObj = QueueSession::snapshotTrackToJson(playingPub, coreMode);
                const QString snapJson = QString::fromUtf8(QJsonDocument(snapObj).toJson(QJsonDocument::Compact));
                QVERIFY2(snapJson.contains(pubSecretTitle), qPrintable(snapJson));
                QVERIFY2(snapJson.contains(pubSecretDuration), qPrintable(snapJson));
                const Track restored = QueueSession::snapshotTrackFromJson(snapObj);
                QCOMPARE(restored.extensionAccountDisplayMask, playingPub.extensionAccountDisplayMask);
                QCOMPARE(restored.extensionAccountDisplayExtension, extId);
                QCOMPARE(restored.extensionAccountDisplayAccount, conn.id);
            }
        }

        // Core-backed path of ExtensionLibrary::executeRead (after saveQueueState):
        // same extension + same account with intact mask keeps private display; another account receives
        // only Core's held public catalogue-metadata/1 values, never the account-supplied display.
        {
            ExtensionLibrary::ReadRequest libReq;
            libReq.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;

            const auto sameRes = ExtensionLibrary::executeRead(
                *corePath, extId, conn.id, libReq, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(sameRes.has_value());
            QCOMPARE(sameRes->items.size(), 1);
            QCOMPARE(sameRes->items.at(0).toObject().value(u"title"_s).toString(), pubSecretTitle);
            QCOMPARE(sameRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(), qint64{222000});

            const auto otherAcctRes = ExtensionLibrary::executeRead(
                *corePath, extId, otherConnId, libReq, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(otherAcctRes.has_value());
            QCOMPARE(otherAcctRes->items.size(), 1);
            QVERIFY(otherAcctRes->items.at(0).toObject().value(u"title"_s).toString() != pubSecretTitle);
            QVERIFY(otherAcctRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1) != qint64{222000});
            QCOMPARE(otherAcctRes->items.at(0).toObject().value(u"title"_s).toString(), pubCheckedTitle);
            QCOMPARE(otherAcctRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1), qint64{180000});
        }

        // Extension radio seed payloads (`radio.start`): same supplier with intact mask keeps private
        // display; different account, different extension, or stripped/missing supplier takes the
        // Shared helper and returns only held public metadata.
        {
            const ExtensionRadioSeed sameSeed = host.radioSeedFromTrack(extId, playingPub, conn.id);
            QCOMPARE(sameSeed.title, pubSecretTitle);
            QCOMPARE(sameSeed.durationMs, qint64{222000});

            const ExtensionRadioSeed otherAcctSeed = host.radioSeedFromTrack(extId, playingPub, otherConnId);
            QVERIFY(otherAcctSeed.title != pubSecretTitle && otherAcctSeed.durationMs != qint64{222000});
            QCOMPARE(otherAcctSeed.title, pubCheckedTitle);
            QCOMPARE(otherAcctSeed.durationMs, qint64{180000});

            const ExtensionRadioSeed otherExtSeed = host.radioSeedFromTrack(otherExtId, playingPub, otherExtConnId);
            QVERIFY(otherExtSeed.title != pubSecretTitle && otherExtSeed.durationMs != qint64{222000});
            QCOMPARE(otherExtSeed.title, pubCheckedTitle);
            QCOMPARE(otherExtSeed.durationMs, qint64{180000});

            Track strippedPub = playingPub;
            strippedPub.extensionAccountDisplayMask = Track::AccountDisplayNone;
            strippedPub.extensionAccountDisplayExtension.clear();
            strippedPub.extensionAccountDisplayAccount.clear();
            const ExtensionRadioSeed strippedOtherSeed = host.radioSeedFromTrack(otherExtId, strippedPub, otherExtConnId);
            QVERIFY(strippedOtherSeed.title != pubSecretTitle && strippedOtherSeed.durationMs != qint64{222000});
            QCOMPARE(strippedOtherSeed.title, pubCheckedTitle);
            QCOMPARE(strippedOtherSeed.durationMs, qint64{180000});
            const ExtensionRadioSeed strippedSameSeed = host.radioSeedFromTrack(extId, strippedPub, conn.id);
            QVERIFY(strippedSameSeed.title != pubSecretTitle && strippedSameSeed.durationMs != qint64{222000});
            QCOMPARE(strippedSameSeed.title, pubCheckedTitle);
            QCOMPARE(strippedSameSeed.durationMs, qint64{180000});
        }

        // Backlog capture + restore with held public metadata: private backlog keeps the user's
        // display, while radio seeds after restore take the fail-closed Shared path and return
        // only held public metadata.
        {
            player.resetQueue({playingPub, pubRow});
            auto *qs = app.queueSession();
            const auto capture = qs->captureCurrentQueueSnapshot(u"radio"_s);
            QCOMPARE(capture.value(u"tracks"_s).toArray().size(), 2);
            qs->pushQueueSnapshotToBacklog(capture);
            flushQueue();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto docs = core->savedQueues();
            QVERIFY(docs);
            bool checkedBacklog = false;
            for (const auto &doc : *docs) {
                if (doc.occurrences.size() != 2) continue;
                const auto *disp = md::member(doc.occurrences.front().body, "display");
                QVERIFY(disp);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), pubSecretTitle);
                const QString docId = QString::fromStdString(doc.id);
                qs->restoreSnapshot(QJsonObject{{u"id"_s, docId}}, docId, 1);
                QCOMPARE(player.queue().size(), 2);
                const Track restored = player.queue().first();
                QCOMPARE(restored.title, pubSecretTitle);
                const auto seedOther = host.radioSeedFromTrack(otherExtId, restored, otherExtConnId);
                QVERIFY(seedOther.title != pubSecretTitle && seedOther.durationMs != qint64{222000});
                QCOMPARE(seedOther.title, pubCheckedTitle);
                QCOMPARE(seedOther.durationMs, qint64{180000});
                const auto seedSame = host.radioSeedFromTrack(extId, restored, conn.id);
                QVERIFY(seedSame.title != pubSecretTitle && seedSame.durationMs != qint64{222000});
                QCOMPARE(seedSame.title, pubCheckedTitle);
                QCOMPARE(seedSame.durationMs, qint64{180000});
                checkedBacklog = true;
                break;
            }
            QVERIFY(checkedBacklog);
            player.resetQueue({playingPub});
            app.queueSession()->saveQueueState();
            flushQueue();
        }

        // Playlist mirror / fork (Private), TrackClipboard (Private), and local RadioSession state (Private)
        // MUST keep masked fields; public caches and public sibling merges (Shared) MUST drop them.
        QVERIFY(app.queueSession()->forkQueueAsNewPlaylist(u"Pub Forked Playlist"_s, player.queue()));
        flushQueue();
        QString pubPlaylistId;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto pls = core->playlists();
            QVERIFY(pls);
            for (const auto &pl : *pls) {
                if (md::textMember(pl.header, "name") == "Pub Forked Playlist")
                    pubPlaylistId = QString::fromStdString(std::string(md::textMember(pl.header, "playlist")));
            }
            QVERIFY(!pubPlaylistId.isEmpty());
            const auto occs = core->playlistOccurrences(pubPlaylistId.toStdString());
            QVERIFY(occs && occs->size() == 1);
            const auto *disp = md::member(occs->front().body, "display");
            QVERIFY(disp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), pubSecretTitle);
            const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
            QVERIFY(dur && *dur == 222000);

            // TrackClipboard (Private) keeps masked fields and preserves supplier provenance.
            TrackClipboard::instance().setTracks({playingPub}, false);
            QCOMPARE(TrackClipboard::instance().tracks().size(), 1);
            QCOMPARE(TrackClipboard::instance().tracks().first().title, pubSecretTitle);
            QCOMPARE(TrackClipboard::instance().tracks().first().durationMs, qint64{222000});
            QCOMPARE(TrackClipboard::instance().tracks().first().extensionAccountDisplayMask,
                     playingPub.extensionAccountDisplayMask);
            QCOMPARE(TrackClipboard::instance().tracks().first().extensionAccountDisplayExtension, extId);
            QCOMPARE(TrackClipboard::instance().tracks().first().extensionAccountDisplayAccount, conn.id);
            TrackClipboard::instance().clear();

            // Reload forked playlist via LibraryReader with held public metadata: private reload
            // keeps account display, while Shared boundaries return only held public metadata even
            // though supplier provenance was lost.
            {
                const StoreFile libFile = StoreFixtureFile::at(stateRoot.filePath(u"reload-library.sqlite"_s));
                Database db(u"reload-library"_s);
                QVERIFY(db.open(libFile.path()));
                LibraryReader reader({libFile, {}, {}, {}},
                    std::make_shared<const domain::CorePath>(*corePath), nullptr);
                const auto closeReader = qScopeGuard([&] {
                    bool stopped = false;
                    QObject ctx;
                    QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
                    reader.stop();
                    (void)QTest::qWaitFor([&] { return stopped; }, 5000);
                });
                reader.setServiceRouting(host.serviceRouting());
                QObject reqCtx;
                std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapRes;
                reader.corePlaylists(&reqCtx, 1, pubPlaylistId, true,
                    [&](auto res) { snapRes = std::move(res); });
                QVERIFY(QTest::qWaitFor([&] { return snapRes.has_value(); }));
                QVERIFY(snapRes->ok() && snapRes->value);
                QCOMPARE(snapRes->value->tracks.size(), 1);
                const Track reloaded = *snapRes->value->tracks.cbegin();
                QCOMPARE(reloaded.title, pubSecretTitle);
                QCOMPARE(reloaded.durationMs, qint64{222000});

                ExtensionLibrary::ReadRequest req;
                req.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;
                const auto reply = ExtensionLibrary::executeRead(
                    *corePath, extId, otherConnId, req, ExtensionLibrary::ReadPosition{}, false,
                    {reloaded}, [] { return false; }, host.serviceRouting());
                QVERIFY(reply && reply->items.size() == 1);
                const auto visible = reply->items.at(0).toObject();
                QVERIFY(visible.value(u"title"_s).toString() != pubSecretTitle);
                QVERIFY(visible.value(u"duration_ms"_s).toInteger(-1) != qint64{222000});
                QCOMPARE(visible.value(u"title"_s).toString(), pubCheckedTitle);
                QCOMPARE(visible.value(u"duration_ms"_s).toInteger(-1), qint64{180000});

                const auto seedOther = host.radioSeedFromTrack(otherExtId, reloaded, otherExtConnId);
                QVERIFY(seedOther.title != pubSecretTitle && seedOther.durationMs != qint64{222000});
                QCOMPARE(seedOther.title, pubCheckedTitle);
                QCOMPARE(seedOther.durationMs, qint64{180000});
                const auto seedSame = host.radioSeedFromTrack(extId, reloaded, conn.id);
                QVERIFY(seedSame.title != pubSecretTitle && seedSame.durationMs != qint64{222000});
                QCOMPARE(seedSame.title, pubCheckedTitle);
                QCOMPARE(seedSame.durationMs, qint64{180000});
            }

            // Local RadioSession constraint state (Private) keeps masked title in songKey.
            RadioSession radio({}, {}, {}, 50, startedAt);
            radio.notePlayed(playingPub);
            const QString radioState = QString::fromUtf8(
                QJsonDocument(radio.constraintState()).toJson(QJsonDocument::Compact));
            QVERIFY2(radioState.contains(u"account leak secret"_s, Qt::CaseInsensitive), qPrintable(radioState));

            // Shared public cache takes values only through the Shared helper: never records
            // account-supplied fields (even when mask+supplier are stripped), and records held
            // public catalogue metadata instead.
            Track strippedForCache = playingPub;
            strippedForCache.extensionAccountDisplayMask = Track::AccountDisplayNone;
            strippedForCache.extensionAccountDisplayExtension.clear();
            strippedForCache.extensionAccountDisplayAccount.clear();
            app.rememberExtensionTrackMetadata(playingPub);
            app.rememberExtensionTrackMetadata(strippedForCache);
            const QString cacheFile = QDir(stores.profile().cache).filePath(u"extension-metadata-v1.json"_s);
            const QString cacheText = QString::fromUtf8(readFile(cacheFile));
            QVERIFY2(!cacheText.contains(pubSecretTitle), qPrintable(cacheText));
            QVERIFY2(!cacheText.contains(pubSecretDuration), qPrintable(cacheText));
            QVERIFY2(cacheText.contains(pubCheckedTitle), qPrintable(cacheText));
            QVERIFY2(cacheText.contains(pubCheckedDuration), qPrintable(cacheText));

            Track pubSibling;
            pubSibling.path = playingPub.path;
            pubSibling.extensionListingId = pubListingId;
            pubSibling.extensionListing = playingPub.extensionListing;
            QVector<Track> siblings{pubSibling};
            app.hydrateExtensionTracks(siblings);
            QVERIFY2(siblings.first().title != pubSecretTitle, qPrintable(siblings.first().title));
            QVERIFY(siblings.first().durationMs != qint64{222000});
            QCOMPARE(siblings.first().title, pubCheckedTitle);
            QCOMPARE(siblings.first().durationMs, qint64{180000});

            // Shared public sibling merge in PlayerCore resolves through the Shared helper:
            // never copies account-supplied fields, and supplies held public metadata instead.
            player.appendTracks({pubSibling});
            QCOMPARE(player.queue().size(), 2);
            player.mergeExtensionTrackMetadata({strippedForCache});
            QVERIFY2(player.queue().at(1).title != pubSecretTitle, qPrintable(player.queue().at(1).title));
            QVERIFY(player.queue().at(1).durationMs != qint64{222000});
            QCOMPARE(player.queue().at(1).title, pubCheckedTitle);
            QCOMPARE(player.queue().at(1).durationMs, qint64{180000});

            // Public catalogue-metadata/1 evidence stored in Core never carries masked fields.
            sqlite3 *cdb = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(corePath->filePath()).constData(),
                                     &cdb, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            auto closeCdb = qScopeGuard([&] { if (cdb) sqlite3_close(cdb); });
            sqlite3_stmt *cstmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(
                         cdb,
                         "SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid WHERE e.kind='catalogue-metadata/1'",
                         -1, &cstmt, nullptr), SQLITE_OK);
            auto finCstmt = qScopeGuard([&] { if (cstmt) sqlite3_finalize(cstmt); });
            int coreCatCount = 0;
            while (sqlite3_step(cstmt) == SQLITE_ROW) {
                ++coreCatCount;
                const auto *blob = static_cast<const std::uint8_t *>(sqlite3_column_blob(cstmt, 0));
                const auto bytes = static_cast<std::size_t>(sqlite3_column_bytes(cstmt, 0));
                const QString dumped = QString::fromStdString(md::dumpTwinRecord(md::ByteView(blob, bytes)));
                QVERIFY2(!dumped.contains(pubSecretTitle), qPrintable(dumped));
                QVERIFY2(!dumped.contains(pubSecretDuration), qPrintable(dumped));
            }
            QVERIFY(coreCatCount >= 1);
        }

        // Exports: private exports (and sharing exports that explicitly include personal records)
        // carry the user's history/playlist display fields, while catalogue-metadata/1 public
        // evidence in EVERY export never carries masked fields.
        {
            const auto mhmPrivate = exportPortable(md::Carrier::Mhm, listenerId, false, u"pub-history-private.mhm"_s);
            const auto mhmSharing = exportPortable(md::Carrier::Mhm, listenerId, true, u"pub-history-sharing.mhm"_s, false);
            const auto mhmSharingPersonal = exportPortable(md::Carrier::Mhm, listenerId, true, u"pub-history-sharing-personal.mhm"_s, true);
            const auto mztPrivate = exportPortable(md::Carrier::Mzt, pubPlaylistId, false, u"pub-playlist-private.mzt"_s);
            const auto mztSharing = exportPortable(md::Carrier::Mzt, pubPlaylistId, true, u"pub-playlist-sharing.mzt"_s);
            const auto mlbPrivate = exportPortable(md::Carrier::Mlb, {}, false, u"pub-bundle-private.mlb"_s);
            const auto mlbSharing = exportPortable(md::Carrier::Mlb, {}, true, u"pub-bundle-sharing.mlb"_s);

            for (const auto &[label, priv] : {
                     std::pair{u"mhmPrivate"_s, &mhmPrivate},
                     std::pair{u"mhmSharingPersonal"_s, &mhmSharingPersonal},
                     std::pair{u"mztPrivate"_s, &mztPrivate},
                     std::pair{u"mlbPrivate"_s, &mlbPrivate},
                 }) {
                QVERIFY2(!priv->fullText.isEmpty(), qPrintable(label));
                QVERIFY2(priv->fullText.contains(pubSecretTitle), qPrintable(label + u": "_s + priv->fullText));
                QVERIFY2(priv->fullText.contains(pubSecretDuration), qPrintable(label + u": "_s + priv->fullText));
            }
            // Sharing exports without personal records (mhmSharing, mztSharing, mlbSharing)
            // never contain account-supplied display values; Occurrence.display in mztSharing
            // and mlbSharing carries only Core's held public catalogue metadata.
            QVERIFY(!mhmSharing.fullText.isEmpty());
            QVERIFY2(!mhmSharing.fullText.contains(pubSecretTitle), qPrintable(mhmSharing.fullText));
            QVERIFY2(!mhmSharing.fullText.contains(pubSecretDuration), qPrintable(mhmSharing.fullText));
            for (const auto &[label, sharedExp] : {
                     std::pair{u"mztSharing"_s, &mztSharing},
                     std::pair{u"mlbSharing"_s, &mlbSharing},
                 }) {
                QVERIFY2(!sharedExp->fullText.isEmpty(), qPrintable(label));
                QVERIFY2(!sharedExp->fullText.contains(pubSecretTitle), qPrintable(label + u": "_s + sharedExp->fullText));
                QVERIFY2(!sharedExp->fullText.contains(pubSecretDuration), qPrintable(label + u": "_s + sharedExp->fullText));
                QVERIFY2(sharedExp->fullText.contains(pubCheckedTitle), qPrintable(label + u": "_s + sharedExp->fullText));
                QVERIFY2(sharedExp->fullText.contains(pubCheckedDuration), qPrintable(label + u": "_s + sharedExp->fullText));
            }

            // Every export that carries catalogue-metadata/1 evidence must contain the public checked
            // title and never the masked fields; sharing exports that omit evidence still carry none.
            // Supplier identity keys never appear in any portable export.
            for (const auto &[label, exp, expectEvidence] : {
                     std::tuple{u"mhmPrivate"_s, &mhmPrivate, true},
                     std::tuple{u"mhmSharing"_s, &mhmSharing, false},
                     std::tuple{u"mhmSharingPersonal"_s, &mhmSharingPersonal, true},
                     std::tuple{u"mztPrivate"_s, &mztPrivate, true},
                     std::tuple{u"mztSharing"_s, &mztSharing, false},
                     std::tuple{u"mlbPrivate"_s, &mlbPrivate, true},
                     std::tuple{u"mlbSharing"_s, &mlbSharing, false},
                 }) {
                QVERIFY2(!exp->fullText.isEmpty(), qPrintable(label));
                for (const auto &forbidden : {u"account_display_extension"_s, u"account_display_account"_s,
                                              u"accountDisplayExtension"_s, u"accountDisplayAccount"_s}) {
                    QVERIFY2(!exp->fullText.contains(forbidden),
                             qPrintable(label + u" leaked "_s + forbidden));
                }
                if (expectEvidence) {
                    QVERIFY2(exp->catalogueMetadataCount >= 1, qPrintable(label + u": "_s + exp->fullText));
                    QVERIFY2(exp->catalogueMetadataText.contains(u"Public Checked Title"_s),
                             qPrintable(label + u": "_s + exp->catalogueMetadataText));
                }
                QVERIFY2(!exp->catalogueMetadataText.contains(pubSecretTitle),
                         qPrintable(label + u": "_s + exp->catalogueMetadataText));
                QVERIFY2(!exp->catalogueMetadataText.contains(pubSecretDuration),
                         qPrintable(label + u": "_s + exp->catalogueMetadataText));
            }
        }

        // 2. Sibling case: the exact same play with an account-pinned row allows account display fields
        //    in history, listen/scrobble reports, queue snapshots, playlist forks, and private exports.
        const QString acctAllowedTitle = u"Account Pin Allowed Title"_s;
        const QString acctAllowedDuration = u"234000"_s;

        Track acctRow;
        acctRow.path = MediaRef{extId, u"AcctPinVid1"_s}.toUri();
        acctRow.extensionConnectionId = conn.id;
        player.resetQueue({acctRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == acctAllowedTitle;
        }));

        const Track playingAcct = player.currentTrack();
        QCOMPARE(playingAcct.title, acctAllowedTitle);
        QCOMPARE(playingAcct.durationMs, qint64{234000});
        QVERIFY(!playingAcct.hasAccountDisplayMetadata());

        // Same-owner account row is a Private read for its owning extension+account, and
        // fails closed (empty/0) for any other extension or account.
        {
            const ExtensionRadioSeed acctSameSeed = host.radioSeedFromTrack(extId, playingAcct, conn.id);
            QCOMPARE(acctSameSeed.title, acctAllowedTitle);
            QCOMPARE(acctSameSeed.durationMs, qint64{234000});
            const ExtensionRadioSeed acctOtherAcctSeed = host.radioSeedFromTrack(extId, playingAcct, otherConnId);
            QVERIFY(acctOtherAcctSeed.title.isEmpty());
            QCOMPARE(acctOtherAcctSeed.durationMs, qint64{0});
            const ExtensionRadioSeed acctOtherExtSeed = host.radioSeedFromTrack(otherExtId, playingAcct, otherExtConnId);
            QVERIFY(acctOtherExtSeed.title.isEmpty());
            QCOMPARE(acctOtherExtSeed.durationMs, qint64{0});
        }

        emit tracker->listenReached(playingAcct, startedAt + 10);
        QVERIFY(QTest::qWaitFor([&] {
            const auto history = domain::HistoryStore::open(*historyPath);
            if (!history) return false;
            const auto count = history->nativeListenCount();
            return count && *count >= 2;
        }));
        {
            const auto history = domain::HistoryStore::open(*historyPath);
            QVERIFY(history);
            const auto listens = history->recentNativeListens(10);
            QVERIFY(listens && listens->size() == 2);
            bool foundAcctListen = false;
            bool foundPubListen = false;
            for (const auto &row : *listens) {
                const auto body = md::decodeRecord(row.listen.body);
                const auto *display = md::member(body, "display");
                QVERIFY(display);
                const QString title = QString::fromStdString(std::string(md::textMember(*display, "title")));
                if (title == acctAllowedTitle) {
                    foundAcctListen = true;
                    const auto *dur = md::get<std::uint64_t>(md::member(*display, "duration_ms"));
                    QVERIFY(dur && *dur == 234000);
                    const QString snapText = QString::fromUtf8(row.snapshot);
                    QVERIFY(snapText.contains(acctAllowedTitle));
                    QVERIFY(snapText.contains(acctAllowedDuration));
                } else if (title == pubSecretTitle) {
                    foundPubListen = true;
                }
            }
            QVERIFY(foundAcctListen && foundPubListen);

            const ScrobbleDeliveryStore delivery({stores.scrobbleDelivery(), QString::fromStdString(gen.text())});
            QVERIFY(delivery.isOpen());
            QList<ScrobbleDeliveryStore::Listen> staged;
            QVERIFY(QTest::qWaitFor([&] {
                staged = delivery.unsent(ScrobbleDestinationConfig::lastFmId(), 10);
                return staged.size() == 2;
            }));
            QCOMPARE(staged.at(1).track.title, acctAllowedTitle);
            QCOMPARE(staged.at(1).track.durationMs, qint64{234000});

            QVERIFY(LastFmApi::hasMinimumMetadata(playingAcct));
            const auto lfm = LastFmApi::scrobbleFromTrack(playingAcct, startedAt + 10);
            QCOMPARE(lfm.track, acctAllowedTitle);
            QCOMPARE(lfm.durationSecs, 234);
        }

        app.queueSession()->saveCurrentQueueAs(u"Acct Queue Snapshot"_s);
        QVERIFY(app.queueSession()->forkQueueAsNewPlaylist(u"Acct Forked Playlist"_s, player.queue()));
        flushQueue();
        QString acctPlaylistId;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto savedQs = core->savedQueues();
            QVERIFY(savedQs);
            bool foundAcctSnap = false;
            for (const auto &doc : *savedQs) {
                if (doc.metadata.name == "Acct Queue Snapshot") {
                    foundAcctSnap = true;
                    const auto *disp = md::member(doc.occurrences.front().body, "display");
                    QVERIFY(disp);
                    QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), acctAllowedTitle);
                    const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
                    QVERIFY(dur && *dur == 234000);
                }
            }
            QVERIFY(foundAcctSnap);

            const auto pls = core->playlists();
            QVERIFY(pls);
            for (const auto &pl : *pls) {
                if (md::textMember(pl.header, "name") == "Acct Forked Playlist")
                    acctPlaylistId = QString::fromStdString(std::string(md::textMember(pl.header, "playlist")));
            }
            QVERIFY(!acctPlaylistId.isEmpty());
            const auto occs = core->playlistOccurrences(acctPlaylistId.toStdString());
            QVERIFY(occs && occs->size() == 1);
            const auto *disp = md::member(occs->front().body, "display");
            QVERIFY(disp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), acctAllowedTitle);
            const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
            QVERIFY(dur && *dur == 234000);
        }

        {
            const auto mhmAcct = exportPortable(md::Carrier::Mhm, listenerId, false, u"acct-history-private.mhm"_s);
            const auto mztAcct = exportPortable(md::Carrier::Mzt, acctPlaylistId, false, u"acct-playlist-private.mzt"_s);
            QVERIFY(mhmAcct.fullText.contains(acctAllowedTitle) && mhmAcct.fullText.contains(acctAllowedDuration));
            QVERIFY(mztAcct.fullText.contains(acctAllowedTitle) && mztAcct.fullText.contains(acctAllowedDuration));
            QVERIFY(mhmAcct.catalogueMetadataCount >= 1);
            QVERIFY2(!mhmAcct.catalogueMetadataText.contains(pubSecretTitle), qPrintable(mhmAcct.catalogueMetadataText));
            QVERIFY2(!mhmAcct.catalogueMetadataText.contains(pubSecretDuration), qPrintable(mhmAcct.catalogueMetadataText));
            QVERIFY(!mztAcct.fullText.contains(pubSecretTitle) && !mztAcct.fullText.contains(pubSecretDuration));
        }

        // 3. Cross-extension handoff: when a different extension declaring the same service reads
        //    the saved public queue occurrence (or starts extension radio from it), account-supplied
        //    fields from extId/acct-A never appear; only Core's held public metadata is returned.
        {
            QVERIFY2(host.setEnabled(extId, false), qPrintable(host.lastError()));
            QVERIFY2(host.setEnabled(otherExtId, true, false, {}), qPrintable(host.lastError()));
            QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, otherExtId}}).value(u"ok"_s).toBool());
            ExtensionConnectionRef otherConn;
            QVERIFY(QTest::qWaitFor([&] {
                for (const auto &st : host.extensions()) {
                    if (st.id != otherExtId) continue;
                    for (const auto &c : st.connections) {
                        if (c.connected && !c.retired) { otherConn = c.ref; return true; }
                    }
                }
                return false;
            }));
            QVERIFY(!otherConn.id.isEmpty());

            Track pubForOther = playingPub;
            pubForOther.path = MediaRef{otherExtId, u"PubLeakVid1"_s}.toUri();
            player.resetQueue({pubForOther});
            app.queueSession()->saveQueueState();
            flushQueue();

            ExtensionLibrary::ReadRequest libReq;
            libReq.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;
            const auto otherExtRes = ExtensionLibrary::executeRead(
                *corePath, otherExtId, otherConn.id, libReq, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(otherExtRes.has_value());
            QCOMPARE(otherExtRes->items.size(), 1);
            QVERIFY(otherExtRes->items.at(0).toObject().value(u"title"_s).toString() != pubSecretTitle);
            QVERIFY(otherExtRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1) != qint64{222000});
            QCOMPARE(otherExtRes->items.at(0).toObject().value(u"title"_s).toString(), pubCheckedTitle);
            QCOMPARE(otherExtRes->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1), qint64{180000});

            const ExtensionRadioSeed otherSeed = host.radioSeedFromTrack(otherExtId, pubForOther, otherConn.id);
            QVERIFY(otherSeed.title != pubSecretTitle && otherSeed.durationMs != qint64{222000});
            QCOMPARE(otherSeed.title, pubCheckedTitle);
            QCOMPARE(otherSeed.durationMs, qint64{180000});
        }
    }

    // A public row starting with no title or duration, played through an authenticated account,
    // keeps its resolved title and duration in private scrobble staging and delivery to both
    // Last.fm and ListenBrainz.
    void publicRowWithoutTitlePlayedThroughAccountScrobblesTitleAndDuration()
    {
        namespace md = muzaiten::musicdata;
        namespace domain = muzaiten::domain;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"scrobreg.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString extId = u"org.muzaiten.scrobreg.ytm"_s;
        const QString helperPath = QDir(binDir).filePath(u"scrobreg_helper.py"_s);
        const QString resolvedTitle = u"Resolved Public Video Title"_s;
        constexpr qint64 resolvedDurationMs = 215000;
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = sys.argv[1]
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-A", "name": "Account A"}, "deadline_ms": 4000})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {
                **binding, "next": None,
                "items": [{
                    "ref": {"service": "youtube", "item": "video", "key": "PubScrobVid1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "fields": {"title": "PubScrobVid1"}
                }]
            }})
        elif m == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {"opaque": "PubScrobVid1"}},
                "metadata": {
                    "title": "Resolved Public Video Title",
                    "artist": "Account Overridden Artist",
                    "duration_ms": 215000,
                }
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY")
            .arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1))
            .toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{extId}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *tracker = app.findChild<ListenTracker *>();
        QVERIFY(tracker);

        // Keep AppCore's scrobble uploader offline so listens stage in ScrobbleDeliveryStore and are
        // delivered only to the local loopback Last.fm and ListenBrainz servers below.
        app.setScrobbleOffline(true);
        ScrobbleDestinationSet scrobbleDests = ScrobbleDestinationConfig::defaults();
        QVERIFY(scrobbleDests.setEnabled(ScrobbleDestinationConfig::lastFmId(), true));
        QVERIFY(scrobbleDests.setEnabled(ScrobbleDestinationConfig::listenBrainzId(), true));
        app.setScrobbleDestinations(scrobbleDests);

        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        ExtensionConnectionRef conn;
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                const bool catReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
                if (!catReady) return false;
                for (const auto &c : st.connections) {
                    if (c.connected && !c.retired) { conn = c.ref; return true; }
                }
            }
            return false;
        }));

        // Public row starting with no title and no duration, played through the authenticated account.
        Track pubRow;
        pubRow.path = MediaRef{extId, u"PubScrobVid1"_s}.toUri();
        pubRow.artistName = u"Public Video Artist"_s;
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"PubScrobVid1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({pubRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == resolvedTitle;
        }));
        const Track playing = player.currentTrack();
        QCOMPARE(playing.title, resolvedTitle);
        QCOMPARE(playing.durationMs, resolvedDurationMs);
        QCOMPARE(playing.extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});

        const qint64 startedAt = 1765100000;
        emit tracker->listenReached(playing, startedAt);
        const ScrobbleDeliveryPath deliveryPath{stores.scrobbleDelivery(), QString::fromStdString(gen.text())};
        {
            const ScrobbleDeliveryStore delivery(deliveryPath);
            QVERIFY(delivery.isOpen());
            for (const QString &destId : {ScrobbleDestinationConfig::lastFmId(), ScrobbleDestinationConfig::listenBrainzId()}) {
                QList<ScrobbleDeliveryStore::Listen> staged;
                QVERIFY(QTest::qWaitFor([&] {
                    staged = delivery.unsent(destId, 10);
                    return staged.size() == 1;
                }));
                QCOMPARE(staged.front().track.title, resolvedTitle);
                QCOMPARE(staged.front().track.durationMs, resolvedDurationMs);
            }
        }

        // Attach loopback HTTP servers and verify both Last.fm and ListenBrainz deliver the scrobble
        // carrying the resolved title and duration.
        auto startLoopbackServer = [](QTcpServer &server, QVector<QByteArray> &bodies,
                                      const QByteArray &contentType, const QByteArray &respBody) {
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, &bodies, contentType, respBody] {
                while (QTcpSocket *sock = server.nextPendingConnection()) {
                    auto buf = std::make_shared<QByteArray>();
                    QObject::connect(sock, &QTcpSocket::readyRead, sock, [sock, buf, &bodies, contentType, respBody] {
                        buf->append(sock->readAll());
                        const int sep = buf->indexOf("\r\n\r\n");
                        if (sep < 0) return;
                        const QByteArray headers = buf->left(sep).toLower();
                        int contentLen = 0;
                        const int clPos = headers.indexOf("content-length:");
                        if (clPos >= 0) {
                            const int lineEnd = headers.indexOf("\r\n", clPos);
                            contentLen = headers.mid(clPos + 15, lineEnd < 0 ? -1 : lineEnd - clPos - 15).trimmed().toInt();
                        }
                        if (buf->size() < sep + 4 + contentLen) return;
                        bodies.append(buf->mid(sep + 4, contentLen));
                        const QByteArray resp = "HTTP/1.1 200 OK\r\nContent-Type: " + contentType
                            + "\r\nContent-Length: " + QByteArray::number(respBody.size())
                            + "\r\nConnection: close\r\n\r\n" + respBody;
                        sock->write(resp);
                        sock->disconnectFromHost();
                    });
                }
            });
        };

        QTcpServer lfmServer;
        QVector<QByteArray> lfmBodies;
        startLoopbackServer(
            lfmServer, lfmBodies, "application/xml",
            R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");

        QTcpServer lbServer;
        QVector<QByteArray> lbBodies;
        startLoopbackServer(lbServer, lbBodies, "application/json", R"({"status":"ok"})");

        LastFmScrobbler lfm;
        lfm.setApiEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(lfmServer.serverPort())));
        lfm.configure(true, true, u"key"_s, u"secret"_s, u"session"_s, StoreFile{}, deliveryPath);

        ListenBrainzScrobbler lb;
        lb.configure(ScrobbleDestinationConfig::listenBrainzId(), u"LB"_s,
                     ListenBrainzUrl::normalizeBase(QStringLiteral("http://127.0.0.1:%1").arg(lbServer.serverPort())).apiRoot,
                     true, true, u"tok"_s, StoreFile{}, deliveryPath);

        QVERIFY(QTest::qWaitFor([&] { return lfmBodies.size() == 1 && lbBodies.size() == 1; }, 5000));

        const QUrlQuery lfmQuery(QString::fromUtf8(lfmBodies.front()));
        QCOMPARE(lfmQuery.queryItemValue(u"method"_s), u"track.scrobble"_s);
        QCOMPARE(lfmQuery.queryItemValue(u"artist[0]"_s, QUrl::FullyDecoded), u"Public Video Artist"_s);
        QCOMPARE(lfmQuery.queryItemValue(u"track[0]"_s, QUrl::FullyDecoded), resolvedTitle);
        QCOMPARE(lfmQuery.queryItemValue(u"duration[0]"_s), QString::number(resolvedDurationMs / 1000));
        QCOMPARE(lfmQuery.queryItemValue(u"timestamp[0]"_s), QString::number(startedAt));

        const QJsonObject lbJson = QJsonDocument::fromJson(lbBodies.front()).object();
        QCOMPARE(lbJson.value(u"listen_type"_s).toString(), u"import"_s);
        const QJsonArray lbPayload = lbJson.value(u"payload"_s).toArray();
        QCOMPARE(lbPayload.size(), 1);
        const QJsonObject lbMeta = lbPayload.at(0).toObject().value(u"track_metadata"_s).toObject();
        QCOMPARE(lbMeta.value(u"artist_name"_s).toString(), u"Public Video Artist"_s);
        QCOMPARE(lbMeta.value(u"track_name"_s).toString(), resolvedTitle);
        QCOMPARE(lbMeta.value(u"additional_info"_s).toObject().value(u"duration_ms"_s).toInteger(), resolvedDurationMs);
    }

    // Fail-closed Shared boundaries when no public catalogue-metadata/1 or public cache entry is held:
    // stripped/missing/mixed supplier, forked-playlist reload, radio backlog restore, public metadata
    // cache, sibling merges, sharing exports (MZT/MLB), and direct-registered-tuple admission all
    // omit account-supplied title and duration (returning empty title and 0 duration).
    void sharedBoundariesFailClosedWithoutPublicMetadata()
    {
        namespace md = muzaiten::musicdata;
        namespace domain = muzaiten::domain;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));
        const QString wavPath = stateRoot.filePath(u"nometa.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString extId = u"org.muzaiten.nometa.qobuz"_s;
        const QString otherExtId = u"org.muzaiten.nometa.other"_s;
        const QString helperPath = QDir(binDir).filePath(u"nometa_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = sys.argv[1]
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-A", "name": "Account A"}, "deadline_ms": 4000})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": "media.resolve", "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        if msg.get("method") == "media.resolve":
            item_key = msg.get("params", {}).get("item", "")
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {"opaque": item_key}},
                "metadata": {
                    "title": "Account Leak Secret Title",
                    "artist": "Account Leak Secret Artist",
                    "album": "Account Leak Secret Album",
                    "duration_ms": 222000,
                }
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY")
            .arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1))
            .toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        for (const QString &manifestId : {extId, otherExtId}) {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, manifestId}, {u"name"_s, manifestId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{manifestId}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"services"_s, QJsonArray{u"qobuz"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"track"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(manifestId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);

        // Seed a held public listing + recording + accepted listing-of with NO catalogue-metadata/1.
        const std::string pubRecId = md::TypeId::mint("recording").format();
        const std::string pubLstId = md::TypeId::mint("listing").format();
        const std::string linkId = md::TypeId::mint("link").format();
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto inst = seed.identity();
            QVERIFY(inst);

            md::Value rec = md::object();
            md::setMember(rec, "id", md::stringValue(pubRecId));
            md::Value lst = md::object();
            md::setMember(lst, "id", md::stringValue(pubLstId));
            md::setMember(lst, "service", md::stringValue("qobuz"));
            md::setMember(lst, "key", md::stringValue("11223344"));
            md::setMember(lst, "scope", md::stringValue("public"));
            md::Value lnk = md::object();
            md::setMember(lnk, "id", md::stringValue(linkId));
            md::setMember(lnk, "origin", md::stringValue(inst->coreOrigin));
            md::setMember(lnk, "from", md::stringValue(pubLstId));
            md::setMember(lnk, "relation", md::stringValue("listing-of"));
            md::setMember(lnk, "to", md::stringValue(pubRecId));
            md::setMember(lnk, "state", md::stringValue("accepted"));
            md::setMember(lnk, "rule", md::stringValue("org.muzaiten.extension-observation/1"));
            md::setMember(lnk, "at", md::Value{std::uint64_t{1765000000000ULL}});
            md::setMember(lnk, "supersedes", md::Value{md::Value::Array{}});

            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.origin = inst->coreOrigin;
            batch.records = {
                {md::RecordKind::Recording, md::encodeRecord(rec)},
                {md::RecordKind::Listing, md::encodeRecord(lst)},
                {md::RecordKind::Link, md::encodeRecord(lnk)},
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> admitted;
            QVERIFY(seed.submit(nullptr, domain::CoreCommand{"seed-nometa-pub", std::move(batch), {}},
                [&](auto r) { admitted = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }) && *admitted);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();

        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        ExtensionConnectionRef conn;
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                for (const auto &c : st.connections) {
                    if (c.connected && !c.retired) { conn = c.ref; return true; }
                }
            }
            return false;
        }));
        QVERIFY(!conn.id.isEmpty());

        const auto flushQueue = [&]() {
            bool done = false, ok = false;
            app.queueSession()->flushCoreQueue([&](bool saved) { ok = saved; done = true; });
            QVERIFY(QTest::qWaitFor([&] { return done; }));
            QVERIFY(ok);
        };

        const QString secretTitle = u"Account Leak Secret Title"_s;
        const QString secretDuration = u"222000"_s;
        const QString otherConnId = u"connection_other_account"_s;
        const QString otherExtConnId = u"connection_other_ext"_s;

        Track pubRow;
        pubRow.path = MediaRef{extId, u"11223344"_s}.toUri();
        pubRow.artistName = u"Public Artist"_s;
        pubRow.extensionListingId = QString::fromStdString(pubLstId);
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"qobuz"_s, .key = u"11223344"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        LocalCatalogueIdentity catId;
        catId.recording = QString::fromStdString(pubRecId);
        catId.observedRecording = catId.recording;
        catId.canonicalRecording = catId.recording;
        pubRow.localCatalogue = catId;

        player.resetQueue({pubRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return player.currentTrack().queueOccurrenceId == player.queue().at(0).queueOccurrenceId
                && player.currentTrack().title == secretTitle;
        }));
        const Track playing = player.currentTrack();
        QCOMPARE(playing.extensionAccountDisplayMask,
                 quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
        QCOMPARE(playing.extensionAccountDisplayExtension, extId);
        QCOMPARE(playing.extensionAccountDisplayAccount, conn.id);

        // 1. Same-supplier read with intact mask keeps private display; other account, other
        //    extension, stripped mask+supplier, and mixed supplier all return empty title and 0.
        {
            const auto sameSeed = host.radioSeedFromTrack(extId, playing, conn.id);
            QCOMPARE(sameSeed.title, secretTitle);
            QCOMPARE(sameSeed.durationMs, qint64{222000});

            const auto otherAcctSeed = host.radioSeedFromTrack(extId, playing, otherConnId);
            QCOMPARE(otherAcctSeed.title, QString{});
            QCOMPARE(otherAcctSeed.durationMs, qint64{0});

            const auto otherExtSeed = host.radioSeedFromTrack(otherExtId, playing, otherExtConnId);
            QCOMPARE(otherExtSeed.title, QString{});
            QCOMPARE(otherExtSeed.durationMs, qint64{0});

            Track stripped = playing;
            stripped.extensionAccountDisplayMask = Track::AccountDisplayNone;
            stripped.extensionAccountDisplayExtension.clear();
            stripped.extensionAccountDisplayAccount.clear();
            const auto strippedOtherSeed = host.radioSeedFromTrack(otherExtId, stripped, otherExtConnId);
            QCOMPARE(strippedOtherSeed.title, QString{});
            QCOMPARE(strippedOtherSeed.durationMs, qint64{0});
            const auto strippedSameSeed = host.radioSeedFromTrack(extId, stripped, conn.id);
            QCOMPARE(strippedSameSeed.title, QString{});
            QCOMPARE(strippedSameSeed.durationMs, qint64{0});

            Track mixed = playing;
            mixed.extensionAccountDisplayMask = Track::AccountDisplayNone;
            mixed.extensionAccountDisplayExtension.clear();
            mixed.extensionAccountDisplayAccount.clear();
            mixed.markAccountDisplayField(Track::AccountDisplayTitle, extId, conn.id);
            mixed.markAccountDisplayField(Track::AccountDisplayDuration, extId, otherConnId);
            QVERIFY(mixed.extensionAccountDisplayExtension.isEmpty());
            const auto mixedSeed = host.radioSeedFromTrack(extId, mixed, conn.id);
            QCOMPARE(mixedSeed.title, QString{});
            QCOMPARE(mixedSeed.durationMs, qint64{0});
        }

        // 2. Live-fallback and Core-backed ExtensionLibrary::executeRead fail closed to empty/0.
        {
            ExtensionLibrary::ReadRequest req;
            req.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;
            const auto liveSame = ExtensionLibrary::executeRead(
                *corePath, extId, conn.id, req, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(liveSame && liveSame->items.size() == 1);
            QCOMPARE(liveSame->items.at(0).toObject().value(u"title"_s).toString(), secretTitle);
            QCOMPARE(liveSame->items.at(0).toObject().value(u"duration_ms"_s).toInteger(), qint64{222000});

            const auto liveOther = ExtensionLibrary::executeRead(
                *corePath, extId, otherConnId, req, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(liveOther && liveOther->items.size() == 1);
            QCOMPARE(liveOther->items.at(0).toObject().value(u"title"_s).toString(), QString{});
            QCOMPARE(liveOther->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1), qint64{0});

            app.queueSession()->saveQueueState();
            flushQueue();
            const auto coreOther = ExtensionLibrary::executeRead(
                *corePath, extId, otherConnId, req, ExtensionLibrary::ReadPosition{}, false,
                player.queue(), [] { return false; }, host.serviceRouting());
            QVERIFY(coreOther && coreOther->items.size() == 1);
            QCOMPARE(coreOther->items.at(0).toObject().value(u"title"_s).toString(), QString{});
            QCOMPARE(coreOther->items.at(0).toObject().value(u"duration_ms"_s).toInteger(-1), qint64{0});
        }

        // 3. Backlog capture + restore without held public metadata: shared seed stays empty/0.
        {
            player.resetQueue({playing, pubRow});
            auto *qs = app.queueSession();
            const auto capture = qs->captureCurrentQueueSnapshot(u"radio"_s);
            QCOMPARE(capture.value(u"tracks"_s).toArray().size(), 2);
            qs->pushQueueSnapshotToBacklog(capture);
            flushQueue();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto docs = core->savedQueues();
            QVERIFY(docs);
            bool checkedBacklog = false;
            for (const auto &doc : *docs) {
                if (doc.occurrences.size() != 2) continue;
                const QString docId = QString::fromStdString(doc.id);
                qs->restoreSnapshot(QJsonObject{{u"id"_s, docId}}, docId, 1);
                QCOMPARE(player.queue().size(), 2);
                const Track restored = player.queue().first();
                QCOMPARE(restored.title, secretTitle);
                const auto seed = host.radioSeedFromTrack(otherExtId, restored, otherExtConnId);
                QCOMPARE(seed.title + u"/"_s + QString::number(seed.durationMs), u"/0"_s);
                checkedBacklog = true;
                break;
            }
            QVERIFY(checkedBacklog);
            player.resetQueue({playing});
            flushQueue();
        }

        // 4. Forked-playlist reload and sharing exports (mztSharing, mlbSharing) without held public metadata.
        QVERIFY(app.queueSession()->forkQueueAsNewPlaylist(u"NoMeta Forked"_s, player.queue()));
        flushQueue();
        QString playlistId;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto pls = core->playlists();
            QVERIFY(pls);
            for (const auto &pl : *pls) {
                if (md::textMember(pl.header, "name") == "NoMeta Forked")
                    playlistId = QString::fromStdString(std::string(md::textMember(pl.header, "playlist")));
            }
            QVERIFY(!playlistId.isEmpty());
        }
        {
            const StoreFile libFile = StoreFixtureFile::at(stateRoot.filePath(u"nometa-library.sqlite"_s));
            Database db(u"nometa-library"_s);
            QVERIFY(db.open(libFile.path()));
            LibraryReader reader({libFile, {}, {}, {}},
                std::make_shared<const domain::CorePath>(*corePath), nullptr);
            const auto closeReader = qScopeGuard([&] {
                bool stopped = false;
                QObject ctx;
                QObject::connect(&reader, &LibraryReader::stopped, &ctx, [&] { stopped = true; });
                reader.stop();
                (void)QTest::qWaitFor([&] { return stopped; }, 5000);
            });
            reader.setServiceRouting(host.serviceRouting());
            QObject reqCtx;
            std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapRes;
            reader.corePlaylists(&reqCtx, 1, playlistId, true,
                [&](auto res) { snapRes = std::move(res); });
            QVERIFY(QTest::qWaitFor([&] { return snapRes.has_value(); }));
            QVERIFY(snapRes->ok() && snapRes->value && snapRes->value->tracks.size() == 1);
            const Track reloaded = *snapRes->value->tracks.cbegin();
            QCOMPARE(reloaded.title, secretTitle);
            QCOMPARE(reloaded.durationMs, qint64{222000});

            ExtensionLibrary::ReadRequest req;
            req.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;
            const auto reply = ExtensionLibrary::executeRead(
                *corePath, extId, otherConnId, req, ExtensionLibrary::ReadPosition{}, false,
                {reloaded}, [] { return false; }, host.serviceRouting());
            QVERIFY(reply && reply->items.size() == 1);
            const auto visible = reply->items.at(0).toObject();
            const auto seed = host.radioSeedFromTrack(otherExtId, reloaded, otherExtConnId);
            const auto fields = visible.value(u"title"_s).toString() + u"/"_s
                + QString::number(visible.value(u"duration_ms"_s).toInteger()) + u"/"_s
                + seed.title + u"/"_s + QString::number(seed.durationMs);
            QCOMPARE(fields, u"/0//0"_s);

            // Hydrated/stripped row must never poison the public metadata cache or sibling merges.
            app.rememberExtensionTrackMetadata(reloaded);
            const QString cacheFile = QDir(stores.profile().cache).filePath(u"extension-metadata-v1.json"_s);
            const QString cacheText = QString::fromUtf8(readFile(cacheFile));
            QVERIFY2(!cacheText.contains(secretTitle), qPrintable(cacheText));
            QVERIFY2(!cacheText.contains(secretDuration), qPrintable(cacheText));

            Track sibling = pubRow;
            QVector<Track> hydrated{sibling};
            app.hydrateExtensionTracks(hydrated);
            QCOMPARE(hydrated.first().title, QString{});
            QCOMPARE(hydrated.first().durationMs, qint64{0});

            player.appendTracks({sibling});
            player.mergeExtensionTrackMetadata({reloaded});
            QCOMPARE(player.queue().last().title, QString{});
            QCOMPARE(player.queue().last().durationMs, qint64{0});
        }

        // Sharing exports without personal records omit title and duration_ms on no-public-metadata rows,
        // while private exports retain them.
        {
            const auto dumpExport = [&](md::Carrier carrier, const QString &sel, bool sharing, const QString &name) -> QString {
                const QString outFile = stateRoot.filePath(name);
                std::optional<QJsonObject> reply;
                app.exportPortable(&app, domain::ExportPortable{
                    carrier, QFile::encodeName(outFile).constData(), sel.toStdString(), {}, sharing, {}, false},
                    [&](QJsonObject r) { reply = std::move(r); });
                if (!QTest::qWaitFor([&] { return reply.has_value(); })
                    || !reply->value(u"error"_s).toString().isEmpty()) return {};
                QString out;
                std::ifstream in(QFile::encodeName(outFile).constData(), std::ios::binary);
                md::FrameReader reader(in);
                while (auto frame = reader.nextFrame()) {
                    md::ByteView rem(*frame);
                    while (!rem.empty()) {
                        const std::size_t len = md::recordSize(rem);
                        out += QString::fromStdString(md::dumpTwinRecord(rem.subspan(0, len)));
                        rem = rem.subspan(len);
                    }
                }
                return out;
            };
            const QString mztPriv = dumpExport(md::Carrier::Mzt, playlistId, false, u"nometa-priv.mzt"_s);
            const QString mztShare = dumpExport(md::Carrier::Mzt, playlistId, true, u"nometa-share.mzt"_s);
            const QString mlbPriv = dumpExport(md::Carrier::Mlb, {}, false, u"nometa-priv.mlb"_s);
            const QString mlbShare = dumpExport(md::Carrier::Mlb, {}, true, u"nometa-share.mlb"_s);
            QVERIFY(mztPriv.contains(secretTitle) && mztPriv.contains(secretDuration));
            QVERIFY(mlbPriv.contains(secretTitle) && mlbPriv.contains(secretDuration));
            QVERIFY(!mztShare.isEmpty() && !mztShare.contains(secretTitle) && !mztShare.contains(secretDuration));
            QVERIFY(!mlbShare.isEmpty() && !mlbShare.contains(secretTitle) && !mlbShare.contains(secretDuration));
        }

        // 5. Direct-registered-tuple admission (prepareExtensionTrackObservation) on a stripped row
        //    must write fallback key and omit duration_ms in catalogue-metadata/1, never account values.
        {
            Track strippedDirect;
            strippedDirect.path = MediaRef{extId, u"99887766"_s}.toUri();
            strippedDirect.title = secretTitle;
            strippedDirect.durationMs = 222000;
            strippedDirect.extensionListing = TrackListingIdentity{
                .service = u"qobuz"_s, .key = u"99887766"_s,
                .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
            };
            // Mask and supplier are intentionally empty (stripped).
            QCOMPARE(strippedDirect.extensionAccountDisplayMask, quint32{Track::AccountDisplayNone});
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {strippedDirect}, [&](auto r) { res = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return res.has_value(); }));
            QVERIFY(res->items.size() == 1 && res->items.first().track.has_value());
            const std::string recId = res->items.first().track->localCatalogue->recording.toStdString();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto ev = core->evidenceFor(recId, "catalogue-metadata/1", 10);
            QVERIFY(ev && !ev->empty());
            const auto body = md::decodeRecord(ev->front().body);
            const auto *fields = md::member(*md::member(body, "value"), "fields");
            QVERIFY(fields);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*fields, "title"))), u"99887766"_s);
            QVERIFY(md::member(*fields, "duration_ms") == nullptr);
        }
    }

    void privateSaveRefreshesDisplayAcrossQueueMirrorAndPlaylistInput()
    {
        using namespace Qt::Literals::StringLiterals;
        using namespace muzaiten;
        using namespace ExtensionCatalogue;
        namespace md = muzaiten::musicdata;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const auto restoreEnv = qScopeGuard([] {
            qunsetenv("MUZAITEN_STATE_ROOT");
        });

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));

        const QString wavPath = stateRoot.filePath(u"silence.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            constexpr quint32 sampleRate = 8000;
            constexpr quint32 dataSize = sampleRate * 2 * 1;
            QByteArray header;
            QDataStream ds(&header, QIODevice::WriteOnly);
            ds.setByteOrder(QDataStream::LittleEndian);
            header.append("RIFF");
            ds << quint32(36 + dataSize);
            header.append("WAVEfmt ");
            ds << quint32(16) << quint16(1) << quint16(1) << sampleRate << quint32(sampleRate * 2)
               << quint16(2) << quint16(16);
            header.append("data");
            ds << dataSize;
            wav.write(header);
            wav.write(QByteArray(dataSize, '\0'));
        }

        const QString extId = u"example.save.refresh"_s;
        const QString filledTitle = u"Account Filled Title"_s;
        const QString helperPath = QDir(binDir).filePath(u"save-refresh-helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = %2
def emit(msg):
    msg["v"] = 1
    sys.stdout.write(json.dumps(msg, separators=(",", ":")) + "\n")
    sys.stdout.flush()
binding = {}
next_req = 1
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    msg = json.loads(line)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-save", "name": "Account Save"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            for cap in ("media.resolve", "catalogue"):
                emit({"type": "notify", "name": "status",
                      "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {
                    "title": "Account Filled Title",
                    "artist": "Account Filled Artist",
                    "duration_ms": 222000,
                },
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
          QString::fromUtf8(QJsonDocument(QJsonArray{extId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *qs = app.queueSession();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                const bool catReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
                const bool connReady = std::ranges::any_of(st.connections, [](const auto &c) {
                    return c.connected && !c.retired;
                });
                if (catReady && connReady) return true;
            }
            return false;
        }));

        auto flushQueue = [&] {
            bool done = false;
            bool ok = false;
            qs->flushCoreQueue([&](bool saved) { ok = saved; done = true; });
            QVERIFY(QTest::qWaitFor([&] { return done; }));
            QVERIFY(ok);
        };

        Track pubRow;
        pubRow.path = MediaRef{extId, u"SaveRefresh1"_s}.toUri();
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"SaveRefresh1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };

        // 1. Live in-place save: save empty occurrence to Core, play to fill display in place on
        //    the same queueOccurrenceId, then save again; fingerprint must trigger ReplaceCurrentQueue
        //    and refresh display in Core.
        player.resetQueue({pubRow});
        qs->saveQueueState();
        flushQueue();
        QString firstOccId;
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto cur = core->currentQueue();
            QVERIFY(cur && *cur && (*cur)->occurrences.size() == 1);
            const auto &body = (*cur)->occurrences.front().body;
            firstOccId = QString::fromStdString(std::string(md::textMember(body, "id")));
            const auto *disp = md::member(body, "display");
            QVERIFY(disp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), QString{});
            const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
            QCOMPARE(dur ? *dur : 1, std::uint64_t{0});
        }

        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return !player.queue().isEmpty() && player.queue().first().title == filledTitle
                && player.queue().first().durationMs == 222000;
        }));
        const Track playingPub = player.queue().first();
        QCOMPARE(playingPub.queueOccurrenceId, firstOccId);

        qs->saveQueueState();
        flushQueue();
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto cur = core->currentQueue();
            QVERIFY(cur && *cur && (*cur)->occurrences.size() == 1);
            const auto &body = (*cur)->occurrences.front().body;
            const auto *disp = md::member(body, "display");
            QVERIFY(disp);
            const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), filledTitle);
            QCOMPARE(dur ? *dur : 0, std::uint64_t{222000});
        }

        // 2. Restored existing queueOccurrenceBody with empty display: saving after playback fills
        //    display must overwrite the old empty display in Core.
        {
            const auto oldSnap = QueueSession::snapshotTrackToJson(pubRow, true, true);
            Track nowPlayed = playingPub;
            nowPlayed.queueOccurrenceBody = QueueSession::snapshotTrackFromJson(oldSnap).queueOccurrenceBody;
            QVERIFY(!nowPlayed.queueOccurrenceBody.isEmpty());
            player.resetQueue({nowPlayed});
            qs->saveQueueState();
            flushQueue();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto cur = core->currentQueue();
            QVERIFY(cur && *cur && (*cur)->occurrences.size() == 1);
            const auto &body = (*cur)->occurrences.front().body;
            const auto *disp = md::member(body, "display");
            QVERIFY(disp);
            const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), filledTitle);
            QCOMPARE(dur ? *dur : 0, std::uint64_t{222000});
        }

        // 3. Core playlist mirror: applying a played track onto a backing playlist whose existing
        //    occurrence had empty display updates that occurrence in place.
        {
            QVERIFY(qs->forkQueueAsNewPlaylist(u"Empty Mirror"_s, {pubRow}));
            flushQueue();
            QString plCoreId;
            QString plOccId;
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto lists = core->playlists();
                QVERIFY(lists);
                for (const auto &p : *lists) {
                    if (md::textMember(p.header, "name") == "Empty Mirror")
                        plCoreId = QString::fromStdString(std::string(md::textMember(p.header, "playlist")));
                }
                QVERIFY(!plCoreId.isEmpty());
                const auto occs = core->playlistOccurrences(plCoreId.toStdString());
                QVERIFY(occs && occs->size() == 1);
                plOccId = QString::fromStdString(std::string(md::textMember(occs->front().body, "id")));
                const auto *disp = md::member(occs->front().body, "display");
                QVERIFY(disp);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), QString{});
                const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
                QCOMPARE(dur ? *dur : 1, std::uint64_t{0});
            }
            qs->setQueueIdentity(qs->queueId(), u"playlist"_s, 0, u"Empty Mirror"_s, plCoreId);
            Track mirrored = playingPub;
            mirrored.queueOccurrenceId = plOccId;
            QVERIFY(qs->applyTracksToBackingPlaylist({mirrored}));
            flushQueue();
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto occs = core->playlistOccurrences(plCoreId.toStdString());
                QVERIFY(occs && occs->size() == 1);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(occs->front().body, "id"))), plOccId);
                const auto *disp = md::member(occs->front().body, "display");
                QVERIFY(disp);
                const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), filledTitle);
                QCOMPARE(dur ? *dur : 0, std::uint64_t{222000});
            }
        }

        // 4. Legacy playlist mirror: applying a played track onto a legacy PlaylistDatabase row
        //    with empty snapshots refreshes the existing item in place.
        {
            Database legacyDb(u"legacy-mirror-lib"_s);
            QVERIFY(legacyDb.open(stateRoot.filePath(u"legacy-lib.sqlite"_s)));
            PlaylistDatabase legacyPlaylists(u"legacy-mirror-pl"_s);
            QVERIFY(legacyPlaylists.open(stateRoot.filePath(u"legacy-pl.sqlite"_s)));
            SettingsStore legacyState(stateRoot.filePath(u"legacy-state.sqlite"_s));
            QVERIFY(legacyState.isOpen());
            QueueSession legacySession(player, legacyDb, legacyPlaylists, legacyState, nullptr, true);

            const qint64 legacyPlId = legacyPlaylists.createPlaylist(u"Legacy Empty"_s);
            QVERIFY(legacyPlId > 0);
            PlaylistItem seed;
            seed.trackPath = pubRow.path;
            seed.titleSnapshot = {};
            seed.artistSnapshot = {};
            seed.albumSnapshot = {};
            seed.durationMs = 0;
            seed.status = PlaylistItemStatus::Matched;
            const qint64 existingId = legacyPlaylists.addItem(legacyPlId, seed);
            QVERIFY(existingId > 0);

            legacySession.setQueueIdentity(u"legacy-q"_s, u"playlist"_s, legacyPlId, u"Legacy Empty"_s);
            QVERIFY(legacySession.applyTracksToBackingPlaylist({playingPub}));
            const auto afterItems = legacyPlaylists.items(legacyPlId);
            QCOMPARE(afterItems.size(), 1);
            QCOMPARE(afterItems.first().id, existingId);
            QCOMPARE(afterItems.first().titleSnapshot, filledTitle);
            QCOMPARE(afterItems.first().durationMs, qint64{222000});
        }

        // 5. LocalCatalogue::playlistInput (!isNew && !replaceMatch): refreshes empty display in
        //    coreBody while preserving existing non-display fields, and keeps non-empty display
        //    when given empty snapshots.
        {
            auto origBody = md::object();
            auto origDisp = md::object();
            md::setMember(origDisp, "title", md::stringValue(""));
            md::setMember(origDisp, "artist", md::stringValue(""));
            md::setMember(origDisp, "album", md::stringValue(""));
            md::setMember(origDisp, "duration_ms", md::Value{std::uint64_t{0}});
            md::setMember(origBody, "display", std::move(origDisp));
            md::setMember(origBody, "recording", md::stringValue("recording_01H00000000000000000000001"));
            md::setMember(origBody, "status", md::stringValue("resolved"));
            const auto origBytes = md::encodeRecord(origBody);

            PlaylistItem filledItem;
            filledItem.coreBody = QByteArray(reinterpret_cast<const char *>(origBytes.data()),
                                             static_cast<qsizetype>(origBytes.size()));
            filledItem.titleSnapshot = filledTitle;
            filledItem.artistSnapshot = u"Filled Artist"_s;
            filledItem.albumSnapshot = u"Filled Album"_s;
            filledItem.durationMs = 222000;
            const auto refreshed = LocalCatalogue::playlistInput(filledItem, false, false);
            const auto refreshedBody = md::decodeRecord(refreshed.body);
            const auto *refDisp = md::member(refreshedBody, "display");
            QVERIFY(refDisp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*refDisp, "title"))), filledTitle);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*refDisp, "artist"))), u"Filled Artist"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*refDisp, "album"))), u"Filled Album"_s);
            const auto *refDur = md::get<std::uint64_t>(md::member(*refDisp, "duration_ms"));
            QCOMPARE(refDur ? *refDur : 0, std::uint64_t{222000});
            QCOMPARE(md::textMember(refreshedBody, "recording"), std::string_view("recording_01H00000000000000000000001"));
            QCOMPARE(md::textMember(refreshedBody, "status"), std::string_view("resolved"));

            // Empty snapshot fields must not erase an already populated display.
            PlaylistItem emptyEdit;
            emptyEdit.coreBody = QByteArray(reinterpret_cast<const char *>(refreshed.body.data()),
                                            static_cast<qsizetype>(refreshed.body.size()));
            const auto preserved = LocalCatalogue::playlistInput(emptyEdit, false, false);
            const auto preservedBody = md::decodeRecord(preserved.body);
            const auto *presDisp = md::member(preservedBody, "display");
            QVERIFY(presDisp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*presDisp, "title"))), filledTitle);
            const auto *presDur = md::get<std::uint64_t>(md::member(*presDisp, "duration_ms"));
            QCOMPARE(presDur ? *presDur : 0, std::uint64_t{222000});
        }
    }

    // Supplier identity (account_display_extension / account_display_account) is local state:
    // it stays out of standalone recovery MLB exports, recovery folder checkpoints, and all
    // seven portable exports, while account_display_mask stays in recovery hints so restored
    // rows read fail-closed as Shared even for the original supplier.
    void supplierIdentityStrippedFromEveryExportAndRestoredReadFailsClosed()
    {
        using namespace Qt::Literals::StringLiterals;
        using namespace muzaiten;
        using namespace ExtensionCatalogue;
        namespace md = muzaiten::musicdata;

        QTemporaryDir stateRoot;
        QTemporaryDir exportRoot;
        QVERIFY(stateRoot.isValid() && exportRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const auto restoreEnv = qScopeGuard([] { qunsetenv("MUZAITEN_STATE_ROOT"); });

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        const QString recoveryParent = exportRoot.filePath(u"recovery-parent"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir) && QDir().mkpath(recoveryParent));

        const QString wavPath = stateRoot.filePath(u"export-strip.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString extId = u"org.muzaiten.export.strip"_s;
        const QString secretTitle = u"Account Secret Export Title"_s;
        const QString secretDuration = u"222000"_s;
        const QString helperPath = QDir(binDir).filePath(u"export_strip_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = %2
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-export", "name": "Account Export"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": "media.resolve", "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        if msg.get("method") == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {
                    "title": "Account Secret Export Title",
                    "artist": "Account Secret Export Artist",
                    "duration_ms": 222000,
                }
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY")
            .arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
                 QString::fromUtf8(QJsonDocument(QJsonArray{extId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1))
            .toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"services"_s, QJsonArray{u"qobuz"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"track"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        const std::string pubRecId = md::TypeId::mint("recording").format();
        const std::string pubLstId = md::TypeId::mint("listing").format();
        const std::string linkId = md::TypeId::mint("link").format();
        QString listenerId;
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            const auto inst = seed.identity();
            QVERIFY(inst);
            listenerId = QString::fromStdString(inst->localListener);

            // Seed a held public listing + recording + accepted listing-of with NO catalogue-metadata/1.
            md::Value rec = md::object();
            md::setMember(rec, "id", md::stringValue(pubRecId));
            md::Value lst = md::object();
            md::setMember(lst, "id", md::stringValue(pubLstId));
            md::setMember(lst, "service", md::stringValue("qobuz"));
            md::setMember(lst, "key", md::stringValue("55443322"));
            md::setMember(lst, "scope", md::stringValue("public"));
            md::Value lnk = md::object();
            md::setMember(lnk, "id", md::stringValue(linkId));
            md::setMember(lnk, "origin", md::stringValue(inst->coreOrigin));
            md::setMember(lnk, "from", md::stringValue(pubLstId));
            md::setMember(lnk, "relation", md::stringValue("listing-of"));
            md::setMember(lnk, "to", md::stringValue(pubRecId));
            md::setMember(lnk, "state", md::stringValue("accepted"));
            md::setMember(lnk, "rule", md::stringValue("org.muzaiten.extension-observation/1"));
            md::setMember(lnk, "at", md::Value{std::uint64_t{1765000000000ULL}});
            md::setMember(lnk, "supersedes", md::Value{md::Value::Array{}});

            domain::AdmitCatalogue batch;
            batch.carrier = md::Carrier::Mhm;
            batch.origin = inst->coreOrigin;
            batch.records = {
                {md::RecordKind::Recording, md::encodeRecord(rec)},
                {md::RecordKind::Listing, md::encodeRecord(lst)},
                {md::RecordKind::Link, md::encodeRecord(lnk)},
            };
            std::optional<domain::CoreResult<domain::CoreCommandOutcome>> admitted;
            QVERIFY(seed.submit(nullptr, domain::CoreCommand{"seed-export-strip-pub", std::move(batch), {}},
                [&](auto r) { admitted = std::move(r); }));
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }) && *admitted);

            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        QString connId;
        QString recoveryDir;
        std::shared_ptr<const ServiceRoutingTable> savedRouting;

        {
            RuntimeFixture runtime;
            QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
            auto &app = runtime.core();
            auto &host = *app.extensionHost();
            auto &player = *app.player();
            auto *qs = app.queueSession();
            QVERIFY(QTest::qWaitFor([&] {
                return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
            }));
            QVERIFY2(host.setEnabled(extId, true, false, {}), qPrintable(host.lastError()));
            QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
            QVERIFY(QTest::qWaitFor([&] {
                for (const auto &st : host.extensions()) {
                    if (st.id != extId) continue;
                    const bool mediaReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                        return r.capability == u"media.resolve"_s && r.state == ExtensionReadiness::State::Ready;
                    });
                    if (!mediaReady) return false;
                    for (const auto &c : st.connections) {
                        if (c.connected && !c.retired) { connId = c.ref.id; return true; }
                    }
                }
                return false;
            }));
            QVERIFY(!connId.isEmpty());
            savedRouting = host.serviceRouting();

            auto flushQueue = [&] {
                bool done = false;
                bool ok = false;
                qs->flushCoreQueue([&](bool saved) { ok = saved; done = true; });
                QVERIFY(QTest::qWaitFor([&] { return done; }));
                QVERIFY(ok);
            };

            Track pubRow;
            pubRow.path = MediaRef{extId, u"55443322"_s}.toUri();
            pubRow.extensionListingId = QString::fromStdString(pubLstId);
            pubRow.extensionListing = TrackListingIdentity{
                .service = u"qobuz"_s, .key = u"55443322"_s,
                .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
            };
            LocalCatalogueIdentity catId;
            catId.recording = QString::fromStdString(pubRecId);
            catId.observedRecording = catId.recording;
            catId.canonicalRecording = catId.recording;
            pubRow.localCatalogue = catId;

            player.resetQueue({pubRow});
            player.playAt(0);
            QVERIFY(QTest::qWaitFor([&] {
                return !player.queue().isEmpty() && player.queue().first().title == secretTitle
                    && player.queue().first().durationMs == 222000;
            }));
            const Track playingPub = player.queue().first();
            QCOMPARE(playingPub.extensionAccountDisplayMask,
                     quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
            QCOMPARE(playingPub.extensionAccountDisplayExtension, extId);
            QCOMPARE(playingPub.extensionAccountDisplayAccount, connId);

            // Also trigger a native listen so MHM exports contain personal records.
            auto *tracker = app.findChild<ListenTracker *>();
            QVERIFY(tracker);
            emit tracker->listenReached(playingPub, 1765000000);
            QVERIFY(QTest::qWaitFor([&] {
                const auto history = domain::HistoryStore::open(*historyPath);
                if (!history) return false;
                const auto count = history->nativeListenCount();
                return count && *count >= 1;
            }));

            qs->saveQueueState();
            flushQueue();
            QVERIFY(qs->forkQueueAsNewPlaylist(u"Export Strip Fork"_s, {playingPub}));
            flushQueue();

            QString playlistId;
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto cur = core->currentQueue();
                QVERIFY(cur && *cur && (*cur)->occurrences.size() == 1);
                const auto &hints = (*cur)->occurrences.front().privateHints;
                QCOMPARE(md::textMember(hints, "account_display_extension"), extId.toStdString());
                QCOMPARE(md::textMember(hints, "account_display_account"), connId.toStdString());
                const auto *maskPtr = md::get<std::uint64_t>(md::member(hints, "account_display_mask"));
                QVERIFY(maskPtr && *maskPtr == (Track::AccountDisplayTitle | Track::AccountDisplayDuration));
                const auto pls = core->playlists();
                QVERIFY(pls);
                for (const auto &pl : *pls) {
                    if (md::textMember(pl.header, "name") == "Export Strip Fork")
                        playlistId = QString::fromStdString(std::string(md::textMember(pl.header, "playlist")));
                }
                QVERIFY(!playlistId.isEmpty());
            }

            // 1. Standalone one-file recovery MLB export (RecoveryFolder::exportFile):
            //    org.muzaiten.recovery-queue-hints/1 must preserve account_display_mask while
            //    stripping account_display_extension, account_display_account, and supplier connId.
            auto *recovery = app.recoveryFolder();
            QVERIFY(recovery);
            const QString oneFile = exportRoot.filePath(u"standalone-recovery.mlb"_s);
            const QString expErr = recovery->exportFile(oneFile);
            QVERIFY2(expErr.isEmpty(), qPrintable(expErr));
            QVERIFY(QTest::qWaitFor([&] {
                return QFile::exists(oneFile) && !recovery->status().value(u"exporting"_s).toBool();
            }, 10000));
            {
                std::ifstream file(QFile::encodeName(oneFile).constData(), std::ios::binary);
                md::FrameReader reader(file);
                bool sawHints = false;
                while (auto frame = reader.nextFrame()) {
                    const QByteArray raw(reinterpret_cast<const char *>(frame->data()),
                                         static_cast<qsizetype>(frame->size()));
                    for (const char *key : {"account_display_extension", "account_display_account",
                                            "accountDisplayExtension", "accountDisplayAccount"}) {
                        QVERIFY2(!raw.contains(key), key);
                    }
                    if (!raw.contains("org.muzaiten.recovery-queue-hints/1")) continue;
                    sawHints = true;
                    QVERIFY2(!raw.contains(connId.toUtf8()), "Recovery hints frame contains supplier connection ID");
                    md::ByteView rem(*frame);
                    bool verifiedInnerMask = false;
                    while (!rem.empty()) {
                        const std::size_t len = md::recordSize(rem);
                        const auto decoded = md::decodeRecord(rem.subspan(0, len));
                        if (const auto *outer = md::get<md::Value::Map>(&decoded); outer && outer->size() == 1) {
                            const auto &body = outer->front().second;
                            if (md::textMember(body, "kind") == "org.muzaiten.recovery-queue-hints/1") {
                                const auto *valMap = md::get<md::Value::Map>(md::member(body, "value"));
                                QVERIFY(valMap && !valMap->empty());
                                for (const auto &[k, v] : *valMap) {
                                    Q_UNUSED(k);
                                    const auto *hintBytes = md::get<md::Bytes>(&v);
                                    QVERIFY(hintBytes);
                                    const auto inner = md::decodeRecord(*hintBytes);
                                    const auto *maskPtr = md::get<std::uint64_t>(md::member(inner, "account_display_mask"));
                                    QVERIFY(maskPtr && *maskPtr == (Track::AccountDisplayTitle | Track::AccountDisplayDuration));
                                    QCOMPARE(md::member(inner, "account_display_extension"), nullptr);
                                    QCOMPARE(md::member(inner, "account_display_account"), nullptr);
                                    verifiedInnerMask = true;
                                }
                            }
                        }
                        rem = rem.subspan(len);
                    }
                    QVERIFY(verifiedInnerMask);
                }
                QVERIFY(sawHints);
            }

            // 2. All seven portable exports carry zero supplier keys; sharing exports without
            //    personal records omit account-supplied title/duration.
            const auto checkPortable = [&](md::Carrier carrier, const QString &selection, bool sharing,
                                           bool includePersonal, const QString &fileName, bool expectSecret) {
                const QString outFile = stateRoot.filePath(fileName);
                std::optional<QJsonObject> reply;
                app.exportPortable(&app, domain::ExportPortable{
                    carrier, QFile::encodeName(outFile).constData(), selection.toStdString(), {},
                    sharing, {}, includePersonal},
                    [&](QJsonObject r) { reply = std::move(r); });
                QVERIFY(QTest::qWaitFor([&] { return reply.has_value(); }));
                QVERIFY2(reply->value(u"error"_s).toString().isEmpty(),
                         qPrintable(reply->value(u"error"_s).toString()));
                std::ifstream in(QFile::encodeName(outFile).constData(), std::ios::binary);
                md::FrameReader reader(in);
                QString dumped;
                while (auto frame = reader.nextFrame()) {
                    const QByteArray raw(reinterpret_cast<const char *>(frame->data()),
                                         static_cast<qsizetype>(frame->size()));
                    for (const char *key : {"account_display_extension", "account_display_account",
                                            "accountDisplayExtension", "accountDisplayAccount"}) {
                        QVERIFY2(!raw.contains(key), qPrintable(fileName + u": "_s + QString::fromLatin1(key)));
                    }
                    QVERIFY2(!raw.contains(connId.toUtf8()), qPrintable(fileName + u" leaked connId"_s));
                    md::ByteView rem(*frame);
                    while (!rem.empty()) {
                        const std::size_t len = md::recordSize(rem);
                        dumped += QString::fromStdString(md::dumpTwinRecord(rem.subspan(0, len)));
                        rem = rem.subspan(len);
                    }
                }
                QVERIFY2(!dumped.isEmpty(), qPrintable(fileName));
                if (expectSecret) {
                    QVERIFY2(dumped.contains(secretTitle) && dumped.contains(secretDuration), qPrintable(fileName));
                } else {
                    QVERIFY2(!dumped.contains(secretTitle) && !dumped.contains(secretDuration),
                             qPrintable(fileName + u": "_s + dumped));
                }
            };
            checkPortable(md::Carrier::Mhm, listenerId, false, true, u"strip-priv.mhm"_s, true);
            checkPortable(md::Carrier::Mhm, listenerId, true, false, u"strip-share.mhm"_s, false);
            checkPortable(md::Carrier::Mhm, listenerId, true, true, u"strip-share-personal.mhm"_s, true);
            checkPortable(md::Carrier::Mzt, playlistId, false, false, u"strip-priv.mzt"_s, true);
            checkPortable(md::Carrier::Mzt, playlistId, true, false, u"strip-share.mzt"_s, false);
            checkPortable(md::Carrier::Mlb, {}, false, true, u"strip-priv.mlb"_s, true);
            checkPortable(md::Carrier::Mlb, {}, true, false, u"strip-share.mlb"_s, false);

            // 3. Recovery folder checkpoint: no segment or file under the recovery folder carries
            //    supplier identity keys or supplier connection ID.
            const QString chooseErr = recovery->choose(recoveryParent);
            QVERIFY2(chooseErr.isEmpty(), qPrintable(chooseErr));
            QVERIFY(QTest::qWaitFor([&] {
                return recovery->status().value(u"current"_s).toBool();
            }, 20000));
            recoveryDir = recovery->status().value(u"folder"_s).toString();
            QVERIFY(!recoveryDir.isEmpty());
            QDirIterator it(recoveryDir, QDir::Files, QDirIterator::Subdirectories);
            int fileCount = 0;
            while (it.hasNext()) {
                const QString path = it.next();
                ++fileCount;
                QFile f(path);
                QVERIFY(f.open(QIODevice::ReadOnly));
                const QByteArray bytes = f.readAll();
                for (const char *key : {"account_display_extension", "account_display_account",
                                        "accountDisplayExtension", "accountDisplayAccount"}) {
                    QVERIFY2(!bytes.contains(key), qPrintable(path + u": "_s + QString::fromLatin1(key)));
                }
                QVERIFY2(!bytes.contains(connId.toUtf8()), qPrintable(path + u" leaked connId"_s));
            }
            QVERIFY(fileCount > 0);
        }

        // 4. Restore the recovery checkpoint into a successor generation: restored hints keep
        //    account_display_mask without supplier identity, so even the original supplier
        //    reads the restored public row fail-closed as Shared (empty title / 0 duration).
        const std::filesystem::path recoveryFsPath(QFile::encodeName(recoveryDir).constData());
        const auto scan = domain::discoverCheckpoints(recoveryFsPath);
        QVERIFY2(scan.has_value(), scan ? "" : scan.error().detail.c_str());
        QCOMPARE(scan->lineages.size(), std::size_t(1));
        QVERIFY(!scan->lineages.front().points.empty());
        const auto &pt = scan->lineages.front().points.front();
        const domain::ActivateCheckpointRestore activate{
            recoveryFsPath, {}, pt.manifest.lineage, pt.manifest.segments.back(),
            gen.text(), "item3-strip-restore", {}, domain::ListenerReconciliation::None, false, {},
            stores.profile()
        };
        const auto activated = domain::activateCheckpointRestore(activate);
        QVERIFY2(activated.has_value(), activated ? "" : activated.error().detail.c_str());
        const auto restoredGen = domain::GenerationId::parse(activated->installed.installation);
        QVERIFY(restoredGen.has_value());
        const auto restoredCorePath = domain::CorePath::checked(stores.profile(), *restoredGen);
        QVERIFY(restoredCorePath.has_value());

        {
            const auto restoredCore = domain::CoreStore::open(*restoredCorePath);
            QVERIFY(restoredCore);
            const auto cur = restoredCore->currentQueue();
            QVERIFY(cur && *cur && (*cur)->occurrences.size() == 1);
            const auto &hints = (*cur)->occurrences.front().privateHints;
            const auto *maskPtr = md::get<std::uint64_t>(md::member(hints, "account_display_mask"));
            QVERIFY(maskPtr && *maskPtr == (Track::AccountDisplayTitle | Track::AccountDisplayDuration));
            QCOMPARE(md::member(hints, "account_display_extension"), nullptr);
            QCOMPARE(md::member(hints, "account_display_account"), nullptr);
        }
        {
            ExtensionLibrary::ReadRequest req;
            req.query = ExtensionLibrary::ReadRequest::Query::QueueOccurrences;
            const auto reply = ExtensionLibrary::executeRead(
                *restoredCorePath, extId, connId, req, ExtensionLibrary::ReadPosition{}, false,
                {}, [] { return false; }, savedRouting);
            QVERIFY2(reply.has_value(), reply ? "" : qPrintable(reply.error()));
            QCOMPARE(reply->items.size(), 1);
            const auto item = reply->items.at(0).toObject();
            QCOMPARE(item.value(u"title"_s).toString(), QString{});
            QCOMPARE(item.value(u"duration_ms"_s).toInteger(-1), qint64{0});
        }
    }

    // Any extension-originated occurrence without a listing binding or queue hint
    // (fork, mirror, LocalCatalogue::playlistInput, or imported ref/URI) fails closed
    // in sharing MZT and MLB exports without personal records, while ordinary
    // non-extension rows keep their display and private exports stay intact.
    void unboundExtensionOccurrencesFailClosedInSharingExports()
    {
        using namespace Qt::Literals::StringLiterals;
        using namespace muzaiten;
        using namespace ExtensionCatalogue;
        namespace md = muzaiten::musicdata;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const auto restoreEnv = qScopeGuard([] { qunsetenv("MUZAITEN_STATE_ROOT"); });

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));

        const QString wavPath = stateRoot.filePath(u"unbound-share.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString extId = u"org.muzaiten.unbound.share"_s;
        const QString filledTitle = u"Account Unbound Secret Title"_s;
        const QString helperPath = QDir(binDir).filePath(u"unbound_share_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = %2
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-unbound", "name": "Unbound Account"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": "media.resolve", "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        if msg.get("method") == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {
                    "title": "Account Unbound Secret Title",
                    "artist": "Account Unbound Artist",
                    "duration_ms": 222000,
                },
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
          QString::fromUtf8(QJsonDocument(QJsonArray{extId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *qs = app.queueSession();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                const bool mediaReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == u"media.resolve"_s && r.state == ExtensionReadiness::State::Ready;
                });
                const bool connReady = std::ranges::any_of(st.connections, [](const auto &c) {
                    return c.connected && !c.retired;
                });
                if (mediaReady && connReady) return true;
            }
            return false;
        }));

        auto flushQueue = [&] {
            bool done = false;
            bool ok = false;
            qs->flushCoreQueue([&](bool saved) { ok = saved; done = true; });
            QVERIFY(QTest::qWaitFor([&] { return done; }));
            QVERIFY(ok);
        };

        Track pubRow;
        pubRow.path = MediaRef{extId, u"UnboundVid1"_s}.toUri();
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"UnboundVid1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({pubRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return !player.queue().isEmpty() && player.queue().first().title == filledTitle
                && player.queue().first().durationMs == 222000;
        }));
        const Track playingPub = player.queue().first();

        // 1. Forked unbound extension occurrence.
        QVERIFY(qs->forkQueueAsNewPlaylist(u"Unbound Fork"_s, {playingPub}));
        flushQueue();
        std::string forkId;
        {
            const auto db = domain::CoreStore::open(*corePath);
            QVERIFY(db);
            const auto playlists = db->playlists();
            QVERIFY(playlists);
            for (const auto &p : *playlists) {
                if (md::textMember(p.header, "name") == "Unbound Fork")
                    forkId = std::string(md::textMember(p.header, "playlist"));
            }
            QVERIFY(!forkId.empty());
            const auto occs = db->playlistOccurrences(forkId);
            QVERIFY(occs && occs->size() == 1);
            QVERIFY(md::textMember(occs->front().body, "bound_to").empty());
        }

        // 2. Mirror append of playingPub onto a Core playlist (no listing binding).
        std::string mirrorId;
        {
            std::optional<QString> err;
            runtime.client().submitPlaylist(&app,
                domain::PlaylistCommand{domain::CreatePlaylist{
                    "Unbound Mirror", {}, "manual", "private", false, false, {}}},
                [&](QString id, QStringList, QString failure) {
                    if (failure.isEmpty()) mirrorId = id.toStdString();
                    else err = std::move(failure);
                });
            QVERIFY(QTest::qWaitFor([&] { return !mirrorId.empty() || err.has_value(); }));
            QVERIFY2(!err.has_value(), qPrintable(*err));
            qs->setQueueIdentity(qs->queueId(), u"playlist"_s, 0, u"Unbound Mirror"_s, QString::fromStdString(mirrorId));
            Track mirrored = playingPub;
            mirrored.queueOccurrenceId.clear();
            QVERIFY(qs->applyTracksToBackingPlaylist({mirrored}));
            flushQueue();
        }

        // 3. Playlist with unbound LocalCatalogue::playlistInput items (URI-only and
        //    service-ref-only), raw imported ref/URI occurrences without privateMetadata,
        //    and an ordinary non-extension control occurrence.
        std::string allPathsId;
        {
            std::vector<domain::PlaylistOccurrenceInput> inputs;
            PlaylistItem uriItem;
            uriItem.trackPath = MediaRef{extId, u"InputUri1"_s}.toUri();
            uriItem.titleSnapshot = u"Input Uri Secret Title"_s;
            uriItem.durationMs = 231000;
            uriItem.status = PlaylistItemStatus::Pending;
            inputs.push_back(LocalCatalogue::playlistInput(uriItem));

            PlaylistItem svcItem;
            svcItem.extensionListing = TrackListingIdentity{
                .service = u"youtube-music"_s, .key = u"InputSvc1"_s,
                .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
            };
            svcItem.titleSnapshot = u"Input Service Secret Title"_s;
            svcItem.durationMs = 232000;
            svcItem.status = PlaylistItemStatus::Pending;
            inputs.push_back(LocalCatalogue::playlistInput(svcItem));

            PlaylistItem localCtrl;
            localCtrl.titleSnapshot = u"Ordinary Local Title"_s;
            localCtrl.artistSnapshot = u"Ordinary Artist"_s;
            localCtrl.durationMs = 123000;
            localCtrl.status = PlaylistItemStatus::Pending;
            inputs.push_back(LocalCatalogue::playlistInput(localCtrl));

            auto makeRaw = [](const std::string &title, std::uint64_t dur) {
                auto body = md::object();
                auto disp = md::object();
                md::setMember(disp, "title", md::stringValue(title));
                md::setMember(disp, "duration_ms", md::Value{dur});
                md::setMember(body, "display", std::move(disp));
                md::setMember(body, "recording", md::Value{});
                md::setMember(body, "status", md::stringValue("unresolved"));
                return body;
            };
            {
                auto srcBody = makeRaw("Imported Service Ref Secret", 234000);
                auto src = md::object();
                md::setMember(src, "service", md::stringValue("youtube-music"));
                md::setMember(src, "key", md::stringValue("RawSrc1"));
                md::setMember(srcBody, "source", std::move(src));
                inputs.push_back({md::encodeRecord(srcBody)});
            }
            {
                auto textBody = makeRaw("Imported Ext Uri Secret", 245000);
                md::setMember(textBody, "text", md::stringValue("ext:org.muzaiten.imported/RawText1"));
                inputs.push_back({md::encodeRecord(textBody)});
            }
            {
                auto extBody = makeRaw("Imported Legacy Ext Secret", 256000);
                auto leg = md::object();
                md::setMember(leg, "path", md::stringValue("muzaiten-ext:org.muzaiten.legacy/RawExt1"));
                auto exts = md::object();
                md::setMember(exts, "org.muzaiten.legacy-source.v1", std::move(leg));
                md::setMember(extBody, "extensions", std::move(exts));
                inputs.push_back({md::encodeRecord(extBody)});
            }
            std::optional<QString> err;
            runtime.client().submitPlaylist(&app,
                domain::PlaylistCommand{domain::CreatePlaylist{
                    "Unbound All Paths", {}, "manual", "private", false, false, std::move(inputs)}},
                [&](QString id, QStringList, QString failure) {
                    if (failure.isEmpty()) allPathsId = id.toStdString();
                    else err = std::move(failure);
                });
            QVERIFY(QTest::qWaitFor([&] { return !allPathsId.empty() || err.has_value(); }));
            QVERIFY2(!err.has_value(), qPrintable(*err));
        }

        auto dumpExport = [&](md::Carrier carrier, const std::string &selection, bool sharing,
                              bool includeUnclassified, const QString &fileName) -> QString {
            const QString outPath = stateRoot.filePath(fileName);
            std::optional<QJsonObject> reply;
            app.exportPortable(&app,
                domain::ExportPortable{carrier, QFile::encodeName(outPath).constData(),
                    selection, {}, sharing, {}, false, includeUnclassified},
                [&](QJsonObject r) { reply = std::move(r); });
            if (!QTest::qWaitFor([&] { return reply.has_value(); })) return {};
            if (!reply->value(u"error"_s).toString().isEmpty()) {
                qWarning() << fileName << reply->value(u"error"_s).toString();
                return {};
            }
            std::ifstream in(QFile::encodeName(outPath).constData(), std::ios::binary);
            md::FrameReader reader(in);
            QString dumped;
            while (auto frame = reader.nextFrame()) {
                md::ByteView rem(*frame);
                while (!rem.empty()) {
                    const std::size_t len = md::recordSize(rem);
                    dumped += QString::fromStdString(md::dumpTwinRecord(rem.subspan(0, len)));
                    rem = rem.subspan(len);
                }
            }
            return dumped;
        };

        const QStringList forbidden{
            filledTitle, u"222000"_s,
            u"Input Uri Secret Title"_s, u"231000"_s,
            u"Input Service Secret Title"_s, u"232000"_s,
            u"Imported Service Ref Secret"_s, u"234000"_s,
            u"Imported Ext Uri Secret"_s, u"245000"_s,
            u"Imported Legacy Ext Secret"_s, u"256000"_s,
        };

        const QString forkShareMzt = dumpExport(md::Carrier::Mzt, forkId, true, false, u"fork-share.mzt"_s);
        const QString mirrorShareMzt = dumpExport(md::Carrier::Mzt, mirrorId, true, false, u"mirror-share.mzt"_s);
        const QString allShareMzt = dumpExport(md::Carrier::Mzt, allPathsId, true, false, u"all-share.mzt"_s);
        const QString allShareUnclassMzt = dumpExport(md::Carrier::Mzt, allPathsId, true, true, u"all-share-unclass.mzt"_s);
        const QString shareMlb = dumpExport(md::Carrier::Mlb, {}, true, false, u"unbound-share.mlb"_s);
        const QString forkPrivMzt = dumpExport(md::Carrier::Mzt, forkId, false, false, u"fork-priv.mzt"_s);

        QVERIFY(!forkShareMzt.isEmpty() && !mirrorShareMzt.isEmpty() && !allShareMzt.isEmpty()
                && !allShareUnclassMzt.isEmpty() && !shareMlb.isEmpty() && !forkPrivMzt.isEmpty());

        for (const auto &[label, dump] : std::vector<std::pair<QString, QString>>{
                 {u"fork-share.mzt"_s, forkShareMzt},
                 {u"mirror-share.mzt"_s, mirrorShareMzt},
                 {u"all-share.mzt"_s, allShareMzt},
                 {u"all-share-unclass.mzt"_s, allShareUnclassMzt},
                 {u"unbound-share.mlb"_s, shareMlb}}) {
            for (const QString &secret : forbidden) {
                QVERIFY2(!dump.contains(secret), qPrintable(label + u" leaked "_s + secret));
            }
        }
        QVERIFY(!forkShareMzt.contains(u"muzaiten-ext:"_s));
        QVERIFY(!mirrorShareMzt.contains(u"muzaiten-ext:"_s));
        QVERIFY(allShareMzt.contains(u"Ordinary Local Title"_s));
        QVERIFY(allShareMzt.contains(u"123000"_s));
        QVERIFY(shareMlb.contains(u"Ordinary Local Title"_s));
        QVERIFY(shareMlb.contains(u"123000"_s));
        QVERIFY(forkPrivMzt.contains(filledTitle));
        QVERIFY(forkPrivMzt.contains(u"222000"_s));
    }

    // Private saves (Core mirror, legacy mirror, LocalCatalogue::playlistInput, and queue
    // occurrence updates) fill display fields only when stored is empty or matches the value
    // previously supplied by an extension fill; user-edited non-empty values are preserved.
    void privateSavePreservesUserEditedDisplayAcrossCoreLegacyAndPlaylistInput()
    {
        using namespace Qt::Literals::StringLiterals;
        using namespace muzaiten;
        using namespace ExtensionCatalogue;
        namespace md = muzaiten::musicdata;

        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const auto restoreEnv = qScopeGuard([] { qunsetenv("MUZAITEN_STATE_ROOT"); });

        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        const QString binDir = stateRoot.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));

        const QString wavPath = stateRoot.filePath(u"edited-keep.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }

        const QString extId = u"org.muzaiten.edited.keep"_s;
        const QString filledTitle = u"Account Filled Title"_s;
        const QString filledArtist = u"Account Filled Artist"_s;
        const QString filledAlbum = u"Account Filled Album"_s;
        const QString helperPath = QDir(binDir).filePath(u"edited_keep_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
wav_uri = pathlib.Path(%1).as_uri()
ext_id = %2
next_req = 1
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"}, "capabilities": msg["granted"]})
        rid = next_req; next_req += 1
        emit({"type": "request", "id": rid, "method": "connections.open",
              "params": {"account": "acct-edited", "name": "Edited Account"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            binding = msg["result"]
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": "media.resolve", "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        if msg.get("method") == "media.resolve":
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {
                    "title": "Account Filled Title",
                    "artist": "Account Filled Artist",
                    "album": "Account Filled Album",
                    "duration_ms": 222000,
                },
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
          QString::fromUtf8(QJsonDocument(QJsonArray{extId}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile sf(helperPath);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            QCOMPARE(sf.write(script), script.size());
            QVERIFY(sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        const auto stores = StoreGeneration::select();
        const auto gen = domain::GenerationId::mint();
        const auto corePath = domain::CorePath::checked(stores.profile(), gen);
        const auto historyPath = domain::HistoryPath::checked(stores.profile(), gen);
        QVERIFY(corePath && historyPath);
        {
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator seed(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto r) { ready = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }) && *ready);
            bool closed = false;
            seed.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &player = *app.player();
        auto *qs = app.queueSession();
        QVERIFY(QTest::qWaitFor([&] {
            return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        }));
        QVERIFY2(host.setEnabled(extId, true, false, {}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                const bool mediaReady = std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == u"media.resolve"_s && r.state == ExtensionReadiness::State::Ready;
                });
                const bool connReady = std::ranges::any_of(st.connections, [](const auto &c) {
                    return c.connected && !c.retired;
                });
                if (mediaReady && connReady) return true;
            }
            return false;
        }));

        auto flushQueue = [&] {
            bool done = false;
            bool ok = false;
            qs->flushCoreQueue([&](bool saved) { ok = saved; done = true; });
            QVERIFY(QTest::qWaitFor([&] { return done; }));
            QVERIFY(ok);
        };

        Track pubRow;
        pubRow.path = MediaRef{extId, u"EditedKeep1"_s}.toUri();
        pubRow.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"EditedKeep1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        player.resetQueue({pubRow});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return !player.queue().isEmpty() && player.queue().first().title == filledTitle
                && player.queue().first().durationMs == 222000;
        }));
        Track playingPub = player.queue().first();
        playingPub.artistName = filledArtist;
        playingPub.albumTitle = filledAlbum;

        // 1. Core playlist mirror: preserves user-edited title/artist/album/duration,
        //    fills empty duration, and refreshes a previously extension-filled duration.
        {
            Track editedPartial = pubRow;
            editedPartial.title = u"My edited title"_s;
            editedPartial.artistName = u"My edited artist"_s;
            editedPartial.albumTitle = u"My edited album"_s;
            editedPartial.durationMs = 0;

            Track editedFull = pubRow;
            editedFull.path = MediaRef{extId, u"EditedKeep2"_s}.toUri();
            editedFull.title = u"My second edited title"_s;
            editedFull.artistName = u"My second edited artist"_s;
            editedFull.albumTitle = u"My second edited album"_s;
            editedFull.durationMs = 111000;

            QVERIFY(qs->forkQueueAsNewPlaylist(u"Edited Core Mirror"_s, {editedPartial, editedFull}));
            flushQueue();

            QString plCoreId;
            QString occId1;
            QString occId2;
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto lists = core->playlists();
                QVERIFY(lists);
                for (const auto &p : *lists) {
                    if (md::textMember(p.header, "name") == "Edited Core Mirror")
                        plCoreId = QString::fromStdString(std::string(md::textMember(p.header, "playlist")));
                }
                QVERIFY(!plCoreId.isEmpty());
                const auto occs = core->playlistOccurrences(plCoreId.toStdString());
                QVERIFY(occs && occs->size() == 2);
                occId1 = QString::fromStdString(std::string(md::textMember(occs->at(0).body, "id")));
                occId2 = QString::fromStdString(std::string(md::textMember(occs->at(1).body, "id")));
            }

            qs->setQueueIdentity(qs->queueId(), u"playlist"_s, 0, u"Edited Core Mirror"_s, plCoreId);
            Track mirrored1 = playingPub;
            mirrored1.queueOccurrenceId = occId1;
            Track mirrored2 = playingPub;
            mirrored2.path = editedFull.path;
            mirrored2.queueOccurrenceId = occId2;
            QVERIFY(qs->applyTracksToBackingPlaylist({mirrored1, mirrored2}));
            flushQueue();
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto occs = core->playlistOccurrences(plCoreId.toStdString());
                QVERIFY(occs && occs->size() == 2);
                const auto *d1 = md::member(occs->at(0).body, "display");
                const auto *d2 = md::member(occs->at(1).body, "display");
                QVERIFY(d1 && d2);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d1, "title"))), u"My edited title"_s);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d1, "artist"))), u"My edited artist"_s);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d1, "album"))), u"My edited album"_s);
                const auto *dur1 = md::get<std::uint64_t>(md::member(*d1, "duration_ms"));
                QCOMPARE(dur1 ? *dur1 : 0, std::uint64_t{222000});

                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d2, "title"))), u"My second edited title"_s);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d2, "artist"))), u"My second edited artist"_s);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d2, "album"))), u"My second edited album"_s);
                const auto *dur2 = md::get<std::uint64_t>(md::member(*d2, "duration_ms"));
                QCOMPARE(dur2 ? *dur2 : 0, std::uint64_t{111000});
            }

            // Subsequent extension update refreshes the extension-filled duration (222000 -> 233000)
            // while still preserving every user-edited field.
            mirrored1.title = u"Account Updated Title"_s;
            mirrored1.durationMs = 233000;
            mirrored2.durationMs = 233000;
            QVERIFY(qs->applyTracksToBackingPlaylist({mirrored1, mirrored2}));
            flushQueue();
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto occs = core->playlistOccurrences(plCoreId.toStdString());
                QVERIFY(occs && occs->size() == 2);
                const auto *d1 = md::member(occs->at(0).body, "display");
                const auto *d2 = md::member(occs->at(1).body, "display");
                QVERIFY(d1 && d2);
                QCOMPARE(QString::fromStdString(std::string(md::textMember(*d1, "title"))), u"My edited title"_s);
                const auto *dur1 = md::get<std::uint64_t>(md::member(*d1, "duration_ms"));
                QCOMPARE(dur1 ? *dur1 : 0, std::uint64_t{233000});
                const auto *dur2 = md::get<std::uint64_t>(md::member(*d2, "duration_ms"));
                QCOMPARE(dur2 ? *dur2 : 0, std::uint64_t{111000});
            }
        }

        // 2. Legacy playlist mirror: preserves user-edited snapshots and non-zero duration,
        //    fills empty duration, and refreshes a previously extension-filled duration.
        {
            Database legacyDb(u"edited-legacy-lib"_s);
            QVERIFY(legacyDb.open(stateRoot.filePath(u"edited-legacy-lib.sqlite"_s)));
            PlaylistDatabase legacyPlaylists(u"edited-legacy-pl"_s);
            QVERIFY(legacyPlaylists.open(stateRoot.filePath(u"edited-legacy-pl.sqlite"_s)));
            SettingsStore legacyState(stateRoot.filePath(u"edited-legacy-state.sqlite"_s));
            QVERIFY(legacyState.isOpen());
            QueueSession legacySession(player, legacyDb, legacyPlaylists, legacyState, nullptr, true);

            const qint64 legacyPlId = legacyPlaylists.createPlaylist(u"Edited Legacy"_s);
            QVERIFY(legacyPlId > 0);
            PlaylistItem seed1;
            seed1.trackPath = pubRow.path;
            seed1.titleSnapshot = u"My edited title"_s;
            seed1.artistSnapshot = u"My edited artist"_s;
            seed1.albumSnapshot = u"My edited album"_s;
            seed1.durationMs = 0;
            seed1.status = PlaylistItemStatus::Matched;
            const qint64 id1 = legacyPlaylists.addItem(legacyPlId, seed1);
            QVERIFY(id1 > 0);

            const QString path2 = MediaRef{extId, u"EditedKeepLegacy2"_s}.toUri();
            PlaylistItem seed2;
            seed2.trackPath = path2;
            seed2.titleSnapshot = u"My second edited title"_s;
            seed2.artistSnapshot = u"My second edited artist"_s;
            seed2.albumSnapshot = u"My second edited album"_s;
            seed2.durationMs = 111000;
            seed2.status = PlaylistItemStatus::Matched;
            const qint64 id2 = legacyPlaylists.addItem(legacyPlId, seed2);
            QVERIFY(id2 > 0);

            Track playing2 = playingPub;
            playing2.path = path2;
            legacySession.setQueueIdentity(u"legacy-edited-q"_s, u"playlist"_s, legacyPlId, u"Edited Legacy"_s);
            QVERIFY(legacySession.applyTracksToBackingPlaylist({playingPub, playing2}));
            auto afterItems = legacyPlaylists.items(legacyPlId);
            QCOMPARE(afterItems.size(), 2);
            QCOMPARE(afterItems.at(0).id, id1);
            QCOMPARE(afterItems.at(0).titleSnapshot, u"My edited title"_s);
            QCOMPARE(afterItems.at(0).artistSnapshot, u"My edited artist"_s);
            QCOMPARE(afterItems.at(0).albumSnapshot, u"My edited album"_s);
            QCOMPARE(afterItems.at(0).durationMs, qint64{222000});
            QCOMPARE(afterItems.at(1).id, id2);
            QCOMPARE(afterItems.at(1).titleSnapshot, u"My second edited title"_s);
            QCOMPARE(afterItems.at(1).artistSnapshot, u"My second edited artist"_s);
            QCOMPARE(afterItems.at(1).albumSnapshot, u"My second edited album"_s);
            QCOMPARE(afterItems.at(1).durationMs, qint64{111000});

            Track refreshed1 = playingPub;
            refreshed1.title = u"Account Updated Title"_s;
            refreshed1.durationMs = 233000;
            Track refreshed2 = playing2;
            refreshed2.durationMs = 233000;
            QVERIFY(legacySession.applyTracksToBackingPlaylist({refreshed1, refreshed2}));
            afterItems = legacyPlaylists.items(legacyPlId);
            QCOMPARE(afterItems.at(0).titleSnapshot, u"My edited title"_s);
            QCOMPARE(afterItems.at(0).durationMs, qint64{233000});
            QCOMPARE(afterItems.at(1).durationMs, qint64{111000});
        }

        // 3. LocalCatalogue::playlistInput (!isNew && !replaceMatch): never overwrites non-empty
        //    user-edited display fields, fills empty fields, and refreshes fields matching the
        //    previously extension-supplied display.
        {
            auto makeBody = [](const std::string &title, const std::string &artist,
                               const std::string &album, std::uint64_t dur) {
                auto body = md::object();
                auto disp = md::object();
                md::setMember(disp, "title", md::stringValue(title));
                md::setMember(disp, "artist", md::stringValue(artist));
                md::setMember(disp, "album", md::stringValue(album));
                md::setMember(disp, "duration_ms", md::Value{dur});
                md::setMember(body, "display", std::move(disp));
                md::setMember(body, "recording", md::stringValue("recording_01H00000000000000000000001"));
                md::setMember(body, "status", md::stringValue("resolved"));
                const auto bytes = md::encodeRecord(body);
                return QByteArray(reinterpret_cast<const char *>(bytes.data()),
                                  static_cast<qsizetype>(bytes.size()));
            };

            // (a) All four user-edited -> all four preserved.
            PlaylistItem allEdited;
            allEdited.trackPath = pubRow.path;
            allEdited.coreBody = makeBody("My edited title", "My edited artist", "My edited album", 111000);
            allEdited.titleSnapshot = filledTitle;
            allEdited.artistSnapshot = filledArtist;
            allEdited.albumSnapshot = filledAlbum;
            allEdited.durationMs = 222000;
            const auto outAll = LocalCatalogue::playlistInput(allEdited, false, false);
            const auto outAllBody = md::decodeRecord(outAll.body);
            const auto *dAll = md::member(outAllBody, "display");
            QVERIFY(dAll);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dAll, "title"))), u"My edited title"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dAll, "artist"))), u"My edited artist"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dAll, "album"))), u"My edited album"_s);
            const auto *durAll = md::get<std::uint64_t>(md::member(*dAll, "duration_ms"));
            QCOMPARE(durAll ? *durAll : 0, std::uint64_t{111000});

            // (b) Partial user edit: title/album preserved, empty artist/duration filled.
            PlaylistItem partialEdited = allEdited;
            partialEdited.coreBody = makeBody("My edited title", "", "My edited album", 0);
            const auto outPartial = LocalCatalogue::playlistInput(partialEdited, false, false);
            const auto outPartialBody = md::decodeRecord(outPartial.body);
            const auto *dPartial = md::member(outPartialBody, "display");
            QVERIFY(dPartial);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dPartial, "title"))), u"My edited title"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dPartial, "artist"))), filledArtist);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dPartial, "album"))), u"My edited album"_s);
            const auto *durPartial = md::get<std::uint64_t>(md::member(*dPartial, "duration_ms"));
            QCOMPARE(durPartial ? *durPartial : 0, std::uint64_t{222000});

            // (c) Stored equals previously extension-supplied display -> refreshed cleanly.
            PlaylistItem extSupplied;
            extSupplied.trackPath = pubRow.path;
            extSupplied.coreBody = makeBody("Old Ext Title", "Old Ext Artist", "Old Ext Album", 180000);
            extSupplied.extensionSuppliedDisplay = {
                u"Old Ext Title"_s, u"Old Ext Artist"_s, u"Old Ext Album"_s, qint64{180000}
            };
            extSupplied.titleSnapshot = u"New Ext Title"_s;
            extSupplied.artistSnapshot = u"New Ext Artist"_s;
            extSupplied.albumSnapshot = u"New Ext Album"_s;
            extSupplied.durationMs = 195000;
            const auto outSupplied = LocalCatalogue::playlistInput(extSupplied, false, false);
            const auto outSuppliedBody = md::decodeRecord(outSupplied.body);
            const auto *dSupplied = md::member(outSuppliedBody, "display");
            QVERIFY(dSupplied);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dSupplied, "title"))), u"New Ext Title"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dSupplied, "artist"))), u"New Ext Artist"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*dSupplied, "album"))), u"New Ext Album"_s);
            const auto *durSupplied = md::get<std::uint64_t>(md::member(*dSupplied, "duration_ms"));
            QCOMPARE(durSupplied ? *durSupplied : 0, std::uint64_t{195000});
        }

        // 4. Queue occurrence save: restored queueOccurrenceBody with user-edited display
        //    preserves edited title/artist/album while filling empty duration.
        {
            Track editedSeed = pubRow;
            editedSeed.title = u"My edited title"_s;
            editedSeed.artistName = u"My edited artist"_s;
            editedSeed.albumTitle = u"My edited album"_s;
            editedSeed.durationMs = 0;
            const auto editedSnap = QueueSession::snapshotTrackToJson(editedSeed, true, true);
            Track queued = playingPub;
            queued.queueOccurrenceBody = QueueSession::snapshotTrackFromJson(editedSnap).queueOccurrenceBody;
            QVERIFY(!queued.queueOccurrenceBody.isEmpty());
            player.resetQueue({queued});
            qs->saveQueueState();
            flushQueue();
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto cur = core->currentQueue();
            QVERIFY(cur && *cur && (*cur)->occurrences.size() == 1);
            const auto *disp = md::member((*cur)->occurrences.front().body, "display");
            QVERIFY(disp);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "title"))), u"My edited title"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "artist"))), u"My edited artist"_s);
            QCOMPARE(QString::fromStdString(std::string(md::textMember(*disp, "album"))), u"My edited album"_s);
            const auto *dur = md::get<std::uint64_t>(md::member(*disp, "duration_ms"));
            QCOMPARE(dur ? *dur : 0, std::uint64_t{222000});
        }
    }

    void ytmApprovedWireSeparatesDeliveryAndSubject()
    {
        // 1. Wire decode validation: listing placement, item compatibility, playability states,
        //    scope inheritance, listing.identifiers sorting, optional credit.artist, and disc_number bounds.
        {
            const Browse browseQuery{u"home"_s, {}};
            const auto decodeOne = [&](QJsonObject item) {
                return Wire::decode(QJsonObject{{u"items"_s, QJsonArray{std::move(item)}}, {u"next"_s, QJsonValue::Null}}, browseQuery);
            };
            const auto baseTrack = [&]() {
                return QJsonObject{
                    {u"ref"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"key"_s, u"dQw4w9WgXcQ"_s}}},
                    {u"subject_kind"_s, u"recording"_s},
                    {u"scope"_s, u"public"_s},
                    {u"listing"_s, QJsonObject{
                        {u"service"_s, u"youtube-music"_s}, {u"item"_s, u"video"_s}, {u"key"_s, u"dQw4w9WgXcQ"_s},
                        {u"form"_s, u"audio-track"_s},
                        {u"identifiers"_s, QJsonArray{u"youtube/video:dQw4w9WgXcQ"_s}},
                    }},
                    {u"fields"_s, QJsonObject{{u"title"_s, u"Never Gonna Give You Up"_s}}},
                };
            };

            // Omitted listing.scope inherits item scope; omitted playable -> Unknown (still deliverable).
            {
                const auto dec = decodeOne(baseTrack());
                QVERIFY(dec.has_value());
                const auto &it = std::get<Page>(dec->content).items.first();
                QVERIFY(it.listing.has_value());
                QCOMPARE(it.listing->source.reportedScope, ReportedScope::Public);
                QCOMPARE(it.playability(), Playability::Unknown);
                QVERIFY(it.isDeliverable());
            }
            // Explicit playable: null -> Unknown (deliverable); playable: false -> Unplayable (not deliverable).
            {
                auto tNull = baseTrack();
                auto l = tNull.value(u"listing"_s).toObject();
                l.insert(u"playable"_s, QJsonValue::Null);
                tNull.insert(u"listing"_s, l);
                const auto dec = decodeOne(tNull);
                QVERIFY(dec.has_value());
                const auto &it = std::get<Page>(dec->content).items.first();
                QCOMPARE(it.playability(), Playability::Unknown);
                QVERIFY(it.isDeliverable());
            }
            {
                auto tFalse = baseTrack();
                auto l = tFalse.value(u"listing"_s).toObject();
                l.insert(u"playable"_s, false);
                tFalse.insert(u"listing"_s, l);
                const auto dec = decodeOne(tFalse);
                QVERIFY(dec.has_value());
                const auto &it = std::get<Page>(dec->content).items.first();
                QCOMPARE(it.playability(), Playability::Unplayable);
                QVERIFY(!it.isDeliverable());
            }
            // Invalid listing.playable type rejected.
            {
                auto bad = baseTrack();
                auto l = bad.value(u"listing"_s).toObject();
                l.insert(u"playable"_s, u"true"_s);
                bad.insert(u"listing"_s, l);
                QVERIFY(!decodeOne(bad).has_value());
            }
            // Listing on non-track subject (release, artist, playlist) rejected.
            for (const auto &[kindStr, itemTok] : std::array<std::pair<QString, QString>, 3>{
                     {{u"release"_s, u"album"_s}, {u"artist"_s, u"channel"_s}, {u"playlist"_s, u"playlist"_s}}}) {
                QJsonObject bad{
                    {u"ref"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, itemTok}, {u"key"_s, u"k1"_s}}},
                    {u"subject_kind"_s, kindStr},
                    {u"listing"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"video"_s}, {u"key"_s, u"k1"_s}}},
                    {u"fields"_s, QJsonObject{}},
                };
                QVERIFY(!decodeOne(bad).has_value());
            }
            // Standard non-track listing.item (album, artist, release-group) rejected.
            for (const QString &badItem : {u"album"_s, u"artist"_s, u"release-group"_s, u"playlist"_s}) {
                auto bad = baseTrack();
                auto l = bad.value(u"listing"_s).toObject();
                l.insert(u"item"_s, badItem);
                bad.insert(u"listing"_s, l);
                QVERIFY(!decodeOne(bad).has_value());
            }
            // Unsorted listing.identifiers rejected.
            {
                auto bad = baseTrack();
                auto l = bad.value(u"listing"_s).toObject();
                l.insert(u"identifiers"_s, QJsonArray{u"youtube/video:zzzzzzzzzzz"_s, u"youtube/video:aaaaaaaaaaa"_s});
                bad.insert(u"listing"_s, l);
                QVERIFY(!decodeOne(bad).has_value());
            }
            // disc_number bounds: 1 and 999 accepted; 0, -1, 1000, 1.5, "1" rejected.
            for (const int okDisc : {1, 999}) {
                auto t = baseTrack();
                t.insert(u"disc_number"_s, okDisc);
                const auto dec = decodeOne(t);
                QVERIFY(dec.has_value());
                QCOMPARE(std::get<Page>(dec->content).items.first().discNumber, std::optional<int>(okDisc));
            }
            for (const QJsonValue &badDisc : {QJsonValue(0), QJsonValue(-1), QJsonValue(1000), QJsonValue(1.5), QJsonValue(u"1"_s)}) {
                auto t = baseTrack();
                t.insert(u"disc_number"_s, badDisc);
                QVERIFY(!decodeOne(t).has_value());
            }
            // Optional credit.artist accepted; empty credit.name rejected.
            {
                auto t = baseTrack();
                auto f = t.value(u"fields"_s).toObject();
                f.insert(u"credits"_s, QJsonArray{QJsonObject{{u"name"_s, u"Session Vocalist"_s}}});
                t.insert(u"fields"_s, f);
                const auto dec = decodeOne(t);
                QVERIFY(dec.has_value());
                const auto &cr = std::get<QVector<Credit>>(std::get<Page>(dec->content).items.first().fields.credits);
                QCOMPARE(cr.size(), 1);
                QVERIFY(!cr.first().artist.has_value());
                QCOMPARE(cr.first().name, u"Session Vocalist"_s);

                f.insert(u"credits"_s, QJsonArray{QJsonObject{{u"name"_s, u""_s}}});
                t.insert(u"fields"_s, f);
                QVERIFY(!decodeOne(t).has_value());
            }
        }

        // 2. Real ExtensionHost + Core admission + replay of non-listing receipt + degraded error pass-through + mdcheck.
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.ytm.wire"_s;
        const QString helperPath = stateRoot.filePath(u"ytm_wire_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.ytm.wire", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-ytm", "name": "YTM"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            dest = p.get("destination", "")
            if dest == "degraded-dest":
                emit({"type": "reply", "id": rid, "error": {**binding, "code": "degraded"}})
                continue
            items = [
                # 0: ATV public song, omitted playable, linked + unlinked + account-linked credits, like_status.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
                    "subject_kind": "recording", "scope": "public",
                    "supplier": "Sony Music Entertainment",
                    "listing": {"service": "youtube-music", "item": "video", "key": "dQw4w9WgXcQ",
                                "scope": "public", "form": "audio-track",
                                "identifiers": ["youtube/video:dQw4w9WgXcQ"]},
                    "fields": {
                        "title": "Never Gonna Give You Up", "duration_ms": 213000, "released": "1987",
                        "credits": [
                            {"artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
                             "name": "Rick Astley", "join": " feat. "},
                            {"name": "Session Vocalist", "join": " & "},
                            {"artist": {"service": "youtube", "item": "channel", "key": "opaque-acct-artist", "scope": "account"},
                             "name": "Opaque Guest"},
                        ],
                        "identifiers": ["isrc:GBARL9300135"],
                    },
                    "release": {"title": "Whenever You Need Somebody",
                                "ref": {"service": "youtube-music", "item": "album", "key": "MPREb_abc12345678"}},
                    "track_number": 1, "like_status": "like",
                },
                # 1: Greyed-out track (explicit playable: false).
                {
                    "ref": {"service": "youtube", "item": "video", "key": "GreyVid0001"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "GreyVid0001",
                                "scope": "public", "playable": False,
                                "identifiers": ["youtube/video:GreyVid0001"]},
                    "fields": {"title": "Greyed Track"},
                },
                # 2: Public MPREb_ album (no listing).
                {
                    "ref": {"service": "youtube-music", "item": "album", "key": "MPREb_abc12345678"},
                    "subject_kind": "release", "scope": "public",
                    "fields": {
                        "title": "Whenever You Need Somebody", "released": "1987",
                        "credits": [{"artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
                                     "name": "Rick Astley"}],
                        "identifiers": ["youtube-music/album:MPREb_abc12345678"],
                    },
                },
                # 3: Public UC artist (no listing).
                {
                    "ref": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
                    "subject_kind": "artist", "scope": "public",
                    "fields": {"name": "Rick Astley", "identifiers": ["youtube/channel:UCuAXFkgsw1L7xaCfnd5JJOw"]},
                },
                # 4: Public subject with private delivery path (listing.scope: account).
                {
                    "ref": {"service": "youtube", "item": "video", "key": "PrivDeliv01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PrivDeliv01", "scope": "account"},
                    "fields": {"title": "Private Delivery Public Song"},
                },
                # 5: Song with omitted title/name (empty fields) and unknown form.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "NoTitle0001"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "NoTitle0001",
                                "scope": "public", "identifiers": ["youtube/video:NoTitle0001"]},
                    "fields": {},
                },
                # 6: Account-scoped opaque album ref (no listing).
                {
                    "ref": {"service": "youtube-music", "item": "album", "key": "FEmusic_library_privately_owned_release_1"},
                    "subject_kind": "release", "scope": "account",
                    "fields": {"title": "Uploaded Album"},
                },
            ]
            pres = {"pm_version": 1, "components": [
                {"type": "list", "rows": [0, 1, 2, 3, 4, 5, 6]},
                {"type": "action", "action": "play-now", "label": "Play ATV", "subject": {"row": 0}},
                {"type": "action", "action": "play-now", "label": "Play Grey", "subject": {"row": 1}},
            ]}
            emit({"type": "reply", "id": rid, "result": {**binding, "items": items, "next": None, "presentation": pres}})
        elif m == "catalogue.detail":
            ref = p.get("ref") or {}
            key = ref.get("key", "")
            if key.startswith("batch:"):
                wrapper = {
                    "ref": ref, "subject_kind": "recording", "scope": "account",
                    "listing": {"service": "youtube-music", "item": "video", "key": key, "scope": "account"},
                    "fields": {},
                }
                children = [
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "BatchPub001"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "BatchPub001",
                                    "scope": "public", "form": "official-video",
                                    "identifiers": ["youtube/video:BatchPub001"]},
                        "fields": {"title": "Batch Public Child"},
                    },
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "short10chr"},
                        "subject_kind": "recording", "scope": "account",
                        "listing": {"service": "youtube-music", "item": "video", "key": "short10chr", "scope": "account"},
                        "fields": {"title": "Batch Account Child"},
                    },
                ]
                emit({"type": "reply", "id": rid, "result": {**binding, "item": wrapper, "items": children, "next": None}})
            else:
                # Noncanonical detail echo downgraded to account with stripped identifiers.
                emit({"type": "reply", "id": rid, "result": {**binding, "item": {
                    "ref": ref, "subject_kind": "recording", "scope": "account",
                    "listing": {"service": "youtube-music", "item": "video", "key": key, "scope": "account"},
                    "fields": {"title": "Downgraded Echo"},
                }, "items": [], "next": None}})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"YTM Wire"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"release"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"album"_s}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
                }},
                {u"destinations"_s, QJsonArray{
                    QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}},
                    QJsonObject{{u"id"_s, u"degraded-dest"_s}, {u"label"_s, u"Degraded"_s}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        // ExtensionProcess passes "degraded" through on catalogue methods.
        {
            RouteReplies deg(host);
            host.openCatalogueRoute(deg.route, deg.next(), extId, u"degraded-dest"_s);
            QVERIFY(QTest::qWaitFor([&] { return deg.reply.has_value(); }));
            QVERIFY(!deg.reply->ok());
            QCOMPARE(deg.reply->error.code, u"degraded"_s);
        }

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        const auto &pageItems = route.page().items;
        QCOMPARE(pageItems.size(), 7);
        const auto session = route.reply->value->session;

        // Omitted playable (row 0) is deliverable & accepted by checkedCatalogueAction; playable:false (row 1) is refused.
        QVERIFY(host.checkedCatalogueAction({route.route, route.serial, false, session, 1, pageItems[0].source.ref, 0}).has_value());
        QVERIFY(!host.checkedCatalogueAction({route.route, route.serial, false, session, 2, pageItems[1].source.ref, 0}).has_value());

        // Shared Track projection uses delivering listing key & excludes account-only facts on public tracks.
        const auto routing = host.serviceRouting();
        const auto projAtv = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[0], true);
        QVERIFY(projAtv.has_value());
        QCOMPARE(projAtv->path, (MediaRef{extId, u"dQw4w9WgXcQ"_s}.toUri()));
        QVERIFY(projAtv->extensionListing.has_value() && !projAtv->extensionListing->accountScoped);
        QCOMPARE(projAtv->extensionListing->service, u"youtube-music"_s);
        QCOMPARE(projAtv->extensionListing->key, u"dQw4w9WgXcQ"_s);
        QVERIFY(projAtv->extensionConnectionId.isEmpty());
        QCOMPARE(projAtv->isrc, u"GBARL9300135"_s);
        QCOMPARE(projAtv->extensionArtistKey, u"UCuAXFkgsw1L7xaCfnd5JJOw"_s);
        QVERIFY(!projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[1], true).has_value());

        // Public subject with private delivery path stays account-pinned in Track projection.
        const auto projPrivDeliv = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[4], true);
        QVERIFY(projPrivDeliv.has_value());
        QVERIFY(!projPrivDeliv->extensionListing.has_value());
        QCOMPARE(projPrivDeliv->extensionConnectionId, session.connection.id);

        // Admit ATV song (row 0), greyed song (row 1), album (row 2), artist (row 3), private-delivery song (row 4),
        // titleless song (row 5), opaque account album (row 6).
        const auto admAtv = admitCatalogueSync(client, route.select(0));
        QVERIFY2(admAtv && admAtv->observation, admAtv ? "" : admAtv.error().detail.c_str());
        QVERIFY(!admAtv->observation->listing.empty());
        QCOMPARE(admAtv->observation->artists.size(), 3U); // 1 public linked + 2 local credit slots (unlinked + account-linked)

        const auto admGrey = admitCatalogueSync(client, route.select(1));
        QVERIFY(admGrey && admGrey->observation);

        const QUuid albumAct = QUuid::createUuid();
        const auto admAlbum = admitCatalogueSync(client, route.select(2), albumAct);
        QVERIFY(admAlbum && admAlbum->observation);
        QVERIFY(admAlbum->observation->listing.empty()); // No synthetic listing on Release!
        // Replay of non-listing receipt succeeds identically.
        const auto admAlbumReplay = admitCatalogueSync(client, route.select(2), albumAct);
        QVERIFY(admAlbumReplay && admAlbumReplay->replayed && admAlbumReplay->observation == admAlbum->observation);
        QVERIFY(admAlbumReplay->observation->listing.empty());

        const auto admArtist = admitCatalogueSync(client, route.select(3));
        QVERIFY(admArtist && admArtist->observation && admArtist->observation->listing.empty());

        const auto admPrivDeliv = admitCatalogueSync(client, route.select(4));
        QVERIFY(admPrivDeliv && admPrivDeliv->observation && !admPrivDeliv->observation->listing.empty());

        const auto admNoTitle = admitCatalogueSync(client, route.select(5));
        QVERIFY(admNoTitle && admNoTitle->observation);

        const auto admAcctAlbum = admitCatalogueSync(client, route.select(6));
        QVERIFY(admAcctAlbum && admAcctAlbum->observation && admAcctAlbum->observation->listing.empty());

        // Batch wrapper detail: wrapper refused as BrowseOnly; children admit with intact public vs account fence.
        host.queryCatalogueRoute(route.route, route.next(), Detail{{u"youtube"_s, u"video"_s, u"batch:BatchPub001"_s}, SubjectKind::Recording});
        QVERIFY(route.ready());
        const auto wrapPrep = host.prepareCatalogueObservation(route.select({}));
        QVERIFY(!wrapPrep && wrapPrep.error().code == ObservationError::BrowseOnly);
        QCOMPARE(route.reply->value->detailItems.size(), 2);
        const auto admBatchPub = admitCatalogueSync(client, route.selectDetailChild(0));
        QVERIFY(admBatchPub && admBatchPub->observation);
        const auto admBatchAcct = admitCatalogueSync(client, route.selectDetailChild(1));
        QVERIFY(admBatchAcct && admBatchAcct->observation);

        // Noncanonical detail echo stays account-scoped.
        host.queryCatalogueRoute(route.route, route.next(), Detail{{u"youtube"_s, u"video"_s, u"noncanon-key"_s}, SubjectKind::Recording});
        QVERIFY(route.ready());
        const auto admEcho = admitCatalogueSync(client, route.select({}));
        QVERIFY(admEcho && admEcho->observation);

        // Verify Core contents directly.
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            // ATV song: public catalogue-metadata/1 with attribution.ref, no like_status, no opaque account artist key,
            // accepted listing-of, candidate identified-by on listing + recording + linked artist.
            const auto atvEv = core->evidenceFor(admAtv->observation->subject, "catalogue-metadata/1", 5);
            QVERIFY(atvEv && atvEv->size() == 1);
            const auto atvBody = md::decodeRecord(atvEv->front().body);
            const auto atvTwin = md::dumpTwinRecord(atvEv->front().body);
            QVERIFY(!atvTwin.contains("opaque-acct-artist") && !atvTwin.contains("like_status"));
            QCOMPARE(md::textMember(*md::member(atvBody, "attribution"), "ref"), admAtv->observation->listing);
            const auto loHead = core->linkHeads({admAtv->observation->listing, "listing-of", domain::EntityTarget{admAtv->observation->subject}});
            QVERIFY(loHead && loHead->state == domain::LinkState::Accepted);
            const auto lstIdHead = core->linkHeads({admAtv->observation->listing, "identified-by", domain::LiteralTarget{"youtube/video:dQw4w9WgXcQ"}});
            QVERIFY(lstIdHead && lstIdHead->state == domain::LinkState::Candidate);
            const auto isrcHead = core->linkHeads({admAtv->observation->subject, "identified-by", domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(isrcHead && isrcHead->state == domain::LinkState::Candidate);
            const auto artIdHead = core->linkHeads({admArtist->observation->subject, "identified-by", domain::LiteralTarget{"youtube/channel:UCuAXFkgsw1L7xaCfnd5JJOw"}});
            QVERIFY(artIdHead && artIdHead->state == domain::LinkState::Candidate);
            // Public album: catalogue-metadata/1 has NO attribution.ref and has candidate identified-by.
            const auto albEv = core->evidenceFor(admAlbum->observation->subject, "catalogue-metadata/1", 5);
            QVERIFY(albEv && albEv->size() == 1);
            const auto albBody = md::decodeRecord(albEv->front().body);
            QVERIFY(!md::member(*md::member(albBody, "attribution"), "ref"));
            const auto albIdHead = core->linkHeads({admAlbum->observation->subject, "identified-by", domain::LiteralTarget{"youtube-music/album:MPREb_abc12345678"}});
            QVERIFY(albIdHead && albIdHead->state == domain::LinkState::Candidate);
            // Public subject with private delivery path: catalogue-metadata/1 omits attribution.ref; listing is scope=account.
            const auto pdEv = core->evidenceFor(admPrivDeliv->observation->subject, "catalogue-metadata/1", 5);
            QVERIFY(pdEv && pdEv->size() == 1);
            const auto pdBody = md::decodeRecord(pdEv->front().body);
            QVERIFY(!md::member(*md::member(pdBody, "attribution"), "ref"));
            const auto pdLst = core->find(admPrivDeliv->observation->listing);
            QVERIFY(pdLst && *pdLst);
            QCOMPARE(md::textMember(md::decodeRecord((*pdLst)->body), "scope"), "account");
            // Batch wrapper never landed in ops_observation_identity; account child stayed scope=1, public child scope=0.
            QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity WHERE opaque_key LIKE 'batch:%'"_s), u"0"_s);
            QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='BatchPub001'"_s), u"2"_s);
            QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='short10chr'"_s), u"0"_s);
            QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='noncanon-key'"_s), u"0"_s);
        }

        QVERIFY(runtime.shutdown());
        QString mdErr;
        QVERIFY2(exportCoreRecordsAndVerifyMdcheck(corePath->filePath(), stateRoot.filePath(u"ytm-wire.mlb"_s), &mdErr),
                 qPrintable(mdErr));
    }

    // Boots an isolated RuntimeFixture, Qobuz-shaped helper, Core admission, Rate/Prefer action, and optional mdcheck lint (~1-2s).
    void qobuzStandaloneTrackAdmitsAndLints()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.qobuz.wire"_s;
        const QString helperPath = stateRoot.filePath(u"qobuz_wire_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.qobuz.wire", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-qobuz", "name": "Qobuz"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        if msg.get("method") == "catalogue.page":
            item = {
                "ref": {"service": "qobuz", "item": "track", "key": "123456789"},
                "subject_kind": "track",
                "scope": "public",
                "supplier": "Sony Music",
                "listing": {
                    "service": "qobuz", "item": "track", "key": "123456789",
                    "scope": "public", "playable": True, "form": "audio-track",
                    "quality": [
                        {"codec": "flac", "bit_depth": 24, "sample_rate_hz": 192000, "channels": 2},
                        {"codec": "mp3", "sample_rate_hz": 44100, "channels": 2, "bitrate_kbps": 320},
                    ],
                },
                "fields": {
                    "title": "Never Gonna Give You Up",
                    "version": "2022 Remaster",
                    "duration_ms": 213500,
                    "released": "2022-05-20",
                    "original_released": "1987-11-16",
                    "medium_format": "Digital Media",
                    "labels": ["BMG Rights Management"],
                    "explicit": False,
                    "copyright": "(P) 2022 BMG",
                    "credits": [{"artist": {"service": "qobuz", "item": "artist", "key": "654321"}, "name": "Rick Astley"}],
                    "contributors": [{"name": "Mike Stock", "roles": [{"role": "composer", "text": "Composer"},
                                                                      {"role": "producer", "text": "Producer"}]}],
                    "identifiers": ["isrc:GBARL9300135", "qobuz/track:123456789"],
                },
                "release": {
                    "title": "Whenever You Need Somebody (Deluxe)",
                    "ref": {"service": "qobuz", "item": "album", "key": "0825646910328"},
                },
                "disc_number": 2,
                "track_number": 1,
            }
            pres = {"pm_version": 1, "components": [
                {"type": "list", "rows": [0]},
                {"type": "action", "action": "rate", "label": "Rate 80", "value": 80, "subject": {"row": 0}},
                {"type": "action", "action": "prefer", "label": "Like", "value": "like", "subject": {"row": 0}},
            ]}
            emit({"type": "reply", "id": rid, "result": {**binding, "items": [item], "next": None, "presentation": pres}})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Qobuz Wire"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"qobuz"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"track"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
                    {u"release"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"album"_s}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"artist"_s}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        const auto &item = route.page().items.first();
        QCOMPARE(item.kind, SubjectKind::Track);
        QCOMPARE(item.discNumber, std::optional<int>(2));
        QCOMPARE(item.trackNumber, std::optional<int>(1));

        // Shared Track projection carries discNumber, ISRC, and directly registered public listing.
        const auto projected = projectTrackFromItem(extId, route.reply->value->session.connection.id,
                                                    host.serviceRouting().get(), item, true);
        QVERIFY(projected.has_value());
        QCOMPARE(projected->discNumber, 2);
        QCOMPARE(projected->trackNumber, 1);
        QCOMPARE(projected->isrc, u"GBARL9300135"_s);
        QVERIFY(projected->extensionListing.has_value() && !projected->extensionListing->accountScoped);
        QCOMPARE(projected->extensionListing->service, u"qobuz"_s);
        QCOMPARE(projected->extensionListing->key, u"123456789"_s);
        QCOMPARE(projected->extensionArtistKey, u"654321"_s);
        QCOMPARE(projected->extensionAlbumKey, u"0825646910328"_s);

        // PlayerCore::mergeExtensionTrackMetadata merges discNumber onto queued Track.
        Track queued;
        queued.path = projected->path;
        queued.extensionListing = projected->extensionListing;
        app.player()->resetQueue({queued});
        QVERIFY(app.player()->mergeExtensionTrackMetadata({*projected}));
        QCOMPARE(app.player()->queue().first().discNumber, 2);

        // Standalone Track admits as Recording + Listing (Q6).
        const auto admitted = admitCatalogueSync(client, route.select(0));
        QVERIFY2(admitted && admitted->observation, admitted ? "" : admitted.error().detail.c_str());
        const auto &obs = *admitted->observation;
        QVERIFY(QString::fromStdString(obs.subject).startsWith(u"recording_"_s));
        QVERIFY(QString::fromStdString(obs.listing).startsWith(u"listing_"_s));
        QCOMPARE(obs.artists.size(), 1U);

        // Rate and Prefer catalogue actions work on SubjectKind::Track.
        {
            std::optional<QJsonObject> rateReply;
            app.submitCatalogueAction({route.route, route.serial, false, route.reply->value->session,
                                       1, item.source.ref, app.player()->queueRevision()}, {},
                                      [&](QJsonObject r) { rateReply = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return rateReply.has_value(); }));
            QVERIFY2(!rateReply->contains(u"error"_s), qPrintable(QJsonDocument(*rateReply).toJson(QJsonDocument::Compact)));
        }

        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto evs = core->evidenceFor(obs.subject, "catalogue-metadata/1", 5);
            QVERIFY(evs && evs->size() == 1);
            const auto evBody = md::decodeRecord(evs->front().body);
            const auto *val = md::member(evBody, "value");
            const auto *fields = md::member(*val, "fields");
            QVERIFY(val && fields);
            // Track-only medium_format stripped; stated qobuz/track retained in fields.identifiers.
            QVERIFY(!md::member(*fields, "medium_format"));
            const auto *ids = md::get<md::Value::Array>(md::member(*fields, "identifiers"));
            QVERIFY(ids && ids->size() == 2);
            QCOMPARE(md::text(&ids->at(0)), "isrc:GBARL9300135");
            QCOMPARE(md::text(&ids->at(1)), "qobuz/track:123456789");
            QCOMPARE(md::textMember(*val, "supplier"), "Sony Music");
            QCOMPARE(md::textMember(*md::member(evBody, "attribution"), "key"), "qobuz/track:123456789");
            QCOMPARE(md::textMember(*md::member(evBody, "attribution"), "ref"), obs.listing);

            const auto loHead = core->linkHeads({obs.listing, "listing-of", domain::EntityTarget{obs.subject}});
            QVERIFY(loHead && loHead->state == domain::LinkState::Accepted);
            // Kind-compatible candidate identified-by links only: isrc on recording, qobuz/artist on artist,
            // NO qobuz/track on recording, NO identified-by on listing.
            const auto isrcHead = core->linkHeads({obs.subject, "identified-by", domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(isrcHead && isrcHead->state == domain::LinkState::Candidate);
            const auto trackIdHead = core->linkHeads({obs.subject, "identified-by", domain::LiteralTarget{"qobuz/track:123456789"}});
            QVERIFY(!trackIdHead || trackIdHead->heads.ids.empty());
            const auto artIdHead = core->linkHeads({obs.artists.front(), "identified-by", domain::LiteralTarget{"qobuz/artist:654321"}});
            QVERIFY(artIdHead && artIdHead->state == domain::LinkState::Candidate);
            QCOMPARE(querySqlStr(corePath->filePath(), QStringLiteral(
                "SELECT count(*) FROM link_key lk JOIN identity i ON i.rid=lk.from_rid "
                "WHERE lk.relation='identified-by' AND i.public_id='%1'")
                .arg(QString::fromStdString(obs.listing))), u"0"_s);
        }

        QVERIFY(runtime.shutdown());
        QString mdErr;
        QVERIFY2(exportCoreRecordsAndVerifyMdcheck(corePath->filePath(), stateRoot.filePath(u"qobuz-track.mlb"_s), &mdErr),
                 qPrintable(mdErr));
    }

    // Boots an isolated RuntimeFixture, offline helper, Core admission, and ExtensionCatalogueView menu check (~1-2s).
    void nameOnlyCreditsAreStablePerSlot()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.credits.slots"_s;
        const QString helperPath = stateRoot.filePath(u"credits_slots_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

def make_ytm_song(vid, title, credits, contributors=None):
    fields = {"title": title, "credits": credits}
    if contributors is not None:
        fields["contributors"] = contributors
    return {
        "ref": {"service": "youtube", "item": "video", "key": vid},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": vid,
                    "scope": "public", "form": "audio-track",
                    "identifiers": [f"youtube/video:{vid}"]},
        "fields": fields,
    }

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.credits.slots", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-slots", "name": "Slots"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        emit({"type": "notify", "name": "status",
              "data": {**binding, "capability": "catalogue", "state": "ready"}})
    elif t == "request" and msg.get("method") == "catalogue.page":
        items = [
            make_ytm_song("NorthVid001", "North Track A", [{"name": "North"}],
                          [{"name": "Unlinked Producer", "roles": [{"role": "producer"}]}]),
            make_ytm_song("NorthVid002", "North Track B", [{"name": "North"}]),
            make_ytm_song("DupNorth001", "Duplicate Slot", [{"name": "North", "join": " & "}, {"name": "North"}]),
            make_ytm_song("CjkTrack001", "CJK A", [{"name": "宇多田ヒカル", "join": " × "}, {"name": "米津玄師"}]),
            make_ytm_song("CjkTrack002", "CJK B", [{"name": "宇多田ヒカル"}]),
            make_ytm_song("NavCheck001", "Nav Gating", [
                {"name": "Public Artist", "artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw", "scope": "public"}, "join": ", "},
                {"name": "Account Artist", "artist": {"service": "youtube", "item": "channel", "key": "acct-opaque-chan", "scope": "account"}, "join": ", "},
                {"name": "Name Only Artist"},
            ]),
        ]
        emit({"type": "reply", "id": msg["id"], "result": {**binding, "items": items, "next": None}})
    elif t == "request" and msg.get("method") == "catalogue.detail":
        ref = (msg.get("params") or {}).get("ref") or {}
        emit({"type": "reply", "id": msg["id"], "result": {**binding, "item": {
            "ref": ref, "subject_kind": "artist", "scope": "account", "fields": {"name": "Detail Artist"}}}})
    elif t == "request":
        emit({"type": "reply", "id": msg["id"], "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Credit Slots"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        const auto &items = route.page().items;
        QCOMPARE(items.size(), 6);

        // Two "North" tracks get distinct local artist holdings; repeat observation reuses exact ID.
        const auto northA = admitCatalogueSync(client, route.select(0));
        const auto northB = admitCatalogueSync(client, route.select(1));
        const auto northARepeat = admitCatalogueSync(client, route.select(0));
        QVERIFY(northA && northA->observation && northB && northB->observation && northARepeat && northARepeat->observation);
        QCOMPARE(northA->observation->artists.size(), 1U);
        QCOMPARE(northB->observation->artists.size(), 1U);
        QVERIFY(northA->observation->artists[0] != northB->observation->artists[0]);
        QCOMPARE(northARepeat->observation->artists[0], northA->observation->artists[0]);

        // Duplicate "North" slots on one track get distinct local artists, stable on repeat.
        const auto dup1 = admitCatalogueSync(client, route.select(2));
        const auto dup2 = admitCatalogueSync(client, route.select(2));
        QVERIFY(dup1 && dup1->observation && dup2 && dup2->observation);
        QCOMPARE(dup1->observation->artists.size(), 2U);
        QVERIFY(dup1->observation->artists[0] != dup1->observation->artists[1]);
        QCOMPARE(dup2->observation->artists, dup1->observation->artists);

        // CJK credit slots are distinct across tracks and slots, and stable on repeat.
        const auto cjk1 = admitCatalogueSync(client, route.select(3));
        const auto cjk2 = admitCatalogueSync(client, route.select(4));
        const auto cjk1Repeat = admitCatalogueSync(client, route.select(3));
        QVERIFY(cjk1 && cjk1->observation && cjk2 && cjk2->observation && cjk1Repeat && cjk1Repeat->observation);
        QCOMPARE(cjk1->observation->artists.size(), 2U);
        QCOMPARE(cjk2->observation->artists.size(), 1U);
        QVERIFY(cjk1->observation->artists[0] != cjk1->observation->artists[1]);
        QVERIFY(cjk1->observation->artists[0] != cjk2->observation->artists[0]);
        QCOMPARE(cjk1Repeat->observation->artists, cjk1->observation->artists);

        // Verify local artist holdings carry exact name, zero identified-by, and name-only contributor has no artist key.
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto artA = core->find(northA->observation->artists[0]);
            QVERIFY(artA && *artA);
            QCOMPARE(md::textMember(md::decodeRecord((*artA)->body), "name"), "North");
            const auto artCjk = core->find(cjk1->observation->artists[0]);
            QVERIFY(artCjk && *artCjk);
            QCOMPARE(QString::fromUtf8(md::textMember(md::decodeRecord((*artCjk)->body), "name")), u"宇多田ヒカル"_s);
            QCOMPARE(querySqlStr(corePath->filePath(), QStringLiteral(
                "SELECT count(*) FROM link_key lk JOIN identity i ON i.rid=lk.from_rid "
                "WHERE lk.relation='identified-by' AND i.public_id='%1'")
                .arg(QString::fromStdString(northA->observation->artists[0]))), u"0"_s);
            const auto evA = core->evidenceFor(northA->observation->subject, "catalogue-metadata/1", 5);
            QVERIFY(evA && !evA->empty());
            const auto evBody = md::decodeRecord(evA->front().body);
            const auto *contribs = md::member(*md::member(*md::member(evBody, "value"), "fields"), "contributors");
            QVERIFY(contribs);
            const auto &firstContrib = md::items(contribs).front();
            QCOMPARE(md::textMember(firstContrib, "name"), "Unlinked Producer");
            QVERIFY(!md::member(firstContrib, "artist"));
        }

        // UI "Go to artist" menu gating on credit.artist and scope.
        {
            ExtensionCatalogueView view(&client, nullptr);
            view.m_extension = extId;
            view.m_session = route.reply->value->session;
            view.m_ready = true;
            view.m_route = route.route;

            // Name-only credit item -> NO "Go to artist" menu item.
            QMenu nameOnlyMenu;
            view.appendGoToNavigationActions(&nameOnlyMenu, items[0], false);
            QVERIFY(nameOnlyMenu.actions().isEmpty());

            // Item with 1 public + 1 account-scoped + 1 name-only credit -> submenu with only the 2 linked artists;
            // public navigates unpinned, account-scoped navigates pinned under m_session.connection.id.
            QMenu mixedMenu;
            view.appendGoToNavigationActions(&mixedMenu, items[5], false);
            QAction *goToArtist = nullptr;
            for (QAction *a : mixedMenu.actions()) {
                if (a->text() == u"Go to artist"_s) goToArtist = a;
            }
            QVERIFY(goToArtist && goToArtist->menu());
            const auto subActions = goToArtist->menu()->actions();
            QCOMPARE(subActions.size(), 2);
            QCOMPARE(subActions[0]->text(), u"Public Artist"_s);
            QCOMPARE(subActions[1]->text(), u"Account Artist"_s);

            subActions[0]->trigger();
            QCOMPARE(view.m_detailAccountPin, QString());
            subActions[1]->trigger();
            QCOMPARE(view.m_detailAccountPin, route.reply->value->session.connection.id);

            // Without an active connection pin on a connection-using extension, account-scoped artist is omitted.
            view.m_session.connection = {};
            QMenu noConnMenu;
            view.appendGoToNavigationActions(&noConnMenu, items[5], false);
            QAction *singlePub = nullptr;
            for (QAction *a : noConnMenu.actions()) {
                if (a->text() == u"Go to artist"_s) singlePub = a;
            }
            QVERIFY(singlePub && !singlePub->menu()); // Only the 1 public artist remains.
        }
        QVERIFY(runtime.shutdown());
    }

    // Boots an isolated RuntimeFixture, YTM + Qobuz helpers, and exercises both admission orders + Ruling 5 controls (~1-2s).
    void catalogueAndProvedPlaybackShareIdentityBothOrders()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString wavPath = stateRoot.filePath(u"silence.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }
        const QString ytmId = u"example.conv.ytm"_s;
        const QString qobuzId = u"example.conv.qobuz"_s;
        const QString helperPath = stateRoot.filePath(u"conv_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys

mode = sys.argv[1]
ext_id = sys.argv[2]
wav_uri = pathlib.Path(%1).as_uri()
binding = {}

def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": ext_id, "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": f"acct-{mode}", "name": mode}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            if mode == "ytm":
                items = [
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "ConvYtmOrd1"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "ConvYtmOrd1",
                                    "scope": "public", "form": "audio-track",
                                    "identifiers": ["youtube/video:ConvYtmOrd1"]},
                        "fields": {"title": "YTM Order A", "identifiers": ["isrc:GBARL9300135"]},
                    },
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "ConvYtmOrd2"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "ConvYtmOrd2",
                                    "scope": "public", "form": "audio-track",
                                    "identifiers": ["youtube/video:ConvYtmOrd2"]},
                        "fields": {"title": "YTM Order B", "identifiers": ["isrc:USRC17607839"]},
                    },
                    # Unproved YTM listing (missing Q1 listing.identifiers) must not grant public listing proof.
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "NoProofVid1"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "NoProofVid1",
                                    "scope": "public", "form": "audio-track"},
                        "fields": {"title": "Missing Q1 Listing Identifier"},
                    },
                    # Owning-service spelling convergence items (youtube/video subject alongside youtube-music listing).
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "ConvYtmOwn1"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "ConvYtmOwn1",
                                    "scope": "public", "form": "audio-track",
                                    "identifiers": ["youtube/video:ConvYtmOwn1"]},
                        "fields": {"title": "YTM Owning Service Order A", "identifiers": ["isrc:GBARL9300135"]},
                    },
                    {
                        "ref": {"service": "youtube", "item": "video", "key": "ConvYtmOwn2"},
                        "subject_kind": "recording", "scope": "public",
                        "listing": {"service": "youtube-music", "item": "video", "key": "ConvYtmOwn2",
                                    "scope": "public", "form": "audio-track",
                                    "identifiers": ["youtube/video:ConvYtmOwn2"]},
                        "fields": {"title": "YTM Owning Service Order B", "identifiers": ["isrc:USRC17607839"]},
                    },
                ]
            else:
                items = [
                    {
                        "ref": {"service": "qobuz", "item": "track", "key": "7770001"},
                        "subject_kind": "track", "scope": "public",
                        "listing": {"service": "qobuz", "item": "track", "key": "7770001",
                                    "scope": "public", "playable": True, "form": "audio-track"},
                        "fields": {"title": "Qobuz Order A", "identifiers": ["isrc:GBARL9300135", "qobuz/track:7770001"]},
                    },
                    {
                        "ref": {"service": "qobuz", "item": "track", "key": "7770002"},
                        "subject_kind": "track", "scope": "public",
                        "listing": {"service": "qobuz", "item": "track", "key": "7770002",
                                    "scope": "public", "playable": True, "form": "audio-track"},
                        "fields": {"title": "Qobuz Order B", "identifiers": ["isrc:USRC17607839", "qobuz/track:7770002"]},
                    },
                ]
            emit({"type": "reply", "id": rid, "result": {**binding, "items": items, "next": None}})
        elif m == "media.resolve":
            key = p.get("item", "")
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000,
                           "report_context": {"public": True, "video_id": key}},
                "metadata": {"title": f"Resolved {key}", "artist": "Session Artist",
                             "duration_ms": 180000, "isrc": "GBARL9300135"},
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        const auto writeManifest = [&](const QString &extId, const QString &mode, const QJsonArray &services,
                                       const QJsonObject &serviceItems) {
            const QJsonObject m{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, extId}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"args"_s, QJsonArray{mode, extId}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, services}, {u"service_items"_s, serviceItems},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        writeManifest(ytmId, u"ytm"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}, QJsonObject{
            {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
            {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
        });
        writeManifest(qobuzId, u"qobuz"_s, QJsonArray{u"qobuz"_s}, QJsonObject{
            {u"track"_s, QJsonObject{{u"service"_s, u"qobuz"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
        });

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        for (const QString &extId : {ytmId, qobuzId}) {
            QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
            QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
            QVERIFY(QTest::qWaitFor([&] {
                for (const auto &st : host.extensions()) {
                    if (st.id != extId) continue;
                    return std::ranges::any_of(st.readiness, [](const auto &r) {
                        return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                    });
                }
                return false;
            }));
        }

        const auto admitTrackSync = [&](const Track &t) -> std::optional<std::pair<std::string, std::string>> {
            std::optional<AppCore::LocalFileAdmissionResult> res;
            app.admitExtensionTracks(&app, {t}, [&](AppCore::LocalFileAdmissionResult r) { res = std::move(r); });
            if (!QTest::qWaitFor([&] { return res.has_value(); }) || res->items.size() != 1
                || !res->items.first().track || !res->items.first().track->localCatalogue) {
                return std::nullopt;
            }
            const auto &tr = *res->items.first().track;
            return std::pair{tr.localCatalogue->recording.toStdString(), tr.extensionListingId.toStdString()};
        };

        // --- YTM both orders ---
        RouteReplies ytmRoute(host);
        host.openCatalogueRoute(ytmRoute.route, ytmRoute.next(), ytmId, u"home"_s);
        QVERIFY(ytmRoute.ready());
        const auto ytmSession = ytmRoute.reply->value->session;
        const auto routing = host.serviceRouting();

        // Order A: YTM Catalogue first -> Playback second.
        const auto catYtmA = admitCatalogueSync(client, ytmRoute.select(0));
        QVERIFY(catYtmA && catYtmA->observation);
        const auto trYtmA = projectTrackFromItem(ytmId, ytmSession.connection.id, routing.get(), ytmRoute.page().items[0], true);
        QVERIFY(trYtmA.has_value());
        const auto playYtmA = admitTrackSync(*trYtmA);
        QVERIFY(playYtmA.has_value());
        QCOMPARE(playYtmA->first, catYtmA->observation->subject);
        QCOMPARE(playYtmA->second, catYtmA->observation->listing);

        // Order B: YTM Playback first (with checked catalogue provenance cached, no prior catalogue admission) -> Catalogue second.
        const auto trYtmB = projectTrackFromItem(ytmId, ytmSession.connection.id, routing.get(), ytmRoute.page().items[1], true);
        QVERIFY(trYtmB.has_value());
        const auto playYtmB = admitTrackSync(*trYtmB);
        QVERIFY(playYtmB.has_value());
        const auto catYtmB = admitCatalogueSync(client, ytmRoute.select(1));
        QVERIFY(catYtmB && catYtmB->observation);
        QCOMPARE(catYtmB->observation->subject, playYtmB->first);
        QCOMPARE(catYtmB->observation->listing, playYtmB->second);

        // Unproved YTM listing (missing Q1 listing.identifiers): Track projection stays account-pinned,
        // and playback observation never promotes the listing to public.
        const auto trNoProof = projectTrackFromItem(ytmId, ytmSession.connection.id, routing.get(), ytmRoute.page().items[2], true);
        QVERIFY(trNoProof.has_value());
        QVERIFY(!trNoProof->extensionListing.has_value());
        QCOMPARE(trNoProof->extensionConnectionId, ytmSession.connection.id);
        const auto prepNoProof = host.prepareExtensionTrackObservation(*trNoProof);
        QVERIFY(prepNoProof.has_value());
        QCOMPARE(prepNoProof->selection()->effectiveScope(), ObservationScope::Account);

        // Owning-service spelling (youtube/video) alongside youtube-music delivering listing converges in both orders.
        // Order A: Catalogue first -> Playback carrying owning-service listing spelling ("youtube") second.
        const auto catOwnA = admitCatalogueSync(client, ytmRoute.select(3));
        QVERIFY(catOwnA && catOwnA->observation);
        Track trOwnA;
        trOwnA.path = MediaRef{ytmId, u"ConvYtmOwn1"_s}.toUri();
        trOwnA.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"ConvYtmOwn1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        const auto prepOwnA = host.prepareExtensionTrackObservation(trOwnA);
        QVERIFY(prepOwnA.has_value());
        QCOMPARE(prepOwnA->selection()->effectiveScope(), ObservationScope::Public);
        QCOMPARE(prepOwnA->selection()->subjectIdentity().ref, (Reference{u"youtube"_s, u"video"_s, u"ConvYtmOwn1"_s}));
        QVERIFY(prepOwnA->selection()->listingIdentity().has_value());
        QCOMPARE(prepOwnA->selection()->listingIdentity()->ref, (Reference{u"youtube-music"_s, u"video"_s, u"ConvYtmOwn1"_s}));
        const auto playOwnA = admitTrackSync(trOwnA);
        QVERIFY(playOwnA.has_value());
        QCOMPARE(playOwnA->first, catOwnA->observation->subject);
        QCOMPARE(playOwnA->second, catOwnA->observation->listing);

        // Order B: Playback first carrying owning-service spelling ("youtube") with checked provenance -> Catalogue second.
        Track trOwnB;
        trOwnB.path = MediaRef{ytmId, u"ConvYtmOwn2"_s}.toUri();
        trOwnB.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"ConvYtmOwn2"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        const auto playOwnB = admitTrackSync(trOwnB);
        QVERIFY(playOwnB.has_value());
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto lst = core->find(playOwnB->second);
            QVERIFY(lst && *lst);
            const auto lstBody = md::decodeRecord((*lst)->body);
            QCOMPARE(md::textMember(lstBody, "service"), "youtube-music");
            QCOMPARE(md::textMember(lstBody, "key"), "ConvYtmOwn2");
            QCOMPARE(md::textMember(lstBody, "scope"), "public");
            const auto idHead = core->linkHeads({playOwnB->second, "identified-by", domain::LiteralTarget{"youtube/video:ConvYtmOwn2"}});
            QVERIFY(idHead && idHead->state == domain::LinkState::Candidate);
        }
        const auto catOwnB = admitCatalogueSync(client, ytmRoute.select(4));
        QVERIFY(catOwnB && catOwnB->observation);
        QCOMPARE(catOwnB->observation->subject, playOwnB->first);
        QCOMPARE(catOwnB->observation->listing, playOwnB->second);

        // Owning-service spelling without Q1 listing identifier proof must still stay account-scoped.
        Track trOwnNoProof;
        trOwnNoProof.path = MediaRef{ytmId, u"NoProofVid1"_s}.toUri();
        trOwnNoProof.extensionListing = TrackListingIdentity{
            .service = u"youtube"_s, .key = u"NoProofVid1"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        const auto prepOwnNoProof = host.prepareExtensionTrackObservation(trOwnNoProof);
        QVERIFY(prepOwnNoProof.has_value());
        QCOMPARE(prepOwnNoProof->selection()->effectiveScope(), ObservationScope::Account);

        // --- Qobuz both orders (directly registered tuple, Ruling 5) ---
        // Order B first (BEFORE any Qobuz catalogue browse!): Playback with explicit qobuz/track tuple -> Catalogue second.
        Track qPlayFirst;
        qPlayFirst.path = MediaRef{qobuzId, u"7770002"_s}.toUri();
        qPlayFirst.title = u"Qobuz Order B"_s;
        qPlayFirst.isrc = u"USRC17607839"_s;
        qPlayFirst.extensionListing = TrackListingIdentity{
            .service = u"qobuz"_s, .key = u"7770002"_s,
            .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
        };
        const auto playQobuzB = admitTrackSync(qPlayFirst);
        QVERIFY(playQobuzB.has_value());

        RouteReplies qobuzRoute(host);
        host.openCatalogueRoute(qobuzRoute.route, qobuzRoute.next(), qobuzId, u"home"_s);
        QVERIFY(qobuzRoute.ready());
        const auto qobuzSession = qobuzRoute.reply->value->session;

        const auto catQobuzB = admitCatalogueSync(client, qobuzRoute.select(1));
        QVERIFY(catQobuzB && catQobuzB->observation);
        QCOMPARE(catQobuzB->observation->subject, playQobuzB->first);
        QCOMPARE(catQobuzB->observation->listing, playQobuzB->second);

        // Order A: Qobuz Catalogue first -> Playback second.
        const auto catQobuzA = admitCatalogueSync(client, qobuzRoute.select(0));
        QVERIFY(catQobuzA && catQobuzA->observation);
        const auto trQobuzA = projectTrackFromItem(qobuzId, qobuzSession.connection.id, routing.get(), qobuzRoute.page().items[0], true);
        QVERIFY(trQobuzA.has_value());
        const auto playQobuzA = admitTrackSync(*trQobuzA);
        QVERIFY(playQobuzA.has_value());
        QCOMPARE(playQobuzA->first, catQobuzA->observation->subject);
        QCOMPARE(playQobuzA->second, catQobuzA->observation->listing);

        // --- Ruling 5 Negative Controls ---
        // 1. ISRC alone on unbrowsed YTM track never proves public scope.
        Track isrcOnly;
        isrcOnly.path = MediaRef{ytmId, u"IsrcNeg0001"_s}.toUri();
        isrcOnly.isrc = u"GBARL9300135"_s;
        const auto prepIsrcOnly = host.prepareExtensionTrackObservation(isrcOnly);
        QVERIFY(prepIsrcOnly.has_value());
        QCOMPARE(prepIsrcOnly->selection()->effectiveScope(), ObservationScope::Account);

        // 2. Bare media ref on Qobuz (even with ISRC) never proves public scope.
        Track bareQobuz;
        bareQobuz.path = MediaRef{qobuzId, u"7770003"_s}.toUri();
        bareQobuz.isrc = u"GBARL9300135"_s;
        const auto prepBareQobuz = host.prepareExtensionTrackObservation(bareQobuz);
        QVERIFY(prepBareQobuz.has_value());
        QCOMPARE(prepBareQobuz->selection()->effectiveScope(), ObservationScope::Account);

        // 3. Provider report_context carrying {"public": true, "video_id": ...} during playback never proves public scope.
        Track reportCtxTrack;
        reportCtxTrack.path = MediaRef{ytmId, u"NegCtrl0001"_s}.toUri();
        app.player()->resetQueue({reportCtxTrack});
        app.player()->playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity "
                               "WHERE scope=1 AND opaque_key='NegCtrl0001' AND record_kind='recording'"_s) == u"1"_s;
        }));
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity "
                             "WHERE scope=0 AND opaque_key='NegCtrl0001'"_s), u"0"_s);

        QVERIFY(runtime.shutdown());
    }

    // Packet Probe #1: feeds recorded S1-4 catalogue JSON through real ExtensionHost materialization and mdcheck (~1-2s).
    void s14RecordedCataloguePassesHostMaterializationAndMdcheck()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"org.muzaiten.ytm.recorded"_s;
        const QString helperPath = stateRoot.filePath(u"s14_recorded_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

HOME_ITEMS = [
    # ATV song (omitted playable, form audio-track, linked channel, MPREb_ release, listing.identifiers)
    {
        "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "dQw4w9WgXcQ",
                    "scope": "public", "form": "audio-track",
                    "identifiers": ["youtube/video:dQw4w9WgXcQ"]},
        "fields": {
            "title": "Never Gonna Give You Up", "duration_ms": 213000, "released": "1987",
            "credits": [{"artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
                         "name": "Rick Astley"}],
        },
        "release": {"title": "Whenever You Need Somebody",
                    "ref": {"service": "youtube-music", "item": "album", "key": "MPREb_abc12345678"}},
    },
    # OMV song with unlinked artist and omitted release
    {
        "ref": {"service": "youtube", "item": "video", "key": "OmvVideo001"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "OmvVideo001",
                    "scope": "public", "form": "official-video",
                    "identifiers": ["youtube/video:OmvVideo001"]},
        "fields": {"title": "Official Video Song", "credits": [{"name": "Unlinked Vocalist"}]},
    },
    # UGC song
    {
        "ref": {"service": "youtube", "item": "video", "key": "UgcVideo001"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "UgcVideo001",
                    "scope": "public", "form": "user-upload",
                    "identifiers": ["youtube/video:UgcVideo001"]},
        "fields": {"title": "Fan Cover Upload"},
    },
    # Unknown musicVideoType -> omitted form
    {
        "ref": {"service": "youtube", "item": "video", "key": "UnkForm0001"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "UnkForm0001",
                    "scope": "public", "identifiers": ["youtube/video:UnkForm0001"]},
        "fields": {"title": "Unknown Form Song"},
    },
    # Greyed-out track -> playable: false
    {
        "ref": {"service": "youtube", "item": "video", "key": "GreyOut0001"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "GreyOut0001",
                    "scope": "public", "playable": False,
                    "identifiers": ["youtube/video:GreyOut0001"]},
        "fields": {"title": "Unavailable Song"},
    },
    # Public MPREb_ album (no listing, no supplier)
    {
        "ref": {"service": "youtube-music", "item": "album", "key": "MPREb_abc12345678"},
        "subject_kind": "release", "scope": "public",
        "fields": {
            "title": "Whenever You Need Somebody", "released": "1987",
            "credits": [{"artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
                         "name": "Rick Astley"}],
            "identifiers": ["youtube-music/album:MPREb_abc12345678"],
        },
    },
    # OLAK5uy_ album-playlist -> playlist, browse-only
    {
        "ref": {"service": "youtube-music", "item": "playlist", "key": "OLAK5uy_k1234567890abcdef"},
        "subject_kind": "playlist", "scope": "account",
        "fields": {"title": "Compilation Playlist"},
    },
    # Public UC artist
    {
        "ref": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
        "subject_kind": "artist", "scope": "public",
        "fields": {"name": "Rick Astley", "identifiers": ["youtube/channel:UCuAXFkgsw1L7xaCfnd5JJOw"]},
    },
    # Genre -> browse-only
    {
        "ref": {"service": "youtube-music", "item": "genre", "key": "mood:31:FEmusic_moods_and_genres_categoryggMPOg1u"},
        "subject_kind": "genre", "scope": "account",
        "fields": {"title": "Pop"},
    },
]

SONG_DETAIL_ITEM = {
    "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
    "subject_kind": "recording", "scope": "public",
    "supplier": "Sony Music Entertainment",
    "listing": {"service": "youtube-music", "item": "video", "key": "dQw4w9WgXcQ",
                "scope": "public", "form": "audio-track",
                "identifiers": ["youtube/video:dQw4w9WgXcQ"]},
    "fields": {
        "title": "Never Gonna Give You Up", "duration_ms": 213000, "released": "1987",
        "credits": [
            {"artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
             "name": "Rick Astley", "join": " feat. "},
            {"name": "Session Vocalist"},
        ],
        "contributors": [
            {"name": "Stock Aitken Waterman", "roles": [{"role": "producer", "text": "Producer"}, {"role": "writer", "text": "Writer"}]},
            {"artist": {"service": "youtube", "item": "channel", "key": "UCuAXFkgsw1L7xaCfnd5JJOw"},
             "name": "Rick Astley", "roles": [{"role": "performer", "text": "Performer"}]},
            {"name": "Session Vocalist", "roles": [{"role": "performer", "text": "Performer"}]},
        ],
        "identifiers": ["isrc:GBARL9300135"],
    },
}

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "org.muzaiten.ytm.recorded", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-s14", "name": "S1-4"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        emit({"type": "notify", "name": "status",
              "data": {**binding, "capability": "catalogue", "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method", "")
        if m == "catalogue.page":
            emit({"type": "reply", "id": rid, "result": {**binding, "items": HOME_ITEMS, "next": None}})
        elif m == "catalogue.detail":
            emit({"type": "reply", "id": rid, "result": {**binding, "item": SONG_DETAIL_ITEM, "items": [], "next": None}})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"S1-4 Recorded"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"release"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"album"_s}}},
                    {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
                    {u"playlist"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"playlist"_s}}},
                    {u"genre"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"genre"_s}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        QCOMPARE(route.page().items.size(), 9);

        // Admit every portable item from Home; verify OLAK5uy_ playlist (row 6) and genre (row 8) refuse as BrowseOnly.
        for (int row : {0, 1, 2, 3, 4, 5, 7}) {
            const auto res = admitCatalogueSync(client, route.select(row));
            QVERIFY2(res && res->observation, res ? "" : res.error().detail.c_str());
        }
        for (int browseRow : {6, 8}) {
            const auto prep = host.prepareCatalogueObservation(route.select(browseRow));
            QVERIFY(!prep && prep.error().code == ObservationError::BrowseOnly);
        }

        // Open and admit the MPTC song detail (reusing the ATV recording/listing coordinates!).
        host.queryCatalogueRoute(route.route, route.next(), Detail{{u"youtube"_s, u"video"_s, u"dQw4w9WgXcQ"_s}, SubjectKind::Recording});
        QVERIFY(route.ready());
        const auto detailAdm = admitCatalogueSync(client, route.select({}));
        QVERIFY2(detailAdm && detailAdm->observation, detailAdm ? "" : detailAdm.error().detail.c_str());

        QVERIFY(runtime.shutdown());
        QString mdErr;
        QVERIFY2(exportCoreRecordsAndVerifyMdcheck(corePath->filePath(), stateRoot.filePath(u"s14-recorded.mlb"_s), &mdErr),
                 qPrintable(mdErr));
    }

    // Packet Probe #5: OLAK5uy_ is classified as browse-only playlist and refused public album promotion if mislabelled (~1-2s).
    void olak5uyClassifiedAsPlaylistAndRefusedAsPublicAlbum()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.olak.probe"_s;
        const QString helperPath = stateRoot.filePath(u"olak_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.olak.probe", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-olak", "name": "OLAK"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        emit({"type": "notify", "name": "status",
              "data": {**binding, "capability": "catalogue", "state": "ready"}})
    elif t == "request" and msg.get("method") == "catalogue.page":
        items = [
            {
                "ref": {"service": "youtube-music", "item": "playlist", "key": "OLAK5uy_k1234567890abcdef"},
                "subject_kind": "playlist", "scope": "account",
                "fields": {"title": "Album Playlist"},
            },
            # Adversarial mislabelling: OLAK5uy_ sent as public youtube-music/album release.
            {
                "ref": {"service": "youtube-music", "item": "album", "key": "OLAK5uy_not_an_album_id"},
                "subject_kind": "release", "scope": "public",
                "fields": {"title": "Mislabelled OLAK Album",
                           "identifiers": ["youtube-music/album:OLAK5uy_not_an_album_id"]},
            },
        ]
        emit({"type": "reply", "id": msg["id"], "result": {**binding, "items": items, "next": None}})
    elif t == "request":
        emit({"type": "reply", "id": msg["id"], "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"OLAK Probe"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"release"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"album"_s}}},
                    {u"playlist"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"playlist"_s}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &host = *runtime.core().extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        QCOMPARE(route.page().items.size(), 2);

        // Row 0: OLAK5uy_ classified as playlist -> BrowseOnly.
        QCOMPARE(route.page().items[0].kind, SubjectKind::Playlist);
        const auto plPrep = host.prepareCatalogueObservation(route.select(0));
        QVERIFY(!plPrep && plPrep.error().code == ObservationError::BrowseOnly);

        // Row 1: Mislabelled OLAK5uy_ public album -> refused public promotion, stays account-scoped without synthetic listing.
        QVERIFY(!isPublicCatalogueSubject(host.serviceRouting()->declaredServices(extId), route.page().items[1]));
        const auto albPrep = host.prepareCatalogueObservation(route.select(1));
        QVERIFY(albPrep.has_value());
        QCOMPARE(albPrep->effectiveScope(), ObservationScope::Account);
        QVERIFY(!albPrep->hasListing());
        QVERIFY(albPrep->desiredIdentifiedBy().empty());

        const auto albAdm = admitCatalogueSync(client, route.select(1));
        QVERIFY2(albAdm && albAdm->observation, albAdm ? "" : albAdm.error().detail.c_str());
        QVERIFY(albAdm->observation->listing.empty());

        const auto core = domain::CoreStore::open(*corePath);
        QVERIFY(core);
        const auto pubEv = core->evidenceFor(albAdm->observation->subject, "catalogue-metadata/1", 5);
        QVERIFY(!pubEv || pubEv->empty());
        const auto privEv = core->evidenceFor(albAdm->observation->subject, "private-metadata/1", 5);
        QVERIFY(privEv && privEv->size() == 1);
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity WHERE scope=0"_s), u"0"_s);
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM link_key WHERE relation='identified-by'"_s), u"0"_s);

        QVERIFY(runtime.shutdown());
    }

    // Boots an isolated RuntimeFixture, offline helper, Core admission, playback/enrichment/lookup paths, and mdcheck (~1-2s).
    void mixedScopeHeldListingReusesRecordingAcrossAdmissionPaths()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString wavPath = stateRoot.filePath(u"silence.wav"_s);
        {
            QFile wav(wavPath);
            QVERIFY(wav.open(QIODevice::WriteOnly));
            wav.write("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00\x44\xac\x00\x00\x88\x58\x01\x00\x02\x00\x10\x00data\x00\x00\x00\x00", 44);
        }
        const QString extId = u"example.mixed.scope"_s;
        const QString helperPath = stateRoot.filePath(u"mixed_scope_helper.py"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys

wav_uri = pathlib.Path(%1).as_uri()
binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.mixed.scope", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-mixed", "name": "Mixed"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            items = [
                # 0: Public subject with account-scoped delivery (catalogue first -> playback second).
                {
                    "ref": {"service": "youtube", "item": "video", "key": "PrivDeliv01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PrivDeliv01", "scope": "account"},
                    "fields": {"title": "Private Delivery Public Song"},
                },
                # 1: Public subject with account-scoped delivery (catalogue first -> playback enrichment & direct AdmitObservation).
                {
                    "ref": {"service": "youtube", "item": "video", "key": "EnrichDelv1"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "EnrichDelv1", "scope": "account"},
                    "fields": {"title": "Enriched Mixed Scope Song"},
                },
                # 2: Mismatched subject key vs delivery key (noncanonical echo / alternate delivery).
                {
                    "ref": {"service": "youtube", "item": "video", "key": "EchoSubj001"},
                    "subject_kind": "recording", "scope": "account",
                    "listing": {"service": "youtube-music", "item": "video", "key": "EchoDeliv01", "scope": "account"},
                    "fields": {"title": "Echo Delivery Mismatch"},
                },
                # 3: Public subject with account-scoped delivery (playback first -> catalogue second).
                {
                    "ref": {"service": "youtube", "item": "video", "key": "PlayFirst01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PlayFirst01", "scope": "account"},
                    "fields": {"title": "Played First Mixed Scope"},
                },
            ]
            pres = {"pm_version": 1, "components": [
                {"type": "list", "rows": [0, 1, 2, 3]},
                {"type": "action", "action": "rate", "label": "Rate Echo", "value": 85, "subject": {"row": 2}},
            ]}
            emit({"type": "reply", "id": rid, "result": {**binding, "items": items, "next": None, "presentation": pres}})
        elif m == "media.resolve":
            key = p.get("item", "")
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "handle": {"url": wav_uri, "expires_at_ms": 4102444800000, "report_context": {}},
                "metadata": {"title": f"Enriched {key}", "artist": "Session Artist",
                             "duration_ms": 180000, "isrc": "GBARL9300135"},
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{wavPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Mixed Scope"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        const auto &pageItems = route.page().items;
        QCOMPARE(pageItems.size(), 4);
        const auto session = route.reply->value->session;
        const auto routing = host.serviceRouting();

        const auto acceptedListingOfCount = [&](const std::string &listingId) {
            return querySqlStr(corePath->filePath(), QStringLiteral(
                "SELECT count(*) FROM link_key lk JOIN identity i ON i.rid=lk.from_rid "
                "WHERE i.public_id='%1' AND lk.relation='listing-of' AND lk.state=3")
                .arg(QString::fromStdString(listingId)));
        };

        // Case A: public subject + account delivery catalogued first, then played via admitExtensionTracks.
        const auto cat0 = admitCatalogueSync(client, route.select(0));
        QVERIFY2(cat0 && cat0->observation, cat0 ? "" : cat0.error().detail.c_str());
        const auto proj0 = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[0], true);
        QVERIFY(proj0.has_value());
        std::optional<AppCore::LocalFileAdmissionResult> played0;
        app.admitExtensionTracks(&app, {*proj0}, [&](auto result) { played0 = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return played0.has_value(); }));
        QCOMPARE(played0->items.size(), 1);
        const auto &tr0 = played0->items.first().track;
        QVERIFY(tr0 && tr0->localCatalogue);
        QCOMPARE(tr0->extensionListingId, QString::fromStdString(cat0->observation->listing));
        QCOMPARE(tr0->localCatalogue->recording, QString::fromStdString(cat0->observation->subject));
        QCOMPARE(acceptedListingOfCount(cat0->observation->listing), u"1"_s);
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity "
                             "WHERE opaque_key='PrivDeliv01' AND record_kind='recording'"_s), u"1"_s);

        // Track and MediaRef lookup overloads both resolve the held mixed-scope listing via listing-of.
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto byTrack = resolveExtensionObservation(*core, *routing, *proj0);
            QVERIFY(byTrack.found());
            QCOMPARE(byTrack.listingId, cat0->observation->listing);
            QCOMPARE(byTrack.recordingId, cat0->observation->subject);
            const auto byRef = resolveExtensionObservation(*core, *routing, MediaRef{extId, u"PrivDeliv01"_s}, session.connection.id);
            QVERIFY(byRef.found());
            QCOMPARE(byRef.listingId, cat0->observation->listing);
            QCOMPARE(byRef.recordingId, cat0->observation->subject);
        }

        // Case B: playback and queue backfill on an account delivery of a checked public subject
        // reuse the held listing and recording without writing private-metadata/1, local credits,
        // or account-stated candidate identified-by links onto the public subject.
        const auto cat1 = admitCatalogueSync(client, route.select(1));
        QVERIFY2(cat1 && cat1->observation, cat1 ? "" : cat1.error().detail.c_str());
        const auto proj1 = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[1], true);
        QVERIFY(proj1.has_value());

        auto &player = *app.player();
        QSignalSpy backfilled(&player, &PlayerCore::extensionTrackMetadataBackfilled);
        player.resetQueue({*proj1});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return backfilled.size() >= 1
                && player.currentTrack().artistName == u"Session Artist"_s
                && player.currentTrack().isrc == u"GBARL9300135"_s
                && player.currentTrack().localCatalogue.has_value();
        }));
        QCOMPARE(player.currentTrack().extensionListingId, QString::fromStdString(cat1->observation->listing));
        QCOMPARE(player.currentTrack().localCatalogue->recording, QString::fromStdString(cat1->observation->subject));
        // Exercise the shared AppCore enrichment slot a second time with distinct resolved fields
        // (bypassing the in-memory enrichment dedup key) and prepare a direct account observation
        // carrying the resolved account fields for the Case E write-boundary check below.
        const Track backfilledTrack1 = player.currentTrack();
        Track extraBackfill1 = backfilledTrack1;
        extraBackfill1.title = u"Queue Backfill Title"_s;
        extraBackfill1.artistName = u"Queue Backfill Artist"_s;
        emit player.extensionTrackMetadataBackfilled(extraBackfill1);
        auto directPrep1 = host.prepareExtensionTrackObservation(backfilledTrack1);
        QVERIFY2(directPrep1.has_value(), qPrintable(directPrep1 ? QString() : directPrep1.error()));

        // Reuse for flags still targets the held public recording.
        QStringList flagged1;
        QVERIFY(app.setTrackFlagForSong(backfilledTrack1.path, u"never_radio"_s, true, &flagged1));
        QCOMPARE(flagged1, QStringList{backfilledTrack1.path});
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto install = core->installation();
            if (!install) return false;
            const auto flags = core->allActiveRadioFlags(install->listener);
            return flags && flags->neverRadio.contains(cat1->observation->subject);
        }));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto ownsPub = core->accountOwnsSubject(
                extId.toStdString(), session.connection.id.toStdString(), cat1->observation->subject);
            QVERIFY(ownsPub && !*ownsPub);
            const auto evs = core->evidenceFor(cat1->observation->subject, "private-metadata/1", 10);
            QVERIFY2(evs && evs->empty(), "Account playback attached private evidence to the checked public subject");
            const auto isrcHeads = core->linkHeads({cat1->observation->subject, "identified-by",
                                                    domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(!isrcHeads || isrcHeads->heads.ids.empty());
        }
        QCOMPARE(querySqlStr(corePath->filePath(), QStringLiteral(
            "SELECT count(*) FROM ops_local_credit_artist WHERE subject_id='%1'")
            .arg(QString::fromStdString(cat1->observation->subject))), u"0"_s);
        QCOMPARE(acceptedListingOfCount(cat1->observation->listing), u"1"_s);
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity "
                             "WHERE opaque_key='EnrichDelv1' AND record_kind='recording'"_s), u"1"_s);

        // Case C: differing subject key vs delivery key on an account-owned recording resolves via
        // listing -> recording across playback, MediaRef, and catalogue Rate, and still authorizes
        // account playback enrichment onto that account-owned subject without emitting identified-by.
        const auto cat2 = admitCatalogueSync(client, route.select(2));
        QVERIFY2(cat2 && cat2->observation, cat2 ? "" : cat2.error().detail.c_str());
        const auto proj2 = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[2], true);
        QVERIFY(proj2.has_value());
        QCOMPARE(proj2->path, (MediaRef{extId, u"EchoDeliv01"_s}.toUri()));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto ownsAcct = core->accountOwnsSubject(
                extId.toStdString(), session.connection.id.toStdString(), cat2->observation->subject);
            QVERIFY(ownsAcct && *ownsAcct);
            const auto byTrack = resolveExtensionObservation(*core, *routing, *proj2);
            QVERIFY(byTrack.found());
            QCOMPARE(byTrack.listingId, cat2->observation->listing);
            QCOMPARE(byTrack.recordingId, cat2->observation->subject);
            const auto byRef = resolveExtensionObservation(*core, *routing, MediaRef{extId, u"EchoDeliv01"_s}, session.connection.id);
            QVERIFY(byRef.found());
            QCOMPARE(byRef.listingId, cat2->observation->listing);
            QCOMPARE(byRef.recordingId, cat2->observation->subject);
            const auto byCat = resolveCatalogueItemObservation(*core, *routing, session, pageItems[2], md::RecordKind::Recording);
            QVERIFY(byCat.has_value());
            QCOMPARE(*byCat, cat2->observation->subject);

            Track heldTrack = *proj2;
            heldTrack.extensionListingId = QString::fromStdString(cat2->observation->listing);
            const auto entry = routing->extension(extId);
            QVERIFY(entry);
            for (const bool checking : {true, false}) {
                const auto storage = checking ? ServiceRoutingTable::ConnectionStorage::Loaded
                                              : ServiceRoutingTable::ConnectionStorage::Loading;
                const auto pending = ServiceRoutingTable::build({*entry}, {}, storage, checking);
                QVERIFY(!resolveExtensionObservation(*core, *pending, heldTrack).found());
                QVERIFY(!resolveExtensionObservation(*core, *pending, MediaRef{extId, u"EchoDeliv01"_s}, session.connection.id).found());
                QVERIFY(!resolveCatalogueItemObservation(*core, *pending, session, pageItems[2], md::RecordKind::Recording));
            }
        }
        {
            std::optional<QJsonObject> rateReply;
            app.submitCatalogueAction({route.route, route.serial, false, session, 1, pageItems[2].source.ref,
                                       player.queueRevision()}, {},
                                      [&](QJsonObject r) { rateReply = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return rateReply.has_value(); }));
            QVERIFY2(!rateReply->contains(u"error"_s), qPrintable(QJsonDocument(*rateReply).toJson(QJsonDocument::Compact)));
            QCOMPARE(rateReply->value(u"ratingEdit"_s).toObject().value(u"value"_s).toInt(), 85);
        }
        std::optional<AppCore::LocalFileAdmissionResult> played2;
        app.admitExtensionTracks(&app, {*proj2}, [&](auto result) { played2 = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return played2.has_value(); }));
        QCOMPARE(played2->items.size(), 1);
        QVERIFY(played2->items.first().track && played2->items.first().track->localCatalogue);
        QCOMPARE(played2->items.first().track->extensionListingId, QString::fromStdString(cat2->observation->listing));
        QCOMPARE(played2->items.first().track->localCatalogue->recording, QString::fromStdString(cat2->observation->subject));
        QCOMPARE(acceptedListingOfCount(cat2->observation->listing), u"1"_s);
        // Positive control: account playback enrichment is permitted on the account-owned recording.
        backfilled.clear();
        player.resetQueue({*proj2});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] {
            return backfilled.size() >= 1
                && player.currentTrack().artistName == u"Session Artist"_s
                && player.currentTrack().isrc == u"GBARL9300135"_s
                && player.currentTrack().localCatalogue.has_value();
        }));
        QCOMPARE(player.currentTrack().extensionListingId, QString::fromStdString(cat2->observation->listing));
        QCOMPARE(player.currentTrack().localCatalogue->recording, QString::fromStdString(cat2->observation->subject));
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = domain::CoreStore::open(*corePath);
            if (!core) return false;
            const auto evs = core->evidenceFor(cat2->observation->subject, "private-metadata/1", 10);
            return evs && evs->size() >= 2;
        }));
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto isrcHeads = core->linkHeads({cat2->observation->subject, "identified-by",
                                                    domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(!isrcHeads || isrcHeads->heads.ids.empty());
        }
        QCOMPARE(acceptedListingOfCount(cat2->observation->listing), u"1"_s);
        QCOMPARE(querySqlStr(corePath->filePath(), u"SELECT count(*) FROM ops_observation_identity "
                             "WHERE opaque_key='EchoDeliv01' AND record_kind='recording'"_s), u"0"_s);
        Track aliasTrack2 = player.currentTrack();
        aliasTrack2.title = u"Post Alias Title"_s;
        aliasTrack2.artistName = u"Post Alias Artist"_s;
        aliasTrack2.isrc = u"USRC17607839"_s;
        auto directPrep2 = host.prepareExtensionTrackObservation(aliasTrack2);
        QVERIFY2(directPrep2.has_value(), qPrintable(directPrep2 ? QString() : directPrep2.error()));

        // Case D: playback first on mixed-scope row, then catalogue admission second reuses the held listing's recording.
        const auto proj3 = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[3], true);
        QVERIFY(proj3.has_value());
        std::optional<AppCore::LocalFileAdmissionResult> played3;
        app.admitExtensionTracks(&app, {*proj3}, [&](auto result) { played3 = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return played3.has_value(); }));
        QCOMPARE(played3->items.size(), 1);
        QVERIFY(played3->items.first().track && played3->items.first().track->localCatalogue);
        const std::string play3Rec = played3->items.first().track->localCatalogue->recording.toStdString();
        const std::string play3Lst = played3->items.first().track->extensionListingId.toStdString();
        QVERIFY(!play3Rec.empty() && !play3Lst.empty());
        const auto cat3 = admitCatalogueSync(client, route.select(3));
        QVERIFY2(cat3 && cat3->observation, cat3 ? "" : cat3.error().detail.c_str());
        QCOMPARE(cat3->observation->listing, play3Lst);
        QCOMPARE(cat3->observation->subject, play3Rec);
        QCOMPARE(acceptedListingOfCount(play3Lst), u"1"_s);
        Track postPromote3 = *proj3;
        postPromote3.title = u"Post Promote Title"_s;
        postPromote3.artistName = u"Post Promote Artist"_s;
        postPromote3.isrc = u"USRC17607839"_s;
        auto directPrep3 = host.prepareExtensionTrackObservation(postPromote3);
        QVERIFY2(directPrep3.has_value(), qPrintable(directPrep3 ? QString() : directPrep3.error()));

        QVERIFY(runtime.shutdown());

        // After draining all runtime Core commands, EnrichDelv1 must still have zero private metadata,
        // zero account-stated identified-by links, and zero local credit artists.
        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto evs = core->evidenceFor(cat1->observation->subject, "private-metadata/1", 10);
            QVERIFY2(evs && evs->empty(), "Account playback attached private evidence to the checked public subject");
            const auto isrcHeads = core->linkHeads({cat1->observation->subject, "identified-by",
                                                    domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(!isrcHeads || isrcHeads->heads.ids.empty());
        }
        QCOMPARE(querySqlStr(corePath->filePath(), QStringLiteral(
            "SELECT count(*) FROM ops_local_credit_artist WHERE subject_id='%1'")
            .arg(QString::fromStdString(cat1->observation->subject))), u"0"_s);

        // Case E: direct Core AdmitObservation at the write boundary reuses the held pair without
        // writing private-metadata/1, local credits, or identified-by links onto a public subject
        // (direct public subject, post-promotion public subject, or same-as-public alias).
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }));
            QVERIFY2(*opened, opened->error().detail.c_str());

            const auto submitSync = [&](domain::CoreCommand cmd) -> domain::CoreResult<domain::CoreCommandOutcome> {
                std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
                const auto ok = owner.submit(this, std::move(cmd), [&](auto r) { out = std::move(r); });
                if (!ok) return std::unexpected(ok.error());
                if (!QTest::qWaitFor([&] { return out.has_value(); }))
                    return std::unexpected(domain::CoreError{domain::CoreErrorCode::Rejected, "Timed out waiting for CoreCommand"});
                return std::move(*out);
            };

            // E1: Direct account observation on EnrichDelv1 reuses held pair with no write; replay succeeds.
            const std::string cmdId1 = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
            const auto directRes1 = submitSync({cmdId1, *directPrep1, {}});
            QVERIFY2(directRes1 && directRes1->observation, directRes1 ? "" : directRes1.error().detail.c_str());
            QCOMPARE(directRes1->observation->listing, cat1->observation->listing);
            QCOMPARE(directRes1->observation->subject, cat1->observation->subject);
            QVERIFY(directRes1->observation->evidence.empty());
            QVERIFY(!directRes1->changed);
            QCOMPARE(acceptedListingOfCount(cat1->observation->listing), u"1"_s);

            const auto replayRes1 = submitSync({cmdId1, *directPrep1, {}});
            QVERIFY2(replayRes1 && replayRes1->observation, replayRes1 ? "" : replayRes1.error().detail.c_str());
            QVERIFY(replayRes1->replayed);
            QCOMPARE(*replayRes1->observation, *directRes1->observation);

            // E2: Direct account observation on PlayFirst01 after public catalogue promotion reuses held pair
            // and writes no additional private-metadata/1 onto the now-public recording.
            std::size_t play3PrivBefore = 0;
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto evs = core->evidenceFor(play3Rec, "private-metadata/1", 10);
                QVERIFY(evs);
                play3PrivBefore = evs->size();
            }
            const auto directRes3 = submitSync({QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                                                std::move(*directPrep3), {}});
            QVERIFY2(directRes3 && directRes3->observation, directRes3 ? "" : directRes3.error().detail.c_str());
            QCOMPARE(directRes3->observation->listing, play3Lst);
            QCOMPARE(directRes3->observation->subject, play3Rec);
            QVERIFY(directRes3->observation->evidence.empty());
            QVERIFY(!directRes3->changed);

            // E3: Linking an account-owned recording via accepted same-as to a public recording blocks
            // subsequent account metadata writes onto that alias group.
            std::size_t acct2PrivBefore = 0;
            std::string writerOrigin;
            {
                const auto core = domain::CoreStore::open(*corePath);
                QVERIFY(core);
                const auto install = core->installation();
                QVERIFY(install);
                writerOrigin = install->writerOrigin;
                const auto evs = core->evidenceFor(cat2->observation->subject, "private-metadata/1", 10);
                QVERIFY(evs);
                acct2PrivBefore = evs->size();
            }
            {
            auto rejectedIdLink = md::object();
            md::setMember(rejectedIdLink, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(rejectedIdLink, "from", md::stringValue(cat2->observation->subject));
            md::setMember(rejectedIdLink, "to", md::stringValue("isrc:GBARL9300135"));
            md::setMember(rejectedIdLink, "relation", md::stringValue("identified-by"));
            md::setMember(rejectedIdLink, "state", md::stringValue("rejected"));
            md::setMember(rejectedIdLink, "supersedes", md::Value{md::Value::Array{}});
            md::setMember(rejectedIdLink, "at", md::Value{std::uint64_t{1000}});
            md::setMember(rejectedIdLink, "origin", md::stringValue(writerOrigin));
            domain::AdmitCatalogue rejectedIdBatch;
            rejectedIdBatch.origin = writerOrigin;
            rejectedIdBatch.records.push_back({md::RecordKind::Link, md::encodeRecord(rejectedIdLink)});
            const auto rejectedIdRes = submitSync({QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                                               std::move(rejectedIdBatch), {}});
            QVERIFY2(rejectedIdRes.has_value(), rejectedIdRes ? "" : rejectedIdRes.error().detail.c_str());
            // A rejected identifier is not public evidence: the account still owns the subject.
            const auto afterReject = submitSync({"after-reject", *directPrep2, {}});
            QVERIFY2(afterReject && afterReject->observation, afterReject ? "" : afterReject.error().detail.c_str());
            QVERIFY2(!afterReject->observation->evidence.empty(), "Rejected identifier suppressed account-only metadata");
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto evs = core->evidenceFor(cat2->observation->subject, "private-metadata/1", 10);
            QVERIFY(evs);
            QVERIFY(evs->size() > acct2PrivBefore);
            acct2PrivBefore = evs->size();
            }
            const auto &saFrom = cat0->observation->subject < cat2->observation->subject
                ? cat0->observation->subject : cat2->observation->subject;
            const auto &saTo = cat0->observation->subject < cat2->observation->subject
                ? cat2->observation->subject : cat0->observation->subject;
            auto sameAsLink = md::object();
            md::setMember(sameAsLink, "id", md::stringValue(md::TypeId::mint("link").format()));
            md::setMember(sameAsLink, "from", md::stringValue(saFrom));
            md::setMember(sameAsLink, "to", md::stringValue(saTo));
            md::setMember(sameAsLink, "relation", md::stringValue("same-as"));
            md::setMember(sameAsLink, "state", md::stringValue("accepted"));
            md::setMember(sameAsLink, "supersedes", md::Value{md::Value::Array{}});
            md::setMember(sameAsLink, "at", md::Value{std::uint64_t{1000}});
            md::setMember(sameAsLink, "origin", md::stringValue(writerOrigin));
            domain::AdmitCatalogue sameAsBatch;
            sameAsBatch.origin = writerOrigin;
            sameAsBatch.records.push_back({md::RecordKind::Link, md::encodeRecord(sameAsLink)});
            const auto sameAsRes = submitSync({QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                                               std::move(sameAsBatch), {}});
            QVERIFY2(sameAsRes.has_value(), sameAsRes ? "" : sameAsRes.error().detail.c_str());

            const auto directRes2 = submitSync({QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                                                std::move(*directPrep2), {}});
            QVERIFY2(directRes2 && directRes2->observation, directRes2 ? "" : directRes2.error().detail.c_str());
            QCOMPARE(directRes2->observation->listing, cat2->observation->listing);
            QVERIFY(directRes2->observation->evidence.empty());
            QVERIFY(!directRes2->changed);

            bool flushed = false;
            owner.flush(this, [&](bool) { flushed = true; });
            QVERIFY(QTest::qWaitFor([&] { return flushed; }));

            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto evs1 = core->evidenceFor(cat1->observation->subject, "private-metadata/1", 10);
            QVERIFY2(evs1 && evs1->empty(), "Direct account admission attached private evidence to the public subject");
            const auto isrc1 = core->linkHeads({cat1->observation->subject, "identified-by",
                                                domain::LiteralTarget{"isrc:GBARL9300135"}});
            QVERIFY(!isrc1 || isrc1->heads.ids.empty());
            QCOMPARE(querySqlStr(corePath->filePath(), QStringLiteral(
                "SELECT count(*) FROM ops_local_credit_artist WHERE subject_id='%1'")
                .arg(QString::fromStdString(cat1->observation->subject))), u"0"_s);

            const auto evs3 = core->evidenceFor(play3Rec, "private-metadata/1", 10);
            QVERIFY(evs3 && evs3->size() == play3PrivBefore);
            const auto isrc3 = core->linkHeads({play3Rec, "identified-by", domain::LiteralTarget{"isrc:USRC17607839"}});
            QVERIFY(!isrc3 || isrc3->heads.ids.empty());

            const auto ownsAliased = core->accountOwnsSubject(
                extId.toStdString(), session.connection.id.toStdString(), cat2->observation->subject);
            QVERIFY(ownsAliased && !*ownsAliased);
            const auto evs2 = core->evidenceFor(cat2->observation->subject, "private-metadata/1", 10);
            QVERIFY(evs2 && evs2->size() == acct2PrivBefore);
            const auto evs0 = core->evidenceFor(cat0->observation->subject, "private-metadata/1", 10);
            QVERIFY(evs0 && evs0->empty());
        }

        QString mdErr;
        QVERIFY2(exportCoreRecordsAndVerifyMdcheck(corePath->filePath(), stateRoot.filePath(u"mixed-scope.mlb"_s), &mdErr),
                 qPrintable(mdErr));
    }

    // Boots an isolated RuntimeFixture + ExtensionCatalogueView to verify row-keyed delivery selection (~1-2s).
    void duplicateSubjectRowsKeepDistinctDeliveriesAndScopes()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.dup.delivery"_s;
        const QString helperPath = stateRoot.filePath(u"dup_delivery_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

DUP_ITEMS = [
    # Row 0: public delivery for dQw4w9WgXcQ.
    {
        "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "dQw4w9WgXcQ",
                    "scope": "public", "form": "audio-track",
                    "identifiers": ["youtube/video:dQw4w9WgXcQ"]},
        "fields": {"title": "Public Delivery Row"},
    },
    # Row 1: same subject ref, distinct account-scoped delivery key.
    {
        "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "alternate-delivery",
                    "scope": "account"},
        "fields": {"title": "Account Alternate Delivery Row"},
    },
]

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.dup.delivery", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-dup", "name": "Dup"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            pres = {"pm_version": 1, "components": [
                {"type": "list", "rows": [0, 1]},
            ]}
            emit({"type": "reply", "id": rid, "result": {**binding, "items": DUP_ITEMS, "next": None, "presentation": pres}})
        elif m == "catalogue.detail":
            ref = p.get("ref") or {}
            root = {
                "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
                "subject_kind": "recording", "scope": "public",
                "listing": {"service": "youtube-music", "item": "video", "key": "root-delivery",
                            "scope": "account"},
                "fields": {"title": "Detail Root Delivery"},
            }
            children = [
                DUP_ITEMS[0],
                {
                    "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "detail-alt-delivery",
                                "scope": "account"},
                    "fields": {"title": "Detail Alternate Child"},
                },
            ]
            emit({"type": "reply", "id": rid, "result": {**binding, "item": root, "items": children, "next": None}})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Dup Delivery"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
                {u"destinations"_s, QJsonArray{
                    QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}},
                    QJsonObject{{u"id"_s, u"liked"_s}, {u"label"_s, u"Liked"_s}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        ExtensionStatus extStatus;
        for (const auto &st : host.extensions()) {
            if (st.id == extId) { extStatus = st; break; }
        }
        QCOMPARE(extStatus.id, extId);

        ExtensionCatalogueView view(&client, nullptr);
        QVector<DirectActionSelection> captured;
        QObject::connect(&view, &ExtensionCatalogueView::directActionRequested, &view,
            [&](const DirectActionSelection &sel, const QString &) {
                captured.append(sel);
            });

        // 1. Page track table: activating row 1 must resolve to row 1's account delivery key, not row 0's public key.
        view.open(extStatus, extStatus.destinations.at(0));
        QVERIFY(QTest::qWaitFor([&] { return view.m_ready && view.m_items.size() == 2; }));
        auto *pageTable = view.findChild<CatalogueTrackTable *>();
        QVERIFY(pageTable != nullptr);
        emit pageTable->rowActivated(1);
        QCOMPARE(captured.size(), 1);
        const auto resolvedRow1 = host.resolveDirectCatalogueItems(captured.last());
        QVERIFY(resolvedRow1 && resolvedRow1->size() == 1);
        QCOMPARE(resolvedRow1->first().deliveringKey(), u"alternate-delivery"_s);
        std::optional<QJsonObject> playRow1Receipt;
        app.submitDirectCatalogueAction(captured.last(), [&](QJsonObject r) { playRow1Receipt = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return playRow1Receipt.has_value(); }));
        QVERIFY2(!playRow1Receipt->contains(u"error"_s), qPrintable(QJsonDocument(*playRow1Receipt).toJson(QJsonDocument::Compact)));
        QCOMPARE(app.player()->queue().size(), 1);
        QCOMPARE(app.player()->queue().first().path, (MediaRef{extId, u"alternate-delivery"_s}.toUri()));
        QVERIFY(!app.player()->queue().first().extensionListing.has_value());
        QCOMPARE(app.player()->queue().first().extensionConnectionId, view.m_session.connection.id);

        // 2. Liked track play across duplicate-subject rows must preserve both rows' distinct deliveries & scopes.
        captured.clear();
        view.open(extStatus, extStatus.destinations.at(1));
        QVERIFY(QTest::qWaitFor([&] { return view.m_ready && view.m_destination == u"liked"_s && view.m_items.size() == 2; }));
        view.triggerLikedTrackPlay(1);
        QCOMPARE(captured.size(), 1);
        const auto resolvedLiked = host.resolveDirectCatalogueItems(captured.last());
        QVERIFY(resolvedLiked && resolvedLiked->size() == 2);
        QCOMPARE(resolvedLiked->at(0).deliveringKey(), u"dQw4w9WgXcQ"_s);
        QCOMPARE(resolvedLiked->at(1).deliveringKey(), u"alternate-delivery"_s);
        QCOMPARE(captured.last().startIndex, 1);

        // 3. Detail view: root and both children share subject ref dQw4w9WgXcQ with 3 different deliveries.
        captured.clear();
        view.openItemDetail(extStatus, SubjectKind::Recording, u"dQw4w9WgXcQ"_s, u"Detail Root"_s);
        QVERIFY(QTest::qWaitFor([&] { return view.m_detailRoot.has_value() && view.m_detailItems.size() == 2; }));

        // 3a. Playing detail child row 1 queues [dQw4w9WgXcQ (public), detail-alt-delivery (account)] with startIndex=1.
        view.triggerDetailTrackPlay(1);
        QCOMPARE(captured.size(), 1);
        const auto resolvedDetailChildren = host.resolveDirectCatalogueItems(captured.last());
        QVERIFY(resolvedDetailChildren && resolvedDetailChildren->size() == 2);
        QCOMPARE(resolvedDetailChildren->at(0).deliveringKey(), u"dQw4w9WgXcQ"_s);
        QCOMPARE(resolvedDetailChildren->at(1).deliveringKey(), u"detail-alt-delivery"_s);
        std::optional<QJsonObject> playDetailReceipt;
        app.submitDirectCatalogueAction(
            captured.last(), [&](QJsonObject r) { playDetailReceipt = std::move(r); }, {}, AppCore::PlayIntent::Replace);
        QVERIFY(QTest::qWaitFor([&] { return playDetailReceipt.has_value(); }));
        QCOMPARE(app.player()->queue().size(), 2);
        QCOMPARE(app.player()->queue().at(0).path, (MediaRef{extId, u"dQw4w9WgXcQ"_s}.toUri()));
        QVERIFY(app.player()->queue().at(0).extensionListing && !app.player()->queue().at(0).extensionListing->accountScoped);
        QCOMPARE(app.player()->queue().at(1).path, (MediaRef{extId, u"detail-alt-delivery"_s}.toUri()));
        QVERIFY(!app.player()->queue().at(1).extensionListing.has_value());
        QCOMPARE(app.player()->queue().at(1).extensionConnectionId, view.m_session.connection.id);

        // 3b. Detail hero primary Play button queues the detail root ("root-delivery"), not a child.
        captured.clear();
        QPushButton *heroPlay = nullptr;
        for (auto *btn : view.m_detail->findChildren<QPushButton *>()) {
            if (btn->property("cataloguePrimaryButton").toBool()) {
                heroPlay = btn;
                break;
            }
        }
        QVERIFY(heroPlay != nullptr);
        heroPlay->click();
        QCOMPARE(captured.size(), 1);
        const auto resolvedRoot = host.resolveDirectCatalogueItems(captured.last());
        QVERIFY(resolvedRoot && resolvedRoot->size() == 1);
        QCOMPARE(resolvedRoot->first().deliveringKey(), u"root-delivery"_s);

        // 4. Direct resolver strictness: row-keyed multi-selection preserves order; missing/invalid row or mismatched subject fails.
        {
            RouteReplies directRoute(host);
            host.openCatalogueRoute(directRoute.route, directRoute.next(), extId, u"home"_s);
            QVERIFY(directRoute.ready());
            const auto &items = directRoute.page().items;
            QCOMPARE(items.size(), 2);
            const auto sess = directRoute.reply->value->session;

            DirectActionSelection reversed;
            reversed.route = directRoute.route;
            reversed.serial = directRoute.serial;
            reversed.detail = false;
            reversed.session = sess;
            reversed.action = u"enqueue"_s;
            reversed.items = {{items[1].source.ref, 1}, {items[0].source.ref, 0}};
            const auto resRev = host.resolveDirectCatalogueItems(reversed);
            QVERIFY(resRev && resRev->size() == 2);
            QCOMPARE(resRev->at(0).deliveringKey(), u"alternate-delivery"_s);
            QCOMPARE(resRev->at(1).deliveringKey(), u"dQw4w9WgXcQ"_s);

            // Missing row on a page must never fall back to a subject-ref scan.
            DirectActionSelection missingRow = reversed;
            missingRow.items = {{items[1].source.ref, std::nullopt}};
            QVERIFY(!host.resolveDirectCatalogueItems(missingRow).has_value());

            // Out-of-bounds row or mismatched subject ref must be refused.
            DirectActionSelection oobRow = reversed;
            oobRow.items = {{items[1].source.ref, 99}};
            QVERIFY(!host.resolveDirectCatalogueItems(oobRow).has_value());

            DirectActionSelection wrongSubj = reversed;
            wrongSubj.items = {{Reference{u"youtube"_s, u"video"_s, u"OtherVideo1"_s}, 1}};
            QVERIFY(!host.resolveDirectCatalogueItems(wrongSubj).has_value());
        }

        QVERIFY(runtime.shutdown());
    }

    // Boots an isolated RuntimeFixture + ExtensionCatalogueView to verify stale context menus refuse replacement pages (~1-2s).
    void staleCatalogueContextMenuRefusesSwappedPage()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.stale.menu"_s;
        const QString helperPath = stateRoot.filePath(u"stale_menu_helper.py"_s);
        const QString invokeLogPath = stateRoot.filePath(u"actions_invoke.log"_s);
        const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, sys

INVOKE_LOG = %1
binding = {}
liked_calls = 0

def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

DUP_ITEMS = [
    {
        "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "dQw4w9WgXcQ",
                    "scope": "public", "form": "audio-track",
                    "identifiers": ["youtube/video:dQw4w9WgXcQ"]},
        "fields": {"title": "Public Delivery Row"},
    },
    {
        "ref": {"service": "youtube", "item": "video", "key": "dQw4w9WgXcQ"},
        "subject_kind": "recording", "scope": "public",
        "listing": {"service": "youtube-music", "item": "video", "key": "alternate-delivery",
                    "scope": "account"},
        "fields": {"title": "Account Alternate Delivery Row"},
    },
]

COLLECTIONS = [
    {
        "ref": {"service": "youtube-music", "item": "album", "key": "MPREb_StaleCol01"},
        "subject_kind": "release", "scope": "public",
        "fields": {"title": "First Album"},
    },
    {
        "ref": {"service": "youtube-music", "item": "album", "key": "MPREb_StaleCol02"},
        "subject_kind": "release", "scope": "public",
        "fields": {"title": "Second Album"},
    },
]

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.stale.menu", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-stale", "name": "Stale"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve", "actions"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method")
        p = msg.get("params") or {}
        if m == "catalogue.page":
            dest = p.get("destination")
            if dest == "liked":
                liked_calls += 1
                items = DUP_ITEMS if liked_calls == 1 else list(reversed(DUP_ITEMS))
            elif dest == "swapped":
                items = list(reversed(DUP_ITEMS))
            elif dest == "albums":
                items = COLLECTIONS
            else:
                items = DUP_ITEMS
            pres = {"pm_version": 1, "components": [
                {"type": "list", "rows": list(range(len(items)))},
            ]}
            emit({"type": "reply", "id": rid, "result": {**binding, "items": items, "next": None, "presentation": pres}})
        elif m == "catalogue.detail":
            ref = p.get("ref") or {}
            swapped = ref.get("key") == "DetailSwap02"
            children = list(reversed(DUP_ITEMS)) if swapped else DUP_ITEMS
            root = {
                "ref": {"service": "youtube", "item": "video", "key": ref.get("key") or "dQw4w9WgXcQ"},
                "subject_kind": "recording", "scope": "public",
                "listing": {"service": "youtube-music", "item": "video", "key": "root-delivery", "scope": "account"},
                "fields": {"title": "Detail Root"},
            }
            emit({"type": "reply", "id": rid, "result": {**binding, "item": root, "items": children, "next": None}})
        elif m == "actions.invoke":
            with open(INVOKE_LOG, "a", encoding="utf-8") as fh:
                fh.write(json.dumps(p) + "\n")
            emit({"type": "reply", "id": rid, "result": {
                **binding,
                "binding": {"action": p.get("action"), "route_serial": p.get("route_serial"), "subject": p.get("subject")},
                "kind": p.get("outcome", "play-now"),
                "items": [{"item": "unexpected-col-track", "title": "Unexpected"}],
            }})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{invokeLogPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8();
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const auto catAct = [](const QString &id, const QString &label, const QString &outcome) {
                return QJsonObject{
                    {u"id"_s, id}, {u"label"_s, label},
                    {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
                    {u"catalogue"_s, QJsonObject{{u"outcome"_s, outcome}}},
                };
            };
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Stale Menu"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s, u"actions"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                    {u"release"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"album"_s}}},
                }},
                {u"actions"_s, QJsonArray{
                    catAct(u"play-collection"_s, u"Play now"_s, u"play-now"_s),
                    catAct(u"play-collection-next"_s, u"Play next"_s, u"play-next"_s),
                    catAct(u"enqueue-collection"_s, u"Add to queue"_s, u"enqueue"_s),
                    catAct(u"start-radio"_s, u"Start radio"_s, u"play-now"_s),
                }},
                {u"destinations"_s, QJsonArray{
                    QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}},
                    QJsonObject{{u"id"_s, u"swapped"_s}, {u"label"_s, u"Swapped"_s}},
                    QJsonObject{{u"id"_s, u"liked"_s}, {u"label"_s, u"Liked"_s}},
                    QJsonObject{{u"id"_s, u"albums"_s}, {u"label"_s, u"Albums"_s}},
                }},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        ExtensionStatus extStatus;
        for (const auto &st : host.extensions()) {
            if (st.id == extId) { extStatus = st; break; }
        }
        QCOMPARE(extStatus.id, extId);

        ExtensionCatalogueView view(&client, nullptr);
        QVector<DirectActionSelection> captured;
        QObject::connect(&view, &ExtensionCatalogueView::directActionRequested, &view,
            [&](const DirectActionSelection &sel, const QString &) {
                captured.append(sel);
            });

        const auto submitExpectStale = [&](const DirectActionSelection &sel, const QString &expectedError) {
            QVERIFY(!host.resolveDirectCatalogueItems(sel).has_value());
            std::optional<QJsonObject> receipt;
            app.submitDirectCatalogueAction(sel, [&](QJsonObject r) { receipt = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return receipt.has_value(); }));
            QCOMPARE(receipt->value(u"error"_s).toString(), expectedError);
            QVERIFY(app.player()->queue().isEmpty());
        };

        // 1. Multi-row context menu: Add to queue, Play next, Play 2 tracks now all refuse when rows swap while open.
        for (const QString &actionLabel : {u"Add to queue"_s, u"Play next"_s, u"Play 2 tracks now"_s}) {
            view.open(extStatus, extStatus.destinations.at(0));
            QVERIFY(QTest::qWaitFor([&] {
                return view.m_ready && view.m_destination == u"home"_s
                    && view.m_items.size() == 2 && view.m_items.at(0).deliveringKey() == u"dQw4w9WgXcQ"_s;
            }));
            captured.clear();
            const auto oldSerial = view.m_pageCovers.serial;
            const auto oldRoute = view.m_route;
            bool swapped = false;
            bool triggered = false;
            QTimer::singleShot(0, &view, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                view.open(extStatus, extStatus.destinations.at(1));
                swapped = QTest::qWaitFor([&] {
                    return view.m_ready && (view.m_route != oldRoute || view.m_pageCovers.serial != oldSerial)
                        && view.m_items.size() == 2 && view.m_items.at(0).deliveringKey() == u"alternate-delivery"_s;
                }, 1500);
                if (swapped) {
                    for (auto *act : menu->actions()) {
                        if (act->text() != actionLabel) continue;
                        triggered = true;
                        act->trigger();
                        break;
                    }
                }
                menu->close();
            });
            view.showItemContextMenu({}, {{0, view.m_items.at(0)}, {1, view.m_items.at(1)}}, false);
            QVERIFY2(swapped, qPrintable(actionLabel));
            QVERIFY2(triggered, qPrintable(actionLabel));
            QCOMPARE(captured.size(), 1);
            submitExpectStale(captured.last(), u"Selected items are stale or unavailable."_s);
        }

        // 2. Single liked-track index callback refuses when liked page refreshes with swapped rows while menu is open.
        view.open(extStatus, extStatus.destinations.at(2));
        QVERIFY(QTest::qWaitFor([&] {
            return view.m_ready && view.m_destination == u"liked"_s
                && view.m_items.size() == 2 && view.m_items.at(0).deliveringKey() == u"dQw4w9WgXcQ"_s;
        }));
        {
            captured.clear();
            const auto oldSerial = view.m_pageCovers.serial;
            const auto oldRoute = view.m_route;
            bool swapped = false;
            bool triggered = false;
            QTimer::singleShot(0, &view, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                view.open(extStatus, extStatus.destinations.at(2)); // Refresh same liked tab -> swapped order.
                swapped = QTest::qWaitFor([&] {
                    return view.m_ready && (view.m_route != oldRoute || view.m_pageCovers.serial != oldSerial)
                        && view.m_items.size() == 2 && view.m_items.at(0).deliveringKey() == u"alternate-delivery"_s;
                }, 1500);
                if (swapped) {
                    for (auto *act : menu->actions()) {
                        if (act->text() != u"Play now"_s) continue;
                        triggered = true;
                        act->trigger();
                        break;
                    }
                }
                menu->close();
            });
            view.showItemContextMenu({}, {{0, view.m_items.at(0)}}, false, 0);
            QVERIFY(swapped);
            QVERIFY(triggered);
            QCOMPARE(captured.size(), 1);
            submitExpectStale(captured.last(), u"Selected items are stale or unavailable."_s);
        }

        // 3. Single detail-child index callback refuses when detail switches to swapped children while menu is open.
        view.openItemDetail(extStatus, SubjectKind::Recording, u"dQw4w9WgXcQ"_s, u"Detail One"_s);
        QVERIFY(QTest::qWaitFor([&] {
            return view.m_detailRoot.has_value() && view.m_detailItems.size() == 2
                && view.m_detailItems.at(0).deliveringKey() == u"dQw4w9WgXcQ"_s;
        }));
        {
            captured.clear();
            const auto oldDetailSerial = view.m_detailCovers.serial;
            bool swapped = false;
            bool triggered = false;
            QTimer::singleShot(0, &view, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                view.openItemDetail(extStatus, SubjectKind::Recording, u"DetailSwap02"_s, u"Detail Two"_s);
                swapped = QTest::qWaitFor([&] {
                    return view.m_detailRoot.has_value() && view.m_detailCovers.serial != oldDetailSerial
                        && view.m_detailItems.size() == 2
                        && view.m_detailItems.at(0).deliveringKey() == u"alternate-delivery"_s;
                }, 1500);
                if (swapped) {
                    for (auto *act : menu->actions()) {
                        if (act->text() != u"Play now"_s) continue;
                        triggered = true;
                        act->trigger();
                        break;
                    }
                }
                menu->close();
            });
            view.showItemContextMenu({}, {{0, view.m_detailItems.at(0)}}, true, 0);
            QVERIFY(swapped);
            QVERIFY(triggered);
            QCOMPARE(captured.size(), 1);
            submitExpectStale(captured.last(), u"Selected items are stale or unavailable."_s);
        }

        // 4. Collection callbacks (Play now / Play next / Add to queue / Start radio) refuse when page changes while open.
        for (const QString &actionLabel : {u"Play now"_s, u"Play next"_s, u"Add to queue"_s, u"Start radio"_s}) {
            view.open(extStatus, extStatus.destinations.at(3));
            QVERIFY(QTest::qWaitFor([&] {
                return view.m_ready && view.m_destination == u"albums"_s
                    && view.m_items.size() == 2 && view.m_items.at(0).source.ref.key == u"MPREb_StaleCol01"_s;
            }));
            captured.clear();
            const auto oldRoute = view.m_route;
            bool changed = false;
            bool triggered = false;
            QTimer::singleShot(0, &view, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                view.open(extStatus, extStatus.destinations.at(0));
                changed = QTest::qWaitFor([&] {
                    return view.m_ready && view.m_route != oldRoute && view.m_destination == u"home"_s;
                }, 1500);
                if (changed) {
                    for (auto *act : menu->actions()) {
                        if (act->text() != actionLabel) continue;
                        triggered = true;
                        act->trigger();
                        break;
                    }
                }
                menu->close();
            });
            view.showItemContextMenu({}, {{0, view.m_items.at(0)}}, false);
            QVERIFY2(changed, qPrintable(actionLabel));
            QVERIFY2(triggered, qPrintable(actionLabel));
            QCOMPARE(captured.size(), 1);
            submitExpectStale(captured.last(), u"Catalogue item is stale or unavailable."_s);
        }
        QVERIFY(!QFile::exists(invokeLogPath));

        // 5. Host delivering-listing check refuses a mismatched listing key/scope even on a live route and matching subject/row.
        {
            view.open(extStatus, extStatus.destinations.at(0));
            QVERIFY(QTest::qWaitFor([&] {
                return view.m_ready && view.m_destination == u"home"_s
                    && view.m_items.size() == 2 && view.m_items.at(0).deliveringKey() == u"dQw4w9WgXcQ"_s;
            }));
            DirectActionSelection mismatchedDelivery;
            mismatchedDelivery.route = view.m_route;
            mismatchedDelivery.serial = view.m_pageCovers.serial;
            mismatchedDelivery.detail = false;
            mismatchedDelivery.session = view.m_session;
            mismatchedDelivery.action = u"enqueue"_s;
            // Item 1's listing placed at row 0 (same subject ref, different delivering key & scope).
            mismatchedDelivery.items = {DirectActionItem::fromItem(view.m_items.at(1), 0)};
            QVERIFY(!host.resolveDirectCatalogueItems(mismatchedDelivery).has_value());

            // Fresh menu on the unchanged page queues the exact original rows in order.
            captured.clear();
            bool triggered = false;
            QTimer::singleShot(0, &view, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu) return;
                for (auto *act : menu->actions()) {
                    if (act->text() != u"Add to queue"_s) continue;
                    triggered = true;
                    act->trigger();
                    break;
                }
                menu->close();
            });
            view.showItemContextMenu({}, {{0, view.m_items.at(0)}, {1, view.m_items.at(1)}}, false);
            QVERIFY(triggered);
            QCOMPARE(captured.size(), 1);
            const auto resolved = host.resolveDirectCatalogueItems(captured.last());
            QVERIFY(resolved && resolved->size() == 2);
            QCOMPARE(resolved->at(0).deliveringKey(), u"dQw4w9WgXcQ"_s);
            QCOMPARE(resolved->at(1).deliveringKey(), u"alternate-delivery"_s);
            std::optional<QJsonObject> okReceipt;
            app.submitDirectCatalogueAction(captured.last(), [&](QJsonObject r) { okReceipt = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return okReceipt.has_value(); }));
            QVERIFY(!okReceipt->contains(u"error"_s));
            QCOMPARE(app.player()->queue().size(), 2);
            QCOMPARE(app.player()->queue().at(0).path, (MediaRef{extId, u"dQw4w9WgXcQ"_s}.toUri()));
            QCOMPARE(app.player()->queue().at(1).path, (MediaRef{extId, u"alternate-delivery"_s}.toUri()));
        }

        QVERIFY(runtime.shutdown());
    }

    // Boots an isolated RuntimeFixture to verify held delivery conflicts preserve proved public metadata without adding a second listing-of edge (~1-2s).
    void heldDeliveryConflictPreservesPublicMetadataAndSingleListingEdge()
    {
        QTemporaryDir stateRoot;
        QVERIFY(stateRoot.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot.path()));
        const QString extDir = stateRoot.filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString extId = u"example.held.conflict"_s;
        const QString helperPath = stateRoot.filePath(u"held_conflict_helper.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

binding = {}
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.held.conflict", "version": "1.0"},
              "capabilities": msg["granted"]})
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-conflict", "name": "Conflict"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
        for cap in ("catalogue", "media.resolve"):
            emit({"type": "notify", "name": "status",
                  "data": {**binding, "capability": cap, "state": "ready"}})
    elif t == "request":
        rid = msg["id"]
        m = msg.get("method")
        if m == "catalogue.page":
            items = [
                # 0: Establishes public subject PrivDeliv01 with its initial account delivery.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "PrivDeliv01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PrivDeliv01", "scope": "account"},
                    "fields": {"title": "Initial Public Song"},
                },
                # 1: Played first as a private delivery PlayFirst01 -> its own recording & listing-of.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "PlayFirst01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PlayFirst01", "scope": "account"},
                    "fields": {"title": "Played First Private Delivery"},
                },
                # 2: Conflicting checked row linking established public subject PrivDeliv01 to held delivery PlayFirst01.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "PrivDeliv01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "PlayFirst01", "scope": "account"},
                    "fields": {
                        "title": "Established public subject, another delivery",
                        "identifiers": ["isrc:USRC17607839"],
                    },
                },
                # 3: Used to test canonical same-as target grouping on a held listing.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "SameAsSubj1"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "SameAsDelv1", "scope": "account"},
                    "fields": {"title": "Same-As Canonical Subject"},
                },
                # 4: Second distinct recording to link via same-as or non-equivalent conflict.
                {
                    "ref": {"service": "youtube", "item": "video", "key": "MultiSubj01"},
                    "subject_kind": "recording", "scope": "public",
                    "listing": {"service": "youtube-music", "item": "video", "key": "MultiDelv01", "scope": "account"},
                    "fields": {"title": "Multi Target Public Subject"},
                },
            ]
            pres = {"pm_version": 1, "components": [{"type": "list", "rows": [0, 1, 2, 3, 4]}]}
            emit({"type": "reply", "id": rid, "result": {**binding, "items": items, "next": None, "presentation": pres}})
        else:
            emit({"type": "reply", "id": rid, "error": {**binding, "code": "unknown_method"}})
)PY";
        {
            QFile f(helperPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(script), script.size());
            QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, u"Held Conflict"_s}, {u"version"_s, u"1.0"_s},
                {u"executable"_s, helperPath}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{capability}},
                {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        }

        domain::GenerationId gen = domain::GenerationId::mint();
        std::optional<domain::CorePath> corePath;
        std::optional<domain::HistoryPath> historyPath;
        QVERIFY(initializeIsolatedGeneration(gen, corePath, historyPath));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start({}, 10000, &gen), qPrintable(runtime.startupError()));
        auto &app = runtime.core();
        auto &host = *app.extensionHost();
        auto &client = runtime.client();
        QVERIFY(QTest::qWaitFor([&] { return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
        QVERIFY2(host.setEnabled(extId, true, false, {capability}), qPrintable(host.lastError()));
        QVERIFY(host.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &st : host.extensions()) {
                if (st.id != extId) continue;
                return std::ranges::any_of(st.readiness, [](const auto &r) {
                    return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                });
            }
            return false;
        }));

        RouteReplies route(host);
        host.openCatalogueRoute(route.route, route.next(), extId, u"home"_s);
        QVERIFY(route.ready());
        const auto &pageItems = route.page().items;
        QCOMPARE(pageItems.size(), 5);
        const auto session = route.reply->value->session;
        const auto routing = host.serviceRouting();

        const auto acceptedListingOfCount = [&](const std::string &listingId) {
            return querySqlStr(corePath->filePath(), QStringLiteral(
                "SELECT count(*) FROM link_key lk JOIN identity i ON i.rid=lk.from_rid "
                "WHERE i.public_id='%1' AND lk.relation='listing-of' AND lk.state=3")
                .arg(QString::fromStdString(listingId)));
        };

        const auto revision = [&] {
            return querySqlStr(corePath->filePath(), u"SELECT revision FROM ops_catalogue_revision"_s);
        };
        const auto before = revision();
        QVERIFY(!before.isEmpty());

        // 1. Admit checked public subject PrivDeliv01 -> recPub, lst0.
        const auto cat0 = admitCatalogueSync(client, route.select(0));
        QVERIFY2(cat0 && cat0->observation, cat0 ? "" : cat0.error().detail.c_str());
        const std::string recPub = cat0->observation->subject;

        QVERIFY(cat0->catalogueChanged);
        QCOMPARE(revision(), before);
        const auto refresh = admitCatalogueSync(client, route.select(0));
        QVERIFY(refresh && refresh->observation && refresh->changed && refresh->catalogueChanged);
        QCOMPARE(refresh->observation->subject, recPub);
        QCOMPARE(refresh->observation->listing, cat0->observation->listing);
        QVERIFY(refresh->observation->evidence != cat0->observation->evidence);
        QCOMPARE(revision(), before);

        // 2. Admit private delivery PlayFirst01 via playback -> recPriv, lstPriv (recPriv != recPub).
        const auto proj1 = projectTrackFromItem(extId, session.connection.id, routing.get(), pageItems[1], true);
        QVERIFY(proj1.has_value());
        std::optional<AppCore::LocalFileAdmissionResult> played1;
        app.admitExtensionTracks(&app, {*proj1}, [&](auto result) { played1 = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return played1.has_value(); }));
        QCOMPARE(played1->items.size(), 1);
        QVERIFY(played1->items.first().track && played1->items.first().track->localCatalogue);
        const std::string recPriv = played1->items.first().track->localCatalogue->recording.toStdString();
        const std::string lstPriv = played1->items.first().track->extensionListingId.toStdString();
        QVERIFY(!recPriv.empty() && !lstPriv.empty());
        QVERIFY(recPub != recPriv);
        QCOMPARE(acceptedListingOfCount(lstPriv), u"1"_s);

        QCOMPARE(revision(), before);

        // 3. Checked row linking established public subject PrivDeliv01 to held delivery PlayFirst01:
        //    (a) admits proved public catalogue metadata onto recPub,
        //    (b) keeps lstPriv on recPriv,
        //    (c) adds no second accepted listing-of edge and rewrites no held ID.
        const auto conflict = admitCatalogueSync(client, route.select(2));
        QVERIFY2(conflict && conflict->observation, conflict ? "" : conflict.error().detail.c_str());
        QCOMPARE(conflict->observation->subject, recPub);
        QVERIFY(conflict->observation->listing.empty());
        QCOMPARE(acceptedListingOfCount(lstPriv), u"1"_s);

        {
            const auto core = domain::CoreStore::open(*corePath);
            QVERIFY(core);
            const auto heldTarget = core->recordingForHeldListing(lstPriv);
            QVERIFY(heldTarget && *heldTarget);
            QCOMPARE(**heldTarget, recPriv);

            const auto evs = core->evidenceFor(recPub, "catalogue-metadata/1", 10);
            QVERIFY(evs && evs->size() >= 2);
            bool foundUpdatedTitle = false;
            for (const auto &ev : *evs) {
                const auto body = md::decodeRecord(ev.body);
                const auto *val = md::member(body, "value");
                const auto *fields = val ? md::member(*val, "fields") : nullptr;
                if (fields && md::textMember(*fields, "title") == "Established public subject, another delivery") {
                    foundUpdatedTitle = true;
                }
            }
            QVERIFY(foundUpdatedTitle);

            // Stated public subject identifier was also admitted onto recPub.
            const auto isrcHeads = core->linkHeads({recPub, "identified-by", domain::LiteralTarget{"isrc:USRC17607839"}});
            QVERIFY(isrcHeads && isrcHeads->state == domain::LinkState::Candidate);

            // Playback lookup for PlayFirst01 still resolves to lstPriv -> recPriv.
            const auto lookup = resolveExtensionObservation(*core, *routing, *proj1);
            QVERIFY(lookup.found());
            QCOMPARE(lookup.listingId, lstPriv);
            QCOMPARE(lookup.recordingId, recPriv);
        }

        // Admit initial subjects/listings for SameAsSubj1 and MultiSubj01 before direct Core setup.
        const auto cat3 = admitCatalogueSync(client, route.select(3));
        QVERIFY2(cat3 && cat3->observation, cat3 ? "" : cat3.error().detail.c_str());
        const std::string sameAsRec1 = cat3->observation->subject;
        const std::string sameAsLst = cat3->observation->listing;

        const auto cat4 = admitCatalogueSync(client, route.select(4));
        QVERIFY2(cat4 && cat4->observation, cat4 ? "" : cat4.error().detail.c_str());
        const std::string multiRec1 = cat4->observation->subject;
        const std::string multiLst = cat4->observation->listing;

        QVERIFY(runtime.shutdown());

        // 4. Direct Core checks: chromaprint pair-bound rejection, same-as canonical grouping, and >1 conflicting targets.
        {
            std::optional<domain::CoreResult<void>> opened;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
                [&](auto r) { opened = std::move(r); });
            QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }));
            QVERIFY2(*opened, *opened ? "" : opened->error().detail.c_str());

            const auto submitSync = [&](domain::CoreCommand cmd) -> domain::CoreResult<domain::CoreCommandOutcome> {
                std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
                const auto ok = owner.submit(this, std::move(cmd), [&](auto r) { out = std::move(r); });
                if (!ok) return std::unexpected(ok.error());
                if (!QTest::qWaitFor([&] { return out.has_value(); }))
                    return std::unexpected(domain::CoreError{domain::CoreErrorCode::Rejected, "Timed out waiting for CoreCommand"});
                return std::move(*out);
            };

            const auto coreRead = domain::CoreStore::open(*corePath);
            QVERIFY(coreRead);
            const auto install = coreRead->installation();
            QVERIFY(install);
            const std::string origin = install->writerOrigin;

            const auto makeLink = [&](std::string_view from, std::string_view rel, std::string_view to) {
                auto body = md::object();
                md::setMember(body, "id", md::stringValue(md::TypeId::mint("link").format()));
                md::setMember(body, "from", md::stringValue(from));
                md::setMember(body, "to", md::stringValue(to));
                md::setMember(body, "relation", md::stringValue(rel));
                md::setMember(body, "state", md::stringValue("accepted"));
                md::setMember(body, "supersedes", md::Value{md::Value::Array{}});
                md::setMember(body, "at", md::Value{std::uint64_t{1000}});
                md::setMember(body, "origin", md::stringValue(origin));
                return body;
            };
            const auto makeAnchor = [](std::string_view id) {
                auto body = md::object();
                md::setMember(body, "id", md::stringValue(id));
                return body;
            };

            const auto initialSources = owner.sourceIndex();
            QVERIFY(initialSources);
            const auto held = initialSources->find(recPriv);
            QVERIFY(held && held->sources.size() == 1);
            QCOMPARE(held->sources.front().accepted.id, lstPriv);
            const auto beforeFingerprint = revision();
            QVERIFY(!beforeFingerprint.isEmpty());

            // 4a. Chromaprint writer keeps its pair-bound rejection for (lstPriv, recPub), while accepting (lstPriv, recPriv).
            domain::AdmitListingChromaprint badFp;
            badFp.listing = lstPriv;
            badFp.recording = recPub;
            badFp.algorithm = 2;
            badFp.durationMs = 180000;
            badFp.fingerprint = {0x01, 0x02, 0x03, 0x04};
            badFp.at = 1700000001000LL;
            const auto badFpRes = submitSync({md::TypeId::mint("cmd").format(), badFp, {}});
            QVERIFY(!badFpRes.has_value());
            QCOMPARE(QString::fromStdString(badFpRes.error().detail),
                     u"Held listing already belongs to a different recording"_s);

            domain::AdmitListingChromaprint okFp = badFp;
            okFp.recording = recPriv;
            const auto okFpRes = submitSync({md::TypeId::mint("cmd").format(), okFp, {}});
            QVERIFY2(okFpRes.has_value(), okFpRes ? "" : okFpRes.error().detail.c_str());

            QCOMPARE(revision(), beforeFingerprint);

            // 4b. Two accepted listing-of edges whose targets are linked by same-as count as ONE canonical target.
            const std::string sameAsRec2 = md::TypeId::mint("recording").format();
            const auto &saFrom = sameAsRec1 < sameAsRec2 ? sameAsRec1 : sameAsRec2;
            const auto &saTo = sameAsRec1 < sameAsRec2 ? sameAsRec2 : sameAsRec1;
            domain::AdmitCatalogue sameAsBatch;
            sameAsBatch.origin = origin;
            sameAsBatch.records.push_back({md::RecordKind::Recording, md::encodeRecord(makeAnchor(sameAsRec2))});
            sameAsBatch.records.push_back({md::RecordKind::Link, md::encodeRecord(makeLink(saFrom, "same-as", saTo))});
            sameAsBatch.records.push_back({md::RecordKind::Link, md::encodeRecord(makeLink(sameAsLst, "listing-of", sameAsRec2))});
            const auto batchRes1 = submitSync({md::TypeId::mint("cmd").format(), std::move(sameAsBatch), {}});
            QVERIFY2(batchRes1.has_value(), batchRes1 ? "" : batchRes1.error().detail.c_str());

            QVERIFY(revision().toLongLong() > beforeFingerprint.toLongLong());

            const auto afterAlias = revision();
            domain::AdmitListingChromaprint sameAsFp = okFp;
            sameAsFp.listing = sameAsLst;
            sameAsFp.recording = sameAsRec2;
            const auto sameAsFpRes = submitSync({md::TypeId::mint("cmd").format(), sameAsFp, {}});
            QVERIFY2(sameAsFpRes.has_value(), sameAsFpRes ? "" : sameAsFpRes.error().detail.c_str());

            QVERIFY(revision().toLongLong() > afterAlias.toLongLong());

            // 4c. Pre-existing non-equivalent multi-target listing (>1 canonical targets):
            //     admitListingChromaprint keeps rejecting the ambiguous pair.
            const std::string multiRec2 = md::TypeId::mint("recording").format();
            domain::AdmitCatalogue multiBatch;
            multiBatch.origin = origin;
            multiBatch.records.push_back({md::RecordKind::Recording, md::encodeRecord(makeAnchor(multiRec2))});
            multiBatch.records.push_back({md::RecordKind::Link, md::encodeRecord(makeLink(multiLst, "listing-of", multiRec2))});
            const auto batchRes2 = submitSync({md::TypeId::mint("cmd").format(), std::move(multiBatch), {}});
            QVERIFY2(batchRes2.has_value(), batchRes2 ? "" : batchRes2.error().detail.c_str());

            domain::AdmitListingChromaprint multiFp = okFp;
            multiFp.listing = multiLst;
            multiFp.recording = multiRec1;
            const auto multiFpRes = submitSync({md::TypeId::mint("cmd").format(), multiFp, {}});
            QVERIFY(!multiFpRes.has_value());
            QCOMPARE(QString::fromStdString(multiFpRes.error().detail),
                     u"Held listing has conflicting recording targets"_s);

            bool flushed = false;
            owner.flush(this, [&](bool) { flushed = true; });
            QVERIFY(QTest::qWaitFor([&] { return flushed; }));
            bool closed = false;
            owner.close([&] { closed = true; });
            QVERIFY(QTest::qWaitFor([&] { return closed; }));
        }

        // 5. Re-admit SameAsSubj1 and MultiSubj01 through catalogue admission:
        //    same-as targets stay one canonical recording; non-equivalent >1 targets omit only the listing pair.
        {
            RuntimeFixture runtime2;
            QVERIFY2(runtime2.start({}, 10000, &gen), qPrintable(runtime2.startupError()));
            auto &host2 = *runtime2.core().extensionHost();
            auto &client2 = runtime2.client();
            QVERIFY(QTest::qWaitFor([&] { return host2.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool(); }));
            QVERIFY(host2.handleIpc(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
            QVERIFY(QTest::qWaitFor([&] {
                for (const auto &st : host2.extensions()) {
                    if (st.id != extId) continue;
                    return std::ranges::any_of(st.readiness, [](const auto &r) {
                        return r.capability == capability && r.state == ExtensionReadiness::State::Ready;
                    });
                }
                return false;
            }));

            RouteReplies route2(host2);
            host2.openCatalogueRoute(route2.route, route2.next(), extId, u"home"_s);
            QVERIFY(route2.ready());

            const auto sameAsObs = admitCatalogueSync(client2, route2.select(3));
            QVERIFY2(sameAsObs && sameAsObs->observation, sameAsObs ? "" : sameAsObs.error().detail.c_str());
            QCOMPARE(sameAsObs->observation->subject, sameAsRec1);
            QCOMPARE(sameAsObs->observation->listing, sameAsLst);
            QCOMPARE(acceptedListingOfCount(sameAsLst), u"2"_s);

            const auto multiObs = admitCatalogueSync(client2, route2.select(4));
            QVERIFY2(multiObs && multiObs->observation, multiObs ? "" : multiObs.error().detail.c_str());
            QCOMPARE(multiObs->observation->subject, multiRec1);
            QVERIFY(multiObs->observation->listing.empty());
            QCOMPARE(acceptedListingOfCount(multiLst), u"2"_s);

            QVERIFY(runtime2.shutdown());
        }

        QString mdErr;
        QVERIFY2(exportCoreRecordsAndVerifyMdcheck(corePath->filePath(), stateRoot.filePath(u"held-conflict.mlb"_s), &mdErr),
                 qPrintable(mdErr));
    }
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi);
    QTEST_SET_MAIN_SOURCE_PATH
    const auto arguments = app.arguments();
    if (arguments.size() == 10 && arguments[1] == u"--replay-observation"_s)
        return replayInNewProcess(arguments);
    ExtensionCatalogueTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_extension_catalogue.moc"
