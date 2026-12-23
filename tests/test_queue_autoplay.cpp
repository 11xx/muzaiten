#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#include "runtime/QueueSession.h"
#undef private
#include "RuntimeFixture.h"
#include "TestJsonQt.h"
#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "musicdata/TypeId.h"
#include "player/PlayerCore.h"
#include "runtime/RuntimeIpcV2.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUrl>

namespace {
QJsonObject toQObj(const muzaiten::native::Json &j)
{
    return QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(j)).object();
}
QJsonArray toQArr(const muzaiten::native::Json &j)
{
    return QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(j)).array();
}
muzaiten::native::Json fromQObj(const QJsonObject &o)
{
    return muzaiten::jsonqt::parseJsonObject(QJsonDocument(o).toJson(QJsonDocument::Compact))
        .value_or(muzaiten::native::Json::object());
}
muzaiten::native::Json fromQArr(const QJsonArray &a)
{
    return muzaiten::jsonqt::parseJsonArray(QJsonDocument(a).toJson(QJsonDocument::Compact))
        .value_or(muzaiten::native::Json::array());
}
} // namespace

using namespace Qt::StringLiterals;

class QueueAutoplayTest final : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> root;
    std::unique_ptr<RuntimeFixture> runtime;
    QVector<Track> library;

    void start()
    {
        runtime = std::make_unique<RuntimeFixture>();
        QVERIFY2(runtime->start(), qPrintable(runtime->startupError()));
        auto &core = runtime->core();
        for (int i = 0; i < 18; ++i) {
            Track t;
            const QString fname = u"track-%1.flac"_s.arg(i);
            const QString fpath = root->filePath(fname);
            t.parentDir = root->path().toStdString();
            t.filename = fname.toStdString();
            t.path = fpath.toStdString();
            t.artistName = t.albumArtistName = "Artist " + std::to_string(i);
            t.albumTitle = "Album " + std::to_string(i);
            t.title = "Song " + std::to_string(i);
            t.codec = "flac";
            t.durationMs = 180000;
            QFile file(fpath);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QVERIFY(core.database()->upsertTrack(t));
            library.append(t);
        }
        core.setRadioBatchSize(4);
    }

    QJsonObject load(const QJsonObject &args = {})
    {
        return toQObj(runtime->core().m_runtimeIpcV2->dispatch("queue-load-more", fromQObj(args), "test", 1).value());
    }

    QString extensionMediaUri(const QString &extensionId)
    {
        const QString mediaDir = root->filePath(u"data/extensions-data/"_s + extensionId);
        if (!QDir().mkpath(mediaDir)) return {};
        const QString mediaPath = QDir(mediaDir).filePath(u"track-0.flac"_s);
        QFile mediaFile(mediaPath);
        if (!mediaFile.open(QIODevice::WriteOnly)) return {};
        mediaFile.close();
        return QUrl::fromLocalFile(mediaPath).toString();
    }

private slots:
    void init()
    {
        root = std::make_unique<QTemporaryDir>();
        QVERIFY(root->isValid());
        qputenv("MUZAITEN_STATE_ROOT", root->path().toUtf8());
    }

    void cleanup()
    {
        runtime.reset();
        library.clear();
        root.reset();
    }

    void manualSingleSeedPreservesOccurrenceAndPosition()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        QCOMPARE(core.queueAutoplaySource(), std::string{});
        player->appendAndPlay(library[0]);
        player->backend()->seek(24000);
        const auto id = player->currentTrack().queueOccurrenceId;
        const auto playback = player->currentPlaybackSessionId();
        QVERIFY(!core.queueAutoplay());
        QCOMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        const auto stBefore = toQObj(core.ipcStatus());
        QVERIFY(stBefore[u"queue_can_generate"_s].toBool());
        QCOMPARE(stBefore[u"queue"_s].toObject()[u"queue_autoplay_source"_s].toString(), u"Local Radio"_s);
        QVERIFY(!load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QCOMPARE(player->queue().size(), std::size_t{1});
        const auto loadStart = load();
        QVERIFY(loadStart[u"loading"_s].toBool());
        QCOMPARE(loadStart[u"queue_autoplay_source"_s].toString(), u"Local Radio"_s);
        load();
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{5});
        QCOMPARE(player->currentTrack().queueOccurrenceId, id);
        QCOMPARE(player->currentPlaybackSessionId(), playback);
        QCOMPARE(player->backend()->position(), 24000);
        QCOMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        QVERIFY(!player->radioActive());
        const auto &generated = core.m_queueSession->generatedOccurrenceIds();
        QVERIFY(!generated.contains(id));
        for (std::size_t i = 1; i < player->queue().size(); ++i) {
            const auto &row = player->queue()[i];
            QVERIFY(generated.contains(row.queueOccurrenceId));
            QVERIFY(row.path != library[0].path);
        }
        const Track firstPickTrack = player->queue()[1];
        const auto firstPick = firstPickTrack.queueOccurrenceId;
        // User-queueing a track with the same path as an existing generated pick
        // must keep is_generated scoped strictly per occurrence_id.
        core.submitQueueTracks({firstPickTrack}, AppCore::QueuePlacement::Append);
        QCOMPARE(player->queue()[1].path, firstPickTrack.path);
        QVERIFY(!generated.contains(player->queue()[1].queueOccurrenceId));
        QCOMPARE(player->queue()[2].queueOccurrenceId, firstPick);

        const auto queueResp = toQObj(core.dispatchIpcCommand("queue", muzaiten::native::Json::object(), "test", 1));
        QCOMPARE(queueResp[u"queue_autoplay_source"_s].toString(), u"Local Radio"_s);
        const auto tracksJson = queueResp[u"tracks"_s].toArray();
        QCOMPARE(static_cast<std::size_t>(tracksJson.size()), player->queue().size());
        QVERIFY(!tracksJson[0].toObject().value(u"is_generated"_s).toBool());
        QVERIFY(!tracksJson[1].toObject().value(u"is_generated"_s).toBool());
        QCOMPARE(tracksJson[1].toObject().value(u"path"_s).toString(), QString::fromStdString(firstPickTrack.path));
        QCOMPARE(tracksJson[2].toObject().value(u"path"_s).toString(), QString::fromStdString(firstPickTrack.path));
        QVERIFY(tracksJson[2].toObject().value(u"is_generated"_s).toBool());
    }

    void staleTailAndPlayNextCancelPreparedBatch()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        player->appendAndPlay(library[0]);
        core.requestMoreDynamicQueueTracks();
        QVERIFY(core.dynamicQueueLoading());
        player->appendTracks({library[1]});
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{2});
        core.requestMoreDynamicQueueTracks();
        player->playTracksNext({library[2]});
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{3});
        QCOMPARE(player->queue()[1].path, library[2].path);
        QCOMPARE(player->queue().back().path, library[1].path);
        core.setQueueAutoplay(true);
        QTRY_COMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue()[1].path, library[2].path);
        QCOMPARE(player->queue()[2].path, library[1].path);
    }

    void repeatAndStopAfterFenceAutomaticWork()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        player->appendAndPlay(library[0]);
        core.setQueueAutoplay(true);
        QVERIFY(core.dynamicQueueLoading());
        player->setRepeatMode(RepeatMode::All);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{1});
        player->setRepeatMode(RepeatMode::Off);
        core.maybeTopUpDynamicQueue(0);
        QVERIFY(core.dynamicQueueLoading());
        player->armStopAfterCompletions(1);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{1});
        player->cancelStopAfter();
        QTRY_COMPARE(player->queue().size(), std::size_t{5});
    }

    void looseFileAndUnknownCursorStayManual()
    {
        start();
        auto &core = runtime->core();
        Track loose;
        loose.path = root->filePath(u"loose.flac"_s).toStdString();
        core.player()->resetQueue({loose}, 0);
        QVERIFY(!core.queueCanGenerate());
        QVERIFY(!load()[u"loading"_s].toBool());
        core.player()->resetQueue({library[0]}, 0);
        core.player()->playAt(0);
        AppCore::DynamicQueueContinuation cont;
        cont.kind = "unknown";
        cont.nextCursor = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        cont.tail = core.player()->queue()[0].queueOccurrenceId;
        core.m_dynamicQueueContinuation = cont;
        core.setQueueAutoplay(true);
        const auto serial = core.m_queueRequestSerial;
        QVERIFY(!load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QCOMPARE(core.m_queueRequestSerial, serial);
        load();
        QCOMPARE(core.m_queueRequestSerial, serial + 1);
    }

    void explicitRadioUsesTemporaryAutoplay()
    {
        start();
        auto &core = runtime->core();
        core.player()->appendAndPlay(library[0]);
        const auto id = core.player()->currentTrack().queueOccurrenceId;
        QVERIFY(core.startRadio(library[0].path));
        QVERIFY(core.queueAutoplay());
        core.setQueueAutoplay(false);
        QTRY_VERIFY(!core.radioLoading());
        QCOMPARE(core.player()->currentTrack().queueOccurrenceId, id);
        QCOMPARE(core.player()->queue().size(), std::size_t{4});
        for (std::size_t i = 1; i < core.player()->queue().size(); ++i)
            QVERIFY(core.m_queueSession->generatedOccurrenceIds().contains(
                core.player()->queue()[i].queueOccurrenceId));
        core.maybeTopUpRadioQueue();
        QVERIFY(!core.radioLoading());
        core.setQueueAutoplay(true);
        core.stopRadio();
        QVERIFY(!core.queueAutoplay());
    }

    void mixedQueueUsesOnlyTheTailAccountAndHonorsPaging()
    {
        const auto id = u"fixture.queue.radio"_s;
        const auto dir = root->filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(dir));
        QFile script(root->filePath(u"radio.py"_s));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(R"PY(#!/usr/bin/python3
import json, sys
owner, log = sys.argv[1:]
failed = False
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method.startswith("radio."):
            with open(log, "a") as out:
                print(method, file=out)
        if method == "radio.start" and not failed:
            failed = True
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        elif method == "radio.start" and p["seed"] == dict(kind="item", id="seed"):
            send("reply", id=rid, result=dict(context, session_id="s", next_cursor="next",
                tracks=[dict(item="seed", title="Seed"), dict(item="one", title="One")]))
        elif method == "radio.next" and p["session_id"] == "s" and p["cursor"] == "next":
            send("reply", id=rid, result=dict(context, session_id="s", tracks=[dict(item="two", title="Two")]))
        elif method == "catalogue.detail":
            root = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Playlist"))
            ref = dict(service="test-music", item="recording", key="member")
            row = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title="Member"),
                       listing=dict(ref, scope="account", playable=True))
            send("reply", id=rid, result=dict(context, item=root, items=[row, row], collection_kind="finite"))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QFile log(root->filePath(u"radio.log"_s));
        const auto service = u"test-music"_s;
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Radio fixture"_s}, {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, script.fileName()}, {u"args"_s, QJsonArray{id, log.fileName()}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"radio"_s}},
            {u"services"_s, QJsonArray{service}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile file(QDir(dir).filePath(id + u".extension.json"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(manifest).toJson());
        file.close();
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        const std::string idStd = id.toStdString();
        QTRY_VERIFY(toQObj(host->handleIpc("extensions-status", muzaiten::native::Json::object()))[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(idStd, true, false, {"radio"}));
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, id}})))[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(idStd).empty());
        Track remote;
        remote.path = MediaRef{idStd, "seed"}.toUri();
        remote.title = "Seed";
        remote.extensionConnectionId = host->activeConnectionId(idStd);
        QTRY_VERIFY(host->readyTrackSession(remote, "catalogue"));
        QTRY_VERIFY(host->readyTrackSession(remote, "radio"));
        player->resetQueue({remote, library[1]}, 0);
        QCOMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        load();
        QTRY_COMPARE(player->queue().size(), std::size_t{6});
        QVERIFY(!log.exists());
        player->resetQueue({library[1], remote}, 0);
        QCOMPARE(core.queueAutoplaySource(), std::string("Radio fixture"));
        const auto seed = player->queue().back().queueOccurrenceId;
        const auto extLoad = load();
        QVERIFY(extLoad[u"loading"_s].toBool());
        QCOMPARE(extLoad[u"queue_autoplay_source"_s].toString(), u"Radio fixture"_s);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{2});
        QVERIFY(core.queueCanGenerate());
        load();
        load();
        QTRY_COMPARE(player->queue().size(), std::size_t{3});
        QCOMPARE(player->queue()[1].queueOccurrenceId, seed);
        QCOMPARE(player->queue().back().title, std::string("One"));
        QCOMPARE(core.queueContinuationKind(), std::string("generated"));
        QCOMPARE(core.queueAutoplaySource(), std::string("Radio fixture"));
        const auto extQueue = toQObj(core.dispatchIpcCommand("queue", muzaiten::native::Json::object(), "test", 1));
        QCOMPARE(extQueue[u"queue_autoplay_source"_s].toString(), u"Radio fixture"_s);
        QVERIFY(!extQueue[u"tracks"_s].toArray()[1].toObject().value(u"is_generated"_s).toBool());
        QVERIFY(extQueue[u"tracks"_s].toArray()[2].toObject().value(u"is_generated"_s).toBool());
        QVERIFY(!load({{u"paging"_s, true}})[u"loading"_s].toBool());
        load();
        QTRY_COMPARE(player->queue().size(), std::size_t{4});
        QCOMPARE(player->queue().back().title, std::string("Two"));
        QVERIFY(!core.queueCanGenerate());
        QVERIFY(!core.dynamicQueueHasMore());
        QCOMPARE(core.queueAutoplaySource(), std::string("Radio fixture"));
        QVERIFY(log.open(QIODevice::ReadOnly));
        QCOMPARE(log.readAll(), QByteArray("radio.start\nradio.start\nradio.next\n"));

        const auto session = host->readyTrackSession(remote, "catalogue").value();
        player->resetQueue({remote}, 0);
        AppCore::DynamicQueueContinuation cont;
        cont.kind = "finite";
        cont.tail = player->queue().back().queueOccurrenceId;
        cont.extensionId = idStd;
        cont.connection = session.connection;
        cont.detailRef = ExtensionCatalogue::Reference{service.toStdString(), "playlist", "list"};
        cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session, *cont.detailRef,
                                                             cont.detailKind, cont.limit, "more");
        QVERIFY(!cont.nextCursor.empty());
        core.m_dynamicQueueContinuation = cont;
        QVERIFY(!core.queueAutoplay());
        QCOMPARE(core.queueAutoplaySource(), std::string{});
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{3});
        QCOMPARE(player->queue()[1].path, player->queue()[2].path);
        QVERIFY(player->queue()[1].queueOccurrenceId != player->queue()[2].queueOccurrenceId);
        QVERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[2].queueOccurrenceId));

        // A finite cursor follows the collection through deliberate Queue edits.
        player->resetQueue({library[0], remote}, 0);
        player->playAt(0);
        player->setRepeatMode(RepeatMode::One);
        cont.tail = player->queue().back().queueOccurrenceId;
        cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session, *cont.detailRef,
                                                             cont.detailKind, cont.limit, "more");
        QVERIFY(!cont.nextCursor.empty());
        core.m_dynamicQueueContinuation = cont;
        player->appendTracks({library[1]});
        QVERIFY(core.dynamicQueueHasMore());
        player->moveRows({2}, 1);
        QVERIFY(core.dynamicQueueHasMore());
        player->removeRows({1});
        player->appendTracks({library[2]});
        QVERIFY(core.dynamicQueueHasMore());
        core.maybeTopUpDynamicQueue(0);
        QVERIFY(!core.dynamicQueueLoading());
        player->setRepeatMode(RepeatMode::All);
        QTRY_COMPARE(player->queue().size(), std::size_t{5});
        QCOMPARE(player->queue()[2].title, std::string("Member"));
        QCOMPARE(player->queue()[3].title, std::string("Member"));
        QCOMPARE(player->queue()[4].path, library[2].path);
        QVERIFY(!core.dynamicQueueHasMore());
        QVERIFY(!core.queueAutoplay());
        core.m_dynamicQueueContinuation = cont;
        player->resetQueue({library[3]}, 0);
        QVERIFY(!core.dynamicQueueHasMore());
    }

    void finiteEnqueueStaysAfterSelectionAcrossTimingAndInFlight()
    {
        const auto id = u"fixture.queue.finite.timing"_s;
        const auto service = u"test-music"_s;
        const auto dir = root->filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(dir));
        const QString gatePath = root->filePath(u"gate.go"_s);
        const QString logPath = root->filePath(u"finite-timing.log"_s);
        const QString mediaUri = extensionMediaUri(id);
        QVERIFY(!mediaUri.isEmpty());
        QFile script(root->filePath(u"finite_timing.py"_s));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(R"PY(#!/usr/bin/python3
import json, os, sys, time
owner, log_path, gate_path, media_uri = sys.argv[1:]
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def row(key, title, occ=None):
    ref = dict(service="test-music", item="recording", key=key)
    out = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=title),
               listing=dict(ref, scope="account", playable=True))
    if occ is not None:
        out["occurrence_key"] = occ
    return out
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            send("reply", id=rid, result=dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2))))
        elif method == "catalogue.detail":
            cur = p.get("cursor", "")
            with open(log_path, "a") as out:
                print(cur, file=out)
            if cur == "gated-p2":
                deadline = time.monotonic() + 5.0
                while not os.path.exists(gate_path) and time.monotonic() < deadline:
                    time.sleep(0.01)
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Finite"))
            send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                 items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Finite fixture"_s}, {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, script.fileName()}, {u"args"_s, QJsonArray{id, logPath, gatePath, mediaUri}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
            {u"services"_s, QJsonArray{service}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile file(QDir(dir).filePath(id + u".extension.json"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(manifest).toJson());
        file.close();
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        const std::string idStd = id.toStdString();
        QTRY_VERIFY(toQObj(host->handleIpc("extensions-status", muzaiten::native::Json::object()))[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(idStd, true, false));
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, id}})))[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(idStd).empty());
        const auto makeExt = [&](const QString &key, const QString &title) {
            Track t;
            t.path = MediaRef{idStd, key.toStdString()}.toUri();
            t.title = title.toStdString();
            t.extensionConnectionId = host->activeConnectionId(idStd);
            return t;
        };
        const std::vector<Track> page1{makeExt(u"p1-1"_s, u"P1-1"_s), makeExt(u"p1-2"_s, u"P1-2"_s),
                                       makeExt(u"p1-3"_s, u"P1-3"_s), makeExt(u"p1-4"_s, u"P1-4"_s)};
        QTRY_VERIFY(host->readyTrackSession(page1.front(), "catalogue"));
        const auto session = host->readyTrackSession(page1.front(), "catalogue").value();
        const auto installPage1 = [&](const QString &cursor) {
            player->resetQueue(page1, 0);
            player->playAt(0);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = "finite";
            cont.extensionId = idStd;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service.toStdString(), "playlist", "pl-timing"};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor.toStdString());
            QVERIFY(!cont.nextCursor.empty());
            core.installDynamicQueueContinuation(std::move(cont));
        };
        const auto queuePaths = [&] {
            std::vector<std::string> out;
            for (const auto &row : player->queue()) out.push_back(row.path);
            return out;
        };

        // 1. Enqueue X, Y before Page 2 arrives (no eager downloading while playing P1-1).
        installPage1(u"p2"_s);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        QVERIFY(!core.dynamicQueueLoading());
        QVERIFY(!QFile::exists(logPath));
        core.dispatchIpcCommand("queue-append", fromQObj({{u"paths"_s, QJsonArray{QString::fromStdString(library[0].path)}}}), "ui", 1);
        core.dispatchIpcCommand("queue-append", fromQObj({{u"paths"_s, QJsonArray{QString::fromStdString(library[1].path)}}}), "ui", 2);
        QCoreApplication::processEvents();
        QVERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{6});
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{8});
        QVERIFY(!core.dynamicQueueHasMore());
        const std::vector<std::string> beforeArrivalPaths = queuePaths();
        QCOMPARE(beforeArrivalPaths, (std::vector<std::string>{
            page1[0].path, page1[1].path, page1[2].path, page1[3].path,
            MediaRef{idStd, "p2-1"}.toUri(), MediaRef{idStd, "p2-2"}.toUri(),
            library[0].path, library[1].path,
        }));
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().empty());

        // 2. Compare against enqueueing X, Y after Page 2 has already arrived: order must match identically.
        installPage1(u"p2"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{6});
        core.dispatchIpcCommand("queue-append", fromQObj({{u"paths"_s, QJsonArray{QString::fromStdString(library[0].path)}}}), "ui", 3);
        core.dispatchIpcCommand("queue-append", fromQObj({{u"paths"_s, QJsonArray{QString::fromStdString(library[1].path)}}}), "ui", 4);
        QCOMPARE(queuePaths(), beforeArrivalPaths);

        // 3. Enqueue X, Y while Page 2 is in flight: consumed cursor delivers directly before X, Y.
        QFile::remove(gatePath);
        installPage1(u"gated-p2"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QVERIFY(core.dynamicQueueLoading());
        core.dispatchIpcCommand("queue-append", fromQObj({{u"paths"_s, QJsonArray{QString::fromStdString(library[0].path)}}}), "ui", 5);
        core.dispatchIpcCommand("queue-append", fromQObj({{u"paths"_s, QJsonArray{QString::fromStdString(library[1].path)}}}), "ui", 6);
        QCOMPARE(player->queue().size(), std::size_t{6});
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTRY_COMPARE(player->queue().size(), std::size_t{8});
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QVERIFY(!core.dynamicQueueHasMore());
        QCOMPARE(queuePaths(), beforeArrivalPaths);
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().empty());
    }

    void finitePlayPlayNextDuplicatesEditsAndUndo()
    {
        const auto id = u"fixture.queue.finite.edits"_s;
        const auto service = u"test-music"_s;
        const auto dir = root->filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(dir));
        const QString mediaUri = extensionMediaUri(id);
        QVERIFY(!mediaUri.isEmpty());
        QFile script(root->filePath(u"finite_edits.py"_s));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(R"PY(#!/usr/bin/python3
import json, sys
owner, media_uri = sys.argv[1:]
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def row(key, title, occ=None):
    ref = dict(service="test-music", item="recording", key=key)
    out = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=title),
               listing=dict(ref, scope="account", playable=True))
    if occ is not None:
        out["occurrence_key"] = occ
    return out
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            send("reply", id=rid, result=dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2))))
        elif method == "catalogue.detail":
            cur = p.get("cursor", "")
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Edits"))
            if cur == "dup-p2":
                items = [row("dup", "Dup P2", "dup-2")]
            else:
                items = [row("p2-1", "P2-1", "p2-o1"), row("p2-2", "P2-2", "p2-o2")]
            send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite", items=items))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Finite edits"_s}, {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, script.fileName()}, {u"args"_s, QJsonArray{id, mediaUri}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
            {u"services"_s, QJsonArray{service}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile file(QDir(dir).filePath(id + u".extension.json"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(manifest).toJson());
        file.close();
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        const std::string idStd = id.toStdString();
        QTRY_VERIFY(toQObj(host->handleIpc("extensions-status", muzaiten::native::Json::object()))[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(idStd, true, false));
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, id}})))[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(idStd).empty());
        const auto makeExt = [&](const QString &key, const QString &title) {
            Track t;
            t.path = MediaRef{idStd, key.toStdString()}.toUri();
            t.title = title.toStdString();
            t.extensionConnectionId = host->activeConnectionId(idStd);
            return t;
        };
        const std::vector<Track> page1{makeExt(u"p1-1"_s, u"P1-1"_s), makeExt(u"p1-2"_s, u"P1-2"_s),
                                       makeExt(u"p1-3"_s, u"P1-3"_s), makeExt(u"p1-4"_s, u"P1-4"_s)};
        QTRY_VERIFY(host->readyTrackSession(page1.front(), "catalogue"));
        const auto session = host->readyTrackSession(page1.front(), "catalogue").value();
        const auto seed = [&](const std::vector<Track> &initial, int startIdx, const QString &cursor) {
            player->resetQueue(initial, startIdx);
            if (startIdx >= 0) player->playAt(startIdx);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = "finite";
            cont.extensionId = idStd;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service.toStdString(), "playlist", "pl-edits"};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor.toStdString());
            QVERIFY(!cont.nextCursor.empty());
            core.installDynamicQueueContinuation(std::move(cont));
        };

        // 1. Explicit Play starts Z immediately, does not eagerly download Page 2,
        // and keeps Z playing undisturbed when Page 2 splices before X, Z.
        seed(page1, 0, u"p2"_s);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        core.submitQueueTracks({library[1]}, AppCore::QueuePlacement::Play, true, 0, "ui");
        QCOMPARE(player->queueIndex(), 5);
        QCOMPARE(player->currentTrack().path, library[1].path);
        QCOMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        player->backend()->seek(15000);
        const std::string playingOcc = player->currentOccurrenceId();
        const std::string playbackSession = player->currentPlaybackSessionId();
        QCoreApplication::processEvents();
        QVERIFY(!core.dynamicQueueLoading());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{8});
        QCOMPARE(player->queueIndex(), 7);
        QCOMPARE(player->currentOccurrenceId(), playingOcc);
        QCOMPARE(player->currentPlaybackSessionId(), playbackSession);
        QCOMPARE(player->backend()->position(), 15000);
        QCOMPARE(player->queue()[4].title, std::string("P2-1"));
        QCOMPARE(player->queue()[5].title, std::string("P2-2"));
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);

        // 2. Play Next keeps priority right at the finite tail ahead of Page 2 and manual X, Y.
        player->setRepeatMode(RepeatMode::One); // hold automatic top-up while staging the boundary
        seed({page1[0], page1[1]}, 1, u"p2"_s); // playing P1-2 (tail of Page 1)
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        core.submitQueueTracks({library[2]}, AppCore::QueuePlacement::Next, false, 0, "ui");
        QCOMPARE(player->playNextInsertIndex(), 3);
        QCOMPARE(player->queue()[2].path, library[2].path);
        player->setRepeatMode(RepeatMode::Off);
        QTRY_COMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue()[2].path, library[2].path); // Play Next detour stays before Page 2
        QCOMPARE(player->playNextInsertIndex(), 3);         // Page 2 is NOT absorbed into Play Next
        QCOMPARE(player->queue()[3].title, std::string("P2-1"));
        QCOMPARE(player->queue()[4].title, std::string("P2-2"));
        QCOMPARE(player->queue()[5].path, library[0].path);
        QCOMPARE(player->queue()[6].path, library[1].path);

        // 3. Identical recordings with distinct occurrences use occurrence identity for the boundary.
        const Track dup = makeExt(u"dup"_s, u"Dup"_s);
        seed({page1[0], page1[1], page1[2], dup}, 0, u"dup-p2"_s);
        const std::string p1DupOcc = player->queue()[3].queueOccurrenceId;
        core.submitQueueTracks({dup}, AppCore::QueuePlacement::Append, false, 0, "ui");
        const std::string manualDupOcc = player->queue()[4].queueOccurrenceId;
        QVERIFY(p1DupOcc != manualDupOcc);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{6});
        QCOMPARE(player->queue()[3].queueOccurrenceId, p1DupOcc);
        QCOMPARE(player->queue()[4].path, dup.path);
        QVERIFY(player->queue()[4].queueOccurrenceId != p1DupOcc);
        QVERIFY(player->queue()[4].queueOccurrenceId != manualDupOcc);
        QCOMPARE(player->queue()[5].queueOccurrenceId, manualDupOcc);
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().empty());

        // 4. Tail remove + Undo, tail move, and Enqueue Undo/Redo across Page 2 arrival.
        seed(page1, 0, u"p2"_s);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        const std::string removedTailOcc = player->queue()[3].queueOccurrenceId;
        player->removeRows({3}, "ui");
        QCOMPARE(player->queue().size(), std::size_t{4});
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{6});
        QCOMPARE(player->queue()[3].title, std::string("P2-1"));
        QCOMPARE(player->queue()[4].title, std::string("P2-2"));
        QCOMPARE(player->queue()[5].path, library[0].path);
        // Undo restores P1-4 in its exact original slot before P2-1.
        QCOMPARE(player->undoQueueEditForActor("ui").status, PlayerCore::UndoStatus::Applied);
        QCOMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue()[3].queueOccurrenceId, removedTailOcc);
        QCOMPARE(player->queue()[4].title, std::string("P2-1"));
        QCOMPARE(player->queue()[6].path, library[0].path);
        // Next Undo removes only manual library[0], never Page 2; Redo restores it after Page 2.
        QCOMPARE(player->undoQueueEditForActor("ui").status, PlayerCore::UndoStatus::Applied);
        QCOMPARE(player->queue().size(), std::size_t{6});
        QCOMPARE(player->queue().back().title, std::string("P2-2"));
        QCOMPARE(player->redoQueueEditForActor("ui").status, PlayerCore::UndoStatus::Applied);
        QCOMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue().back().path, library[0].path);

        // Moving the loaded tail earlier keeps finite paging intact and splices after the remaining finite tail.
        seed(page1, 0, u"p2"_s);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        player->moveRows({3}, 0, "ui"); // [P1-4, P1-1, P1-2, P1-3, X]
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue()[0].title, std::string("P1-4"));
        QCOMPARE(player->queue()[3].title, std::string("P1-3"));
        QCOMPARE(player->queue()[4].title, std::string("P2-1"));
        QCOMPARE(player->queue()[5].title, std::string("P2-2"));
        QCOMPARE(player->queue()[6].path, library[0].path);
    }

    void finiteRepeatExpiredCursorRetryExhaustionAndStaleContext()
    {
        const auto id = u"fixture.queue.finite.recovery"_s;
        const auto service = u"test-music"_s;
        const auto dir = root->filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(dir));
        const QString gatePath = root->filePath(u"recovery-gate.go"_s);
        const QString logPath = root->filePath(u"finite-recovery.log"_s);
        const QString mediaUri = extensionMediaUri(id);
        QVERIFY(!mediaUri.isEmpty());
        QFile script(root->filePath(u"finite_recovery.py"_s));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(R"PY(#!/usr/bin/python3
import json, os, sys, time
owner, log_path, gate_path, media_uri = sys.argv[1:]
failed_once = False
expired_once = False
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def row(key, title, occ=None, playable=True):
    ref = dict(service="test-music", item="recording", key=key)
    out = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=title))
    if playable:
        out["listing"] = dict(ref, scope="account", playable=True)
    if occ is not None:
        out["occurrence_key"] = occ
    return out
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            send("reply", id=rid, result=dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2))))
        elif method == "catalogue.detail":
            cur = p.get("cursor", "")
            refresh = bool(p.get("refresh", False))
            with open(log_path, "a") as out:
                print(f"{cur}|refresh={int(refresh)}", file=out)
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Recovery"))
            if cur in ("buf-p2", "stale-p2"):
                deadline = time.monotonic() + 5.0
                while not os.path.exists(gate_path) and time.monotonic() < deadline:
                    time.sleep(0.01)
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
            elif cur == "empty-p2":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     next="after-empty-p3", items=[row("dead", "Unavailable", "u1", playable=False)]))
            elif cur == "after-empty-p3":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     items=[row("p3-1", "P3-1", "o7")]))
            elif cur == "fail-once":
                if not failed_once:
                    failed_once = True
                    send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
                else:
                    send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                         items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
            elif cur == "expired-p2":
                if not expired_once:
                    expired_once = True
                    send("reply", id=rid, error=dict(context, code="stale_cursor"))
                else:
                    send("reply", id=rid, error=dict(context, code="stale_cursor"))
            elif refresh and cur == "":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     next="fresh-p2",
                     items=[row("p1-1", "P1-1", "o1"), row("p1-2", "P1-2", "o2"),
                            row("p1-3", "P1-3", "o3"), row("p1-4", "P1-4", "o4")]))
            elif cur == "fresh-p2":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
            else:
                send("reply", id=rid, error=dict(context, code="unavailable"))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Finite recovery"_s}, {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, script.fileName()}, {u"args"_s, QJsonArray{id, logPath, gatePath, mediaUri}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
            {u"services"_s, QJsonArray{service}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile file(QDir(dir).filePath(id + u".extension.json"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(manifest).toJson());
        file.close();
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        const std::string idStd = id.toStdString();
        QTRY_VERIFY(toQObj(host->handleIpc("extensions-status", muzaiten::native::Json::object()))[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(idStd, true, false));
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, id}})))[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(idStd).empty());
        const auto makeExt = [&](const QString &key, const QString &title) {
            Track t;
            t.path = MediaRef{idStd, key.toStdString()}.toUri();
            t.title = title.toStdString();
            t.extensionConnectionId = host->activeConnectionId(idStd);
            return t;
        };
        const std::vector<Track> page1{makeExt(u"p1-1"_s, u"P1-1"_s), makeExt(u"p1-2"_s, u"P1-2"_s),
                                       makeExt(u"p1-3"_s, u"P1-3"_s), makeExt(u"p1-4"_s, u"P1-4"_s)};
        QTRY_VERIFY(host->readyTrackSession(page1.front(), "catalogue"));
        const auto session = host->readyTrackSession(page1.front(), "catalogue").value();
        const auto readLog = [&] {
            QFile f(logPath);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split(u'\n', Qt::SkipEmptyParts)
                                               : QStringList{};
        };
        const auto seed = [&](int startIdx, const QString &cursor, const QJsonObject &outcome = {}) {
            player->resetQueue(page1, startIdx);
            if (startIdx >= 0) player->playAt(startIdx);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = "finite";
            cont.extensionId = idStd;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service.toStdString(), "playlist", "pl-recovery"};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor.toStdString(),
                                                                 fromQObj(outcome));
            QVERIFY(!cont.nextCursor.empty());
            core.installDynamicQueueContinuation(std::move(cont));
        };

        // 1. Repeat One buffers an in-flight consumed finite page; Repeat All delivers it before X, Y without re-fetching.
        QFile::remove(gatePath);
        QFile::remove(logPath);
        seed(0, u"buf-p2"_s);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        // Advancing playback to P1-3 (index 2, within 2 of finite boundary 3) triggers automatic top-up despite X, Y.
        player->playAt(2);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        QTRY_VERIFY(core.dynamicQueueLoading());
        player->setRepeatMode(RepeatMode::One);
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{6}); // buffered, not dropped
        QVERIFY(core.dynamicQueueHasMore());
        const int callsAfterBuffer = readLog().size();
        QCOMPARE(callsAfterBuffer, 1);
        player->setRepeatMode(RepeatMode::All);
        QTRY_COMPARE(player->queue().size(), std::size_t{8});
        QCOMPARE(readLog().size(), callsAfterBuffer); // delivered from buffer, no duplicate provider fetch
        QCOMPARE(player->queue()[4].title, std::string("P2-1"));
        QCOMPARE(player->queue()[5].title, std::string("P2-2"));
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);
        player->setRepeatMode(RepeatMode::Off);

        // 2. All-unavailable page follows automatically and splices Page 3 before X, Y.
        seed(0, u"empty-p2"_s);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue()[4].title, std::string("P3-1"));
        QCOMPARE(player->queue()[5].path, library[0].path);
        QCOMPARE(player->queue()[6].path, library[1].path);

        // 3. Failed continuation sets manual retry without losing X, Y or cursor; manual retry succeeds.
        seed(0, u"fail-once"_s);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{6});
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(core.m_dynamicQueueContinuation && core.m_dynamicQueueContinuation->retryManually);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{8});
        QCOMPARE(player->queue()[4].title, std::string("P2-1"));
        QCOMPARE(player->queue()[5].title, std::string("P2-2"));
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);

        // 4. Expired cursor (stale_cursor) replays Page 1 prefix and delivers only unseen Page 2 before X, Y.
        const QJsonObject p1Outcome{
            {u"collection_kind"_s, u"finite"_s},
            {u"is_dynamic"_s, false},
            {u"next"_s, u"expired-p2"_s},
            {u"items"_s, QJsonArray{
                QJsonObject{{u"item"_s, u"p1-1"_s}, {u"occurrence_key"_s, u"o1"_s}},
                QJsonObject{{u"item"_s, u"p1-2"_s}, {u"occurrence_key"_s, u"o2"_s}},
                QJsonObject{{u"item"_s, u"p1-3"_s}, {u"occurrence_key"_s, u"o3"_s}},
                QJsonObject{{u"item"_s, u"p1-4"_s}, {u"occurrence_key"_s, u"o4"_s}},
            }},
        };
        seed(0, u"expired-p2"_s, p1Outcome);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{8});
        QVERIFY(!core.dynamicQueueHasMore());
        QCOMPARE(player->queue()[3].title, std::string("P1-4"));
        QCOMPARE(player->queue()[4].title, std::string("P2-1"));
        QCOMPARE(player->queue()[5].title, std::string("P2-2"));
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);

        // 5. After finite exhaustion on a mixed queue: Autoplay off adds nothing; Autoplay on generates
        // recommendations after local Y; subsequent Enqueue and explicit Play stay BEFORE recommendations.
        QVERIFY(!core.queueAutoplay());
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().empty());
        core.setQueueAutoplay(true);
        player->playAt(7); // playing local Y at the tail
        QTRY_VERIFY(player->queue().size() > 8);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(core.queueGeneratedStartIndex(), 8);
        const auto unusedLibraryTrack = [&] {
            std::unordered_set<std::string> queuedPaths;
            for (const auto &row : player->queue()) queuedPaths.insert(row.path);
            for (const auto &cand : library) {
                if (!queuedPaths.contains(cand.path)) return cand;
            }
            return library.last();
        };
        const Track manualAppend = unusedLibraryTrack();
        core.submitQueueTracks({manualAppend}, AppCore::QueuePlacement::Append, false, 0, "ui");
        QCOMPARE(player->queue()[8].path, manualAppend.path);
        QVERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[8].queueOccurrenceId));
        QCOMPARE(core.queueGeneratedStartIndex(), 9);
        const Track manualPlay = unusedLibraryTrack();
        core.submitQueueTracks({manualPlay}, AppCore::QueuePlacement::Play, true, 0, "ui");
        QCOMPARE(player->queue()[9].path, manualPlay.path);
        QCOMPARE(player->queueIndex(), 9);
        QVERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[9].queueOccurrenceId));
        QCOMPARE(core.queueGeneratedStartIndex(), 10);
        core.setQueueAutoplay(false);

        // 6. Stale context: replacing Queue or removing every finite occurrence drops an in-flight page safely.
        QFile::remove(gatePath);
        seed(0, u"stale-p2"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QVERIFY(core.dynamicQueueLoading());
        core.submitQueueTracks({library[7]}, AppCore::QueuePlacement::Replace, true, 0, "ui");
        QVERIFY(!core.dynamicQueueHasMore());
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTest::qWait(50);
        QCOMPARE(player->queue().size(), std::size_t{1});
        QCOMPARE(player->queue()[0].path, library[7].path);

        // Removing all finite rows while manual X remains clears continuation without delivering stale pages.
        QFile::remove(gatePath);
        seed(0, u"stale-p2"_s);
        core.submitQueueTracks({library[8]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        player->removeRows({0, 1, 2, 3}, "ui");
        QVERIFY(!core.dynamicQueueHasMore());
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTest::qWait(50);
        QCOMPARE(player->queue().size(), std::size_t{1});
        QCOMPARE(player->queue()[0].path, library[8].path);
    }

    void additiveActionsPreserveGeneratedSeparatorAndExactBoundary()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        auto *session = core.m_queueSession;
        QVERIFY(session != nullptr);

        // Single user track -> no generated boundary yet.
        player->appendAndPlay(library[0]);
        QCOMPARE(core.queueGeneratedStartIndex(), -1);
        QCOMPARE(core.queueAutoplayRun(), std::string{});
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), -1);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), QString{});
        QCOMPARE(toQObj(core.dispatchIpcCommand("queue", muzaiten::native::Json::object(), "test", 1))[u"queue_generated_start_index"_s].toInt(), -1);
        QCOMPARE(toQObj(core.dispatchIpcCommand("queue", muzaiten::native::Json::object(), "test", 1))[u"queue_autoplay_run"_s].toString(), QString{});

        // Load generated autoplay picks -> boundary at index 1 and run_... TypeID minted.
        const auto loadStart = load();
        QVERIFY(loadStart[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{5});
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        QCOMPARE(core.queueGeneratedStartIndex(), 1);
        const std::string runIdStd = core.queueAutoplayRun();
        const QString runId = QString::fromStdString(runIdStd);
        QVERIFY2(!runIdStd.empty(), "Expected opaque run_... TypeID after Autoplay generation");
        QCOMPARE(QString::fromStdString(muzaiten::musicdata::TypeId::parse(runIdStd).prefix), u"run"_s);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), 1);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), runId);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue_autoplay_run"_s].toString(), runId);
        QCOMPARE(toQObj(core.dispatchIpcCommand("queue", muzaiten::native::Json::object(), "test", 1))[u"queue_generated_start_index"_s].toInt(), 1);
        QCOMPARE(toQObj(core.dispatchIpcCommand("queue", muzaiten::native::Json::object(), "test", 1))[u"queue_autoplay_run"_s].toString(), runId);
        QCOMPARE(toQObj(core.dispatchIpcCommand("queue-slice", fromQObj({{u"offset"_s, 0}, {u"limit"_s, 2}}), "test", 1))
                     [u"queue_generated_start_index"_s].toInt(), 1);
        QCOMPARE(toQObj(core.dispatchIpcCommand("queue-slice", fromQObj({{u"offset"_s, 0}, {u"limit"_s, 2}}), "test", 1))
                     [u"queue_autoplay_run"_s].toString(), runId);

        // markQueueAsSpontaneous() on an existing spontaneous queue must NOT mint a new UUID or wipe generated IDs.
        const std::string originalQueueId = session->queueId();
        QVERIFY(!originalQueueId.empty());
        session->markQueueAsSpontaneous();
        QCOMPARE(session->queueId(), originalQueueId);
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        QCOMPARE(core.queueGeneratedStartIndex(), 1);
        QCOMPARE(core.queueAutoplayRun(), runIdStd);

        // Transitioning from "album" to "queue" via Play Next preserves generated IDs and shifts boundary to 2.
        session->setQueueIdentity("album:test", "album", 0, "Album 0", {}, /*preserveGenerated=*/true);
        QCOMPARE(session->sourceKind(), std::string("album"));
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        player->playTracksNext({library[10]});
        QCOMPARE(session->sourceKind(), std::string("queue"));
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        QCOMPARE(player->queue().size(), std::size_t{6});
        QCOMPARE(core.queueGeneratedStartIndex(), 2);
        QCOMPARE(core.queueAutoplayRun(), runIdStd);

        // Enqueuing another intended track inserts before the generated tail and shifts boundary to 3.
        core.submitQueueTracks({library[11]}, AppCore::QueuePlacement::Append);
        QCOMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        QCOMPARE(core.queueGeneratedStartIndex(), 3);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), 3);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), runId);

        // Replacing the queue DOES clear generated IDs and resets boundary and autoplay run.
        core.submitQueueTracks({library[12]}, AppCore::QueuePlacement::Replace);
        QCOMPARE(player->queue().size(), std::size_t{1});
        QVERIFY(session->generatedOccurrenceIds().empty());
        QCOMPARE(core.queueGeneratedStartIndex(), -1);
        QCOMPARE(core.queueAutoplayRun(), std::string{});
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), -1);
        QCOMPARE(toQObj(core.ipcStatus())[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), QString{});
    }

    void corruptPersistedAutoplayRunIsIgnored()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        auto *session = core.m_queueSession;
        QVERIFY(session != nullptr);

        player->appendAndPlay(library[0]);
        const auto loadStart = load();
        QVERIFY(loadStart[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QVERIFY(player->queue().size() >= 2);
        const QString liveOcc = QString::fromStdString(player->queue().back().queueOccurrenceId);
        QVERIFY(!liveOcc.isEmpty());

        const auto ids = fromQArr(QJsonArray{liveOcc});
        // Non-TypeID string is discarded.
        session->restoreEphemeralIds(ids, ids, "not-a-typeid", "autoplay");
        QCOMPARE(session->autoplayRun(), std::string{});
        QCOMPARE(core.queueAutoplayRun(), std::string{});

        // Valid TypeID with wrong prefix (not "run") is discarded.
        session->restoreEphemeralIds(ids, ids, "playlist_00000000000000000000000001", "autoplay");
        QCOMPARE(session->autoplayRun(), std::string{});
        QCOMPARE(core.queueAutoplayRun(), std::string{});

        // Valid canonical run_... TypeID is accepted.
        const std::string validRun = muzaiten::musicdata::TypeId::mint("run").format();
        session->restoreEphemeralIds(ids, ids, validRun, "autoplay");
        QCOMPARE(session->autoplayRun(), validRun);
        QCOMPARE(core.queueAutoplayRun(), validRun);
    }

    void manifestRecommendationLabelValidation()
    {
        QFile helper(root->filePath(u"helper.sh"_s));
        QVERIFY(helper.open(QIODevice::WriteOnly));
        helper.write("#!/bin/sh\nexit 0\n");
        helper.close();
        QVERIFY(helper.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        auto readManifest = [&](const QString &name, const QJsonObject &extra) {
            QJsonObject obj{
                {u"manifest_version"_s, 1},
                {u"id"_s, name},
                {u"name"_s, u"Label Fixture"_s},
                {u"version"_s, u"1.0.0"_s},
                {u"executable"_s, helper.fileName()},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{u"radio"_s}},
            };
            for (auto it = extra.constBegin(); it != extra.constEnd(); ++it) obj.insert(it.key(), it.value());
            const QString path = root->filePath(name + u".extension.json"_s);
            QFile file(path);
            const QByteArray data = QJsonDocument(obj).toJson();
            if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size())
                qFatal("Cannot prepare test extension manifest");
            file.close();
            return ExtensionManifestReader::read(path.toStdString());
        };

        const auto omitted = readManifest(u"label.omitted"_s, {});
        QVERIFY(omitted.valid);
        QCOMPARE(omitted.status.recommendationLabel, std::string{});
        QCOMPARE(toQObj(extensionStatusJson(omitted.status)).value(u"recommendation_label"_s).toString(), QString{});

        const auto bounded = readManifest(u"label.valid"_s, {{u"recommendation_label"_s, u"  Similar tracks  "_s}});
        QVERIFY(bounded.valid);
        QCOMPARE(bounded.status.recommendationLabel, std::string("Similar tracks"));
        QCOMPARE(toQObj(extensionStatusJson(bounded.status)).value(u"recommendation_label"_s).toString(), u"Similar tracks"_s);

        QVERIFY(!readManifest(u"label.nonstring"_s, {{u"recommendation_label"_s, 42}}).valid);
        QVERIFY(!readManifest(u"label.empty"_s, {{u"recommendation_label"_s, u"   "_s}}).valid);
        QVERIFY(!readManifest(u"label.toolong"_s, {{u"recommendation_label"_s, QString(49, QLatin1Char('a'))}}).valid);
        QVERIFY(!readManifest(u"label.utf8bytes"_s, {{u"recommendation_label"_s, QString(28, QChar(0x3042))}}).valid);
        QVERIFY(!readManifest(u"label.newline"_s, {{u"recommendation_label"_s, u"Similar\ntracks"_s}}).valid);
        QVERIFY(!readManifest(u"label.bidi"_s, {{u"recommendation_label"_s, u"Similar \u202Etracks"_s}}).valid);
    }

    void multiSourceMixedQueuePreferenceAndLabels()
    {
        const auto dir = root->filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(dir));
        QFile script(root->filePath(u"multi_radio.py"_s));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(R"PY(#!/usr/bin/python3
import json, sys, time
owner, log, tag, delay_ms = sys.argv[1:]
delay = int(delay_ms) / 1000.0
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account=tag, name=tag))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue", "radio"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method.startswith("radio."):
            with open(log, "a") as out:
                print(json.dumps(dict(method=method, seed=p.get("seed"), session_id=p.get("session_id"), cursor=p.get("cursor"))), file=out)
            if delay > 0:
                time.sleep(delay)
        if method == "radio.start":
            sid = p["seed"]["id"]
            send("reply", id=rid, result=dict(context, session_id=f"{tag}-{sid}", next_cursor=f"cur-{tag}",
                tracks=[dict(item=f"{tag}-rec-1", title=f"{tag} Rec 1 from {sid}")]))
        elif method == "radio.next":
            send("reply", id=rid, result=dict(context, session_id=p["session_id"],
                tracks=[dict(item=f"{tag}-rec-2", title=f"{tag} Rec 2")]))
        elif method == "catalogue.detail":
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Finite"))
            ref = dict(service=f"svc-{tag}", item="recording", key=f"{tag}-member")
            row = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=f"{tag} Member"),
                       listing=dict(ref, scope="account", playable=True))
            send("reply", id=rid, result=dict(context, item=root_item, items=[row], collection_kind="finite"))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const auto idAlpha = u"fixture.ext.alpha"_s;
        const auto idBeta = u"fixture.ext.beta"_s;
        const QString logAlphaPath = root->filePath(u"alpha.log"_s);
        const QString logBetaPath = root->filePath(u"beta.log"_s);

        auto writeExt = [&](const QString &extId, const QString &displayName, const QString &tag,
                            const QString &logPath, const QString &recLabel, int delayMs) {
            const QString service = u"svc-"_s + tag;
            QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extId}, {u"name"_s, displayName}, {u"version"_s, u"1.0.0"_s},
                {u"executable"_s, script.fileName()},
                {u"args"_s, QJsonArray{extId, logPath, tag, QString::number(delayMs)}},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
                {u"optional_capabilities"_s, QJsonArray{u"radio"_s}},
                {u"services"_s, QJsonArray{service}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                    {u"playlist"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"playlist"_s}}},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
            };
            if (!recLabel.isEmpty()) manifest.insert(u"recommendation_label"_s, recLabel);
            QFile file(QDir(dir).filePath(extId + u".extension.json"_s));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(QJsonDocument(manifest).toJson());
            file.close();
        };

        writeExt(idAlpha, u"Alpha Stream"_s, u"alpha"_s, logAlphaPath, u"Similar tracks"_s, 0);
        writeExt(idBeta, u"Beta Wave"_s, u"beta"_s, logBetaPath, {}, 250);

        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        auto setSource = [&](const QString &src) {
            return toQObj(core.m_runtimeIpcV2->dispatch(
                "queue-set-autoplay-source", fromQObj({{u"source"_s, src}}), "test", 1).value());
        };
        auto readLogLines = [](const QString &path) {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return QStringList{};
            return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        };

        const std::string idAlphaStd = idAlpha.toStdString();
        const std::string idBetaStd = idBeta.toStdString();
        QTRY_VERIFY(toQObj(host->handleIpc("extensions-status", muzaiten::native::Json::object()))[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(idAlphaStd, true, false, {"radio"}));
        QVERIFY(host->setEnabled(idBetaStd, true, false, {"radio"}));
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, idAlpha}})))[u"ok"_s].toBool());
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, idBeta}})))[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(idAlphaStd).empty());
        QTRY_VERIFY(!host->activeConnectionId(idBetaStd).empty());

        Track alpha1, alpha2, beta1;
        alpha1.path = MediaRef{idAlphaStd, "seed-a1"}.toUri();
        alpha1.title = "Alpha One";
        alpha1.extensionConnectionId = host->activeConnectionId(idAlphaStd);
        alpha2.path = MediaRef{idAlphaStd, "seed-a2"}.toUri();
        alpha2.title = "Alpha Two";
        alpha2.extensionConnectionId = host->activeConnectionId(idAlphaStd);
        beta1.path = MediaRef{idBetaStd, "seed-b1"}.toUri();
        beta1.title = "Beta One";
        beta1.extensionConnectionId = host->activeConnectionId(idBetaStd);
        QTRY_VERIFY(host->readyTrackSession(alpha1, "radio"));
        QTRY_VERIFY(host->readyTrackSession(beta1, "radio"));

        // 1. Default Automatic picks last eligible explicit origin and exposes bounded recommendation_label.
        QCOMPARE(core.queueAutoplayPreference(), std::string("auto"));
        player->resetQueue({alpha1, beta1, library[1]}, 0);
        QCOMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        QCOMPARE(core.queueAutoplayLabel(), std::string{});
        player->resetQueue({library[1], beta1, alpha1}, 0);
        QCOMPARE(core.queueAutoplaySource(), std::string("Alpha Stream"));
        QCOMPARE(core.queueAutoplayLabel(), std::string("Similar tracks"));
        const auto sources = toQArr(core.queueAutoplaySourcesJson());
        QCOMPARE(sources.size(), 4);
        QCOMPARE(sources[0].toObject()[u"id"_s].toString(), u"auto"_s);
        QCOMPARE(sources[1].toObject()[u"id"_s].toString(), u"local"_s);
        QCOMPARE(sources[2].toObject()[u"id"_s].toString(), u"extension:fixture.ext.alpha"_s);
        QCOMPARE(sources[2].toObject()[u"recommendation_label"_s].toString(), u"Similar tracks"_s);
        QCOMPARE(sources[3].toObject()[u"id"_s].toString(), u"extension:fixture.ext.beta"_s);
        QCOMPARE(sources[3].toObject()[u"recommendation_label"_s].toString(), QString{});

        // 2. Reject invalid source preferences without mutating stored preference.
        QCOMPARE(setSource(u"bogus"_s)[u"code"_s].toString(), u"invalid-request"_s);
        QCOMPARE(setSource(u"extension:INVALID!"_s)[u"code"_s].toString(), u"invalid-request"_s);
        QCOMPARE(core.queueAutoplayPreference(), std::string("auto"));

        // 3. Explicit Local Radio preference on mixed queue ending in service tracks uses latest explicit local seed.
        player->resetQueue({library[2], alpha1, beta1}, 0);
        const auto pinLocal = setSource(u"local"_s);
        QCOMPARE(pinLocal[u"source"_s].toString(), u"local"_s);
        QCOMPARE(core.queueAutoplayPreference(), std::string("local"));
        QCOMPARE(core.m_state->setting("queue.autoplay.source"), std::string("local"));
        QCOMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        QCOMPARE(core.queueAutoplayLabel(), std::string{});
        QVERIFY(load()[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{7});
        QVERIFY(readLogLines(logAlphaPath).isEmpty());
        QVERIFY(readLogLines(logBetaPath).isEmpty());
        for (std::size_t i = 3; i < player->queue().size(); ++i) {
            const auto &row = player->queue()[i];
            QVERIFY(!row.hasServiceSource());
            QVERIFY(core.m_queueSession->generatedOccurrenceIds().contains(row.queueOccurrenceId));
        }

        // 4. Explicit provider preference finds that provider's own latest playable explicit seed in mixed queue.
        player->resetQueue({alpha1, library[2], alpha2, beta1, library[3]}, 0);
        const auto pinAlpha = setSource(u"extension:fixture.ext.alpha"_s);
        QCOMPARE(pinAlpha[u"source"_s].toString(), u"extension:fixture.ext.alpha"_s);
        QCOMPARE(core.queueAutoplaySource(), std::string("Alpha Stream"));
        QCOMPARE(core.queueAutoplayLabel(), std::string("Similar tracks"));
        QVERIFY(load()[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{6});
        QCOMPARE(player->queue().back().title, std::string("alpha Rec 1 from seed-a2"));
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().contains(player->queue().back().queueOccurrenceId));
        const QStringList alphaLog = readLogLines(logAlphaPath);
        QCOMPARE(alphaLog.size(), 1);
        QCOMPARE(QJsonDocument::fromJson(alphaLog.first().toUtf8()).object()[u"seed"_s].toObject()[u"id"_s].toString(),
                 u"seed-a2"_s);
        QVERIFY(readLogLines(logBetaPath).isEmpty());

        // 5. Reselecting another provider mid-session drops previous Autoplay continuation and uses new provider's seed.
        QVERIFY(core.m_serviceRadio.has_value());
        const auto pinBeta = setSource(u"extension:fixture.ext.beta"_s);
        QCOMPARE(pinBeta[u"source"_s].toString(), u"extension:fixture.ext.beta"_s);
        QVERIFY(!core.m_serviceRadio.has_value());
        QCOMPARE(core.queueAutoplaySource(), std::string("Beta Wave"));
        QCOMPARE(core.queueAutoplayLabel(), std::string{});
        QVERIFY(load()[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), std::size_t{7});
        QCOMPARE(player->queue().back().title, std::string("beta Rec 1 from seed-b1"));
        QCOMPARE(readLogLines(logAlphaPath).size(), 1);
        QCOMPARE(readLogLines(logBetaPath).size(), 1);

        // 6. Stale reply rejection when switching preference while a recommendation request is in flight.
        player->resetQueue({library[3], beta1, alpha2}, 0);
        QCOMPARE(setSource(u"extension:fixture.ext.beta"_s)[u"source"_s].toString(), u"extension:fixture.ext.beta"_s);
        const std::size_t beforeStale = player->queue().size();
        QVERIFY(load()[u"loading"_s].toBool());
        QCOMPARE(setSource(u"extension:fixture.ext.alpha"_s)[u"source"_s].toString(), u"extension:fixture.ext.alpha"_s);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), beforeStale);

        // 7. Account/binding isolation + missing/ineligible skip with visible reason + return to Automatic.
        Track alphaWrongAccount = alpha1;
        alphaWrongAccount.extensionConnectionId = "0000000000000000000000000000dead";
        Track alphaMissing = alpha2;
        alphaMissing.missing = true;
        player->resetQueue({alphaWrongAccount, alphaMissing, library[3]}, 0);
        QCOMPARE(setSource(u"extension:fixture.ext.alpha"_s)[u"source"_s].toString(), u"extension:fixture.ext.alpha"_s);
        QVERIFY(!core.queueCanGenerate());
        QVERIFY(core.queueAutoplayReason().contains("another account"));
        QVERIFY(!load()[u"loading"_s].toBool());
        QCOMPARE(readLogLines(logAlphaPath).size(), 1);

        player->resetQueue({library[3]}, 0);
        QVERIFY(!core.queueCanGenerate());
        QCOMPARE(core.queueAutoplayReason(), std::string("No Alpha Stream track in the queue"));

        QVERIFY(host->setEnabled(idAlphaStd, false, false, {}));
        QVERIFY(!core.queueCanGenerate());
        QCOMPARE(core.queueAutoplayReason(), std::string("Alpha Stream is disabled"));
        // Switching back to Automatic restores local Autoplay immediately.
        QCOMPARE(setSource(u"auto"_s)[u"source"_s].toString(), u"auto"_s);
        QVERIFY(core.queueCanGenerate());
        QCOMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        QCOMPARE(core.queueAutoplayReason(), std::string{});

        // 8. Explicit Start Radio stays explicit and finite pages run before Autoplay even with local preference pinned.
        QVERIFY(host->setEnabled(idAlphaStd, true, false, {"radio"}));
        QVERIFY(toQObj(host->handleIpc("extensions-connect", fromQObj({{u"id"_s, idAlpha}})))[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(idAlphaStd).empty());
        alpha2.extensionConnectionId = host->activeConnectionId(idAlphaStd);
        QTRY_VERIFY(host->readyTrackSession(alpha2, "radio"));
        QCOMPARE(setSource(u"local"_s)[u"source"_s].toString(), u"local"_s);
        const auto alphaSession = host->readyTrackSession(alpha2, "radio").value();
        ExtensionRadioPage startPage;
        startPage.sessionId = "explicit-radio";
        startPage.nextCursor = "cur-exp";
        startPage.accountPin = alphaSession.connection.id;
        Track expTrack = alpha2;
        expTrack.path = MediaRef{idAlphaStd, "exp-1"}.toUri();
        expTrack.title = "Explicit Radio 1";
        startPage.tracks = {alpha2, expTrack};
        const auto started = core.startServiceRadioQueue(alphaSession, alpha2, startPage, "test");
        QVERIFY(!started.contains("error"));
        QCOMPARE(core.queueAutoplaySource(), std::string("Alpha Stream"));
        QCOMPARE(core.queueAutoplayLabel(), std::string("Similar tracks"));
        QVERIFY(core.queueCanGenerate());

        // Finite continuation takes precedence over Autoplay generation.
        const auto catSession = host->readyTrackSession(alpha2, "catalogue").value();
        player->resetQueue({library[3], alpha2}, 0);
        AppCore::DynamicQueueContinuation finiteCont;
        finiteCont.kind = "finite";
        finiteCont.tail = player->queue().back().queueOccurrenceId;
        finiteCont.extensionId = idAlphaStd;
        finiteCont.connection = catSession.connection;
        finiteCont.detailRef = ExtensionCatalogue::Reference{"svc-alpha", "playlist", "list"};
        finiteCont.nextCursor = host->seedDetailContinuationCursor(
            core.m_dynamicQueueOwner, catSession, *finiteCont.detailRef,
            finiteCont.detailKind, finiteCont.limit, "p2");
        QVERIFY(!finiteCont.nextCursor.empty());
        core.m_dynamicQueueContinuation = finiteCont;
        QCOMPARE(core.queueContinuationKind(), std::string("finite"));
        QVERIFY(!core.queueCanGenerate());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), std::size_t{3});
        QCOMPARE(player->queue().back().title, std::string("alpha Member"));
        QVERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue().back().queueOccurrenceId));
        // Once finite pages finish, pinned Local Radio becomes eligible again.
        QVERIFY(core.queueCanGenerate());
        QCOMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        QCOMPARE(toQObj(core.m_runtimeIpcV2->dispatch("ui-legacy-settings-export", muzaiten::native::Json::object(), "test", 1)
                     .value())[u"settings"_s].toObject()[u"queue.autoplay.source"_s].toString(),
                 u"local"_s);
    }

    void perOccurrenceGeneratedProvenanceSurvivesRestartAndRejectsMalformedOrManual()
    {
        start();
        QString manual0Occ, radio1Occ, radio2Occ, manual1Occ, detourOcc, auto1Occ, auto2Occ, manual2Occ, deadOcc;
        QString run1, run2;
        QString persistedQueueId;
        {
            auto &core = runtime->core();
            auto *player = core.player();
            auto *session = core.m_queueSession;
            QVERIFY(session != nullptr);

            // 1. Manual seed track.
            player->appendAndPlay(library[0]);
            manual0Occ = QString::fromStdString(player->queue().at(0).queueOccurrenceId);
            QVERIFY(!manual0Occ.isEmpty());

            // 2. First generated run (via = "radio").
            session->beginGeneratedBatch("radio", /*newRun=*/true);
            player->injectTracks({library[1], library[2]});
            QCOMPARE(player->queue().size(), std::size_t{3});
            radio1Occ = QString::fromStdString(player->queue().at(1).queueOccurrenceId);
            radio2Occ = QString::fromStdString(player->queue().at(2).queueOccurrenceId);
            run1 = QString::fromStdString(session->autoplayRun());
            QVERIFY(QueueSession::isValidEntryRunId(run1.toStdString()));

            // 3. Manual neighbor + explicit non-generated manual detour between runs.
            player->appendTracks({library[3]});
            manual1Occ = QString::fromStdString(player->queue().at(3).queueOccurrenceId);
            const std::vector<std::string> detourIds = session->enqueueEphemeral({library[4]}, /*playNext=*/false, "test");
            QCOMPARE(detourIds.size(), std::size_t{1});
            detourOcc = QString::fromStdString(detourIds.at(0));

            // 4. Second generated run (via = "autoplay", distinct run ID).
            session->beginGeneratedBatch("autoplay", /*newRun=*/true);
            player->injectTracks({library[5], library[6]});
            auto1Occ = QString::fromStdString(player->queue().at(5).queueOccurrenceId);
            auto2Occ = QString::fromStdString(player->queue().at(6).queueOccurrenceId);
            run2 = QString::fromStdString(session->autoplayRun());
            QVERIFY(QueueSession::isValidEntryRunId(run2.toStdString()));
            QVERIFY(run2 != run1);

            // 5. Trailing manual neighbor + a generated track that is removed before save.
            player->appendTracks({library[7]});
            manual2Occ = QString::fromStdString(player->queue().at(7).queueOccurrenceId);
            player->injectTracks({library[8]});
            deadOcc = QString::fromStdString(player->queue().at(8).queueOccurrenceId);
            QVERIFY(session->generatedOccurrenceIds().contains(deadOcc.toStdString()));
            player->removeRows({8});
            QCOMPARE(player->queue().size(), std::size_t{8});

            // Persist queue state and verify live-only per-occurrence provenance in both queue.state and queue.ephemeral.
            session->saveQueueState();
            session->saveCoreEphemeralIds();
            QVERIFY(RuntimeFixture::flushSettings(*core.settings()));
            persistedQueueId = QString::fromStdString(session->queueId());

            const QJsonObject persistedEphemeral = QJsonDocument::fromJson(
                QByteArray::fromStdString(core.settings()->setting("queue.ephemeral"))).object();
            QCOMPARE(persistedEphemeral.value(u"key"_s).toString(), persistedQueueId);
            const QJsonObject persistedProv = persistedEphemeral.value(u"generated_provenance"_s).toObject();
            QCOMPARE(persistedProv.size(), 4);
            QVERIFY(!persistedProv.contains(manual0Occ));
            QVERIFY(!persistedProv.contains(manual1Occ));
            QVERIFY(!persistedProv.contains(detourOcc));
            QVERIFY(!persistedProv.contains(manual2Occ));
            QVERIFY(!persistedProv.contains(deadOcc));
            QCOMPARE(persistedProv.value(radio1Occ).toObject().value(u"via"_s).toString(), u"radio"_s);
            QCOMPARE(persistedProv.value(radio1Occ).toObject().value(u"run"_s).toString(), run1);
            QCOMPARE(persistedProv.value(radio2Occ).toObject().value(u"via"_s).toString(), u"radio"_s);
            QCOMPARE(persistedProv.value(radio2Occ).toObject().value(u"run"_s).toString(), run1);
            QCOMPARE(persistedProv.value(auto1Occ).toObject().value(u"via"_s).toString(), u"autoplay"_s);
            QCOMPARE(persistedProv.value(auto1Occ).toObject().value(u"run"_s).toString(), run2);
            QCOMPARE(persistedProv.value(auto2Occ).toObject().value(u"via"_s).toString(), u"autoplay"_s);
            QCOMPARE(persistedProv.value(auto2Occ).toObject().value(u"run"_s).toString(), run2);
            QCOMPARE(persistedEphemeral.value(u"autoplay_run"_s).toString(), run2);
            QCOMPARE(persistedEphemeral.value(u"autoplay_via"_s).toString(), u"autoplay"_s);
        }

        // Full restart against the same isolated state root.
        QVERIFY(runtime->shutdown());
        runtime.reset();
        runtime = std::make_unique<RuntimeFixture>();
        QVERIFY2(runtime->start(), qPrintable(runtime->startupError()));

        auto &core = runtime->core();
        auto *player = core.player();
        auto *session = core.m_queueSession;
        QVERIFY(session != nullptr);
        QCOMPARE(session->queueId(), persistedQueueId.toStdString());
        QCOMPARE(player->queue().size(), std::size_t{8});
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        QVERIFY(!session->generatedOccurrenceIds().contains(manual0Occ.toStdString()));
        QVERIFY(!session->generatedOccurrenceIds().contains(manual1Occ.toStdString()));
        QVERIFY(!session->generatedOccurrenceIds().contains(detourOcc.toStdString()));
        QVERIFY(!session->generatedOccurrenceIds().contains(manual2Occ.toStdString()));
        QVERIFY(!session->generatedOccurrenceIds().contains(deadOcc.toStdString()));
        QCOMPARE(session->autoplayRun(), run2.toStdString());
        QCOMPARE(core.queueAutoplayRun(), run2.toStdString());

        const auto trackByOcc = [&](const QString &occ) -> Track {
            const std::string occStd = occ.toStdString();
            for (const Track &t : player->queue()) {
                if (t.queueOccurrenceId == occStd) return t;
            }
            return {};
        };

        // Verify per-occurrence playlist (act:listener) and queue (act:generated) provenance across restart.
        for (const QString &manualOcc : {manual0Occ, manual1Occ, detourOcc, manual2Occ}) {
            const Track t = trackByOcc(manualOcc);
            QVERIFY(!t.queueOccurrenceId.empty());
            const auto plProv = session->entryProvenanceForTrack(t);
            QVERIFY(plProv.has_value());
            QCOMPARE(QString::fromStdString(plProv->act), u"listener"_s);
            QVERIFY(!plProv->via.has_value());
            QVERIFY(!plProv->run.has_value());
            QVERIFY(!session->queueEntryProvenanceForTrack(t).has_value());
        }
        for (const QString &rOcc : {radio1Occ, radio2Occ}) {
            const Track t = trackByOcc(rOcc);
            const auto plProv = session->entryProvenanceForTrack(t);
            QVERIFY(plProv.has_value());
            QCOMPARE(QString::fromStdString(plProv->act), u"listener"_s);
            QVERIFY(plProv->via.has_value() && *plProv->via == "radio");
            QVERIFY(plProv->run.has_value() && QString::fromStdString(*plProv->run) == run1);
            const auto qProv = session->queueEntryProvenanceForTrack(t);
            QVERIFY(qProv.has_value());
            QCOMPARE(QString::fromStdString(qProv->act), u"generated"_s);
            QVERIFY(qProv->via.has_value() && *qProv->via == "radio");
            QVERIFY(qProv->run.has_value() && QString::fromStdString(*qProv->run) == run1);
        }
        for (const QString &aOcc : {auto1Occ, auto2Occ}) {
            const Track t = trackByOcc(aOcc);
            const auto plProv = session->entryProvenanceForTrack(t);
            QVERIFY(plProv.has_value());
            QCOMPARE(QString::fromStdString(plProv->act), u"listener"_s);
            QVERIFY(plProv->via.has_value() && *plProv->via == "autoplay");
            QVERIFY(plProv->run.has_value() && QString::fromStdString(*plProv->run) == run2);
            const auto qProv = session->queueEntryProvenanceForTrack(t);
            QVERIFY(qProv.has_value());
            QCOMPARE(QString::fromStdString(qProv->act), u"generated"_s);
            QVERIFY(qProv->via.has_value() && *qProv->via == "autoplay");
            QVERIFY(qProv->run.has_value() && QString::fromStdString(*qProv->run) == run2);
        }

        // Verify legacy settings restore (no generated_provenance key): valid via, empty via default, and corrupt via.
        const auto allEphemeral = fromQArr(QJsonArray{radio1Occ, radio2Occ, detourOcc, auto1Occ, auto2Occ, deadOcc});
        const auto allGenerated = fromQArr(QJsonArray{radio1Occ, radio2Occ, auto1Occ, auto2Occ, deadOcc});
        const std::string legacyRun = muzaiten::musicdata::TypeId::mint("run").format();

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "radio");
        QCOMPARE(session->autoplayRun(), legacyRun);
        QCOMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        QVERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(manual0Occ)).has_value());
        QVERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(detourOcc)).has_value());
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(radio1Occ));
            QVERIFY(qProv.has_value() && qProv->via == "radio" && qProv->run == legacyRun);
        }

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, {});
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(auto1Occ));
            QVERIFY(qProv.has_value() && qProv->via == "autoplay" && qProv->run == legacyRun);
        }

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "INVALID VIA!");
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(auto1Occ));
            QVERIFY(qProv.has_value() && !qProv->via.has_value() && qProv->run == legacyRun);
        }

        // Verify malformed generated_provenance shapes (non-object, bad run/via, manual/detour/dead rows).
        const muzaiten::native::Json nullProv(nullptr);
        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "radio", &nullProv);
        QVERIFY(session->autoplayRun().empty());
        const muzaiten::native::Json corruptProv("corrupt");
        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "radio", &corruptProv);
        QCOMPARE(session->autoplayRun(), std::string{});
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(radio1Occ));
            QVERIFY(qProv.has_value() && qProv->act == "generated" && !qProv->via.has_value() && !qProv->run.has_value());
        }

        const QJsonObject mixedProv{
            {radio1Occ, QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, run1}}},
            {radio2Occ, QJsonObject{{u"via"_s, u"org.example.mix"_s}, {u"run"_s, run1}}},
            {auto1Occ, QJsonObject{{u"via"_s, u"autoplay"_s}, {u"run"_s, u"playlist_00000000000000000000000001"_s}}},
            {auto2Occ, QJsonObject{{u"via"_s, u"Bad Via!"_s}, {u"run"_s, run2}}},
            {manual0Occ, QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, run1}}},
            {detourOcc, QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, run1}}},
            {deadOcc, QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, run1}}},
        };
        const auto mixedProvJson = fromQObj(mixedProv);
        session->restoreEphemeralIds(allEphemeral, allGenerated, run2.toStdString(), "autoplay", &mixedProvJson);
        QCOMPARE(session->autoplayRun(), run2.toStdString());
        QVERIFY(!session->generatedOccurrenceIds().contains(manual0Occ.toStdString()));
        QVERIFY(!session->generatedOccurrenceIds().contains(detourOcc.toStdString()));
        QVERIFY(!session->generatedOccurrenceIds().contains(deadOcc.toStdString()));
        QVERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(manual0Occ)).has_value());
        QVERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(detourOcc)).has_value());
        {
            const auto r1 = session->entryProvenanceForTrack(trackByOcc(radio1Occ));
            QVERIFY(r1 && r1->act == "listener" && r1->via == "radio" && r1->run == run1.toStdString());
            const auto r2 = session->entryProvenanceForTrack(trackByOcc(radio2Occ));
            QVERIFY(r2 && r2->act == "listener" && r2->via == "org.example.mix" && r2->run == run1.toStdString());
            // Wrong-prefix run dropped without inheriting another run; valid via retained.
            const auto a1 = session->entryProvenanceForTrack(trackByOcc(auto1Occ));
            QVERIFY(a1 && a1->act == "listener" && a1->via == "autoplay" && !a1->run.has_value());
            // Invalid via dropped; valid run retained.
            const auto a2 = session->entryProvenanceForTrack(trackByOcc(auto2Occ));
            QVERIFY(a2 && a2->act == "listener" && !a2->via.has_value() && a2->run == run2.toStdString());
        }
    }
};

QTEST_MAIN(QueueAutoplayTest)
#include "test_queue_autoplay.moc"
