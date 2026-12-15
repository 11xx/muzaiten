#include <sstream>
#define private public
#include "app/AppCore.h"
#include "runtime/QueueSession.h"
#undef private
#include "RuntimeFixture.h"
#include "core/MediaRef.h"
#include "db/Database.h"
#include "extensions/ExtensionHost.h"
#include "musicdata/TypeId.h"
#include "player/PlayerCore.h"
#include "runtime/RuntimeIpcV2.h"

#include <QTemporaryDir>
#include <QUrl>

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
            t.parentDir = root->path();
            t.filename = u"track-%1.flac"_s.arg(i);
            t.path = root->filePath(t.filename);
            t.artistName = t.albumArtistName = u"Artist %1"_s.arg(i);
            t.albumTitle = u"Album %1"_s.arg(i);
            t.title = u"Song %1"_s.arg(i);
            t.codec = u"flac"_s;
            t.durationMs = 180000;
            QFile file(t.path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QVERIFY(core.database()->upsertTrack(t));
            library.append(t);
        }
        core.setRadioBatchSize(4);
    }

    QJsonObject load(const QJsonObject &args = {})
    {
        return runtime->core().m_runtimeIpcV2->dispatch(u"queue-load-more"_s, args, u"test"_s, 1).value();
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
        QCOMPARE(core.queueAutoplaySource(), QString{});
        player->appendAndPlay(library[0]);
        player->backend()->seek(24000);
        const auto id = player->currentTrack().queueOccurrenceId;
        const auto playback = player->currentPlaybackSessionId();
        QVERIFY(!core.queueAutoplay());
        QCOMPARE(core.queueAutoplaySource(), u"Local Radio"_s);
        const auto stBefore = core.ipcStatus();
        QVERIFY(stBefore[u"queue_can_generate"_s].toBool());
        QCOMPARE(stBefore[u"queue"_s].toObject()[u"queue_autoplay_source"_s].toString(), u"Local Radio"_s);
        QVERIFY(!load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QCOMPARE(player->queue().size(), 1);
        const auto loadStart = load();
        QVERIFY(loadStart[u"loading"_s].toBool());
        QCOMPARE(loadStart[u"queue_autoplay_source"_s].toString(), u"Local Radio"_s);
        load();
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 5);
        QCOMPARE(player->currentTrack().queueOccurrenceId, id);
        QCOMPARE(player->currentPlaybackSessionId(), playback);
        QCOMPARE(player->backend()->position(), 24000);
        QCOMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        QVERIFY(!player->radioActive());
        const auto &generated = core.m_queueSession->generatedOccurrenceIds();
        QVERIFY(!generated.contains(id));
        for (const auto &row : player->queue().sliced(1)) {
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

        const auto queueResp = core.dispatchIpcCommand(u"queue"_s, {}, u"test"_s, 1);
        QCOMPARE(queueResp[u"queue_autoplay_source"_s].toString(), u"Local Radio"_s);
        const auto tracksJson = queueResp[u"tracks"_s].toArray();
        QCOMPARE(tracksJson.size(), player->queue().size());
        QVERIFY(!tracksJson[0].toObject().value(u"is_generated"_s).toBool());
        QVERIFY(!tracksJson[1].toObject().value(u"is_generated"_s).toBool());
        QCOMPARE(tracksJson[1].toObject().value(u"path"_s).toString(), firstPickTrack.path);
        QCOMPARE(tracksJson[2].toObject().value(u"path"_s).toString(), firstPickTrack.path);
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
        QCOMPARE(player->queue().size(), 2);
        core.requestMoreDynamicQueueTracks();
        player->playTracksNext({library[2]});
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 3);
        QCOMPARE(player->queue()[1].path, library[2].path);
        QCOMPARE(player->queue().last().path, library[1].path);
        core.setQueueAutoplay(true);
        QTRY_COMPARE(player->queue().size(), 7);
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
        QCOMPARE(player->queue().size(), 1);
        player->setRepeatMode(RepeatMode::Off);
        core.maybeTopUpDynamicQueue(0);
        QVERIFY(core.dynamicQueueLoading());
        player->armStopAfterCompletions(1);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 1);
        player->cancelStopAfter();
        QTRY_COMPARE(player->queue().size(), 5);
    }

    void looseFileAndUnknownCursorStayManual()
    {
        start();
        auto &core = runtime->core();
        Track loose;
        loose.path = root->filePath(u"loose.flac"_s);
        core.player()->resetQueue({loose}, 0);
        QVERIFY(!core.queueCanGenerate());
        QVERIFY(!load()[u"loading"_s].toBool());
        core.player()->resetQueue({library[0]}, 0);
        core.player()->playAt(0);
        AppCore::DynamicQueueContinuation cont;
        cont.kind = u"unknown"_s;
        cont.nextCursor = QUuid::createUuid();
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
        QCOMPARE(core.player()->queue().size(), 4);
        for (const auto &row : core.player()->queue().sliced(1))
            QVERIFY(core.m_queueSession->generatedOccurrenceIds().contains(row.queueOccurrenceId));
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
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {})[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(id, true, false, {u"radio"_s}));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, id}})[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(id).isEmpty());
        Track remote;
        remote.path = MediaRef{id, u"seed"_s}.toUri();
        remote.title = u"Seed"_s;
        remote.extensionConnectionId = host->activeConnectionId(id);
        QTRY_VERIFY(host->readyTrackSession(remote, u"catalogue"_s));
        QTRY_VERIFY(host->readyTrackSession(remote, u"radio"_s));
        player->resetQueue({remote, library[1]}, 0);
        QCOMPARE(core.queueAutoplaySource(), u"Local Radio"_s);
        load();
        QTRY_COMPARE(player->queue().size(), 6);
        QVERIFY(!log.exists());
        player->resetQueue({library[1], remote}, 0);
        QCOMPARE(core.queueAutoplaySource(), u"Radio fixture"_s);
        const auto seed = player->queue().last().queueOccurrenceId;
        const auto extLoad = load();
        QVERIFY(extLoad[u"loading"_s].toBool());
        QCOMPARE(extLoad[u"queue_autoplay_source"_s].toString(), u"Radio fixture"_s);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 2);
        QVERIFY(core.queueCanGenerate());
        load();
        load();
        QTRY_COMPARE(player->queue().size(), 3);
        QCOMPARE(player->queue()[1].queueOccurrenceId, seed);
        QCOMPARE(player->queue().last().title, u"One"_s);
        QCOMPARE(core.queueContinuationKind(), u"generated"_s);
        QCOMPARE(core.queueAutoplaySource(), u"Radio fixture"_s);
        const auto extQueue = core.dispatchIpcCommand(u"queue"_s, {}, u"test"_s, 1);
        QCOMPARE(extQueue[u"queue_autoplay_source"_s].toString(), u"Radio fixture"_s);
        QVERIFY(!extQueue[u"tracks"_s].toArray()[1].toObject().value(u"is_generated"_s).toBool());
        QVERIFY(extQueue[u"tracks"_s].toArray()[2].toObject().value(u"is_generated"_s).toBool());
        QVERIFY(!load({{u"paging"_s, true}})[u"loading"_s].toBool());
        load();
        QTRY_COMPARE(player->queue().size(), 4);
        QCOMPARE(player->queue().last().title, u"Two"_s);
        QVERIFY(!core.queueCanGenerate());
        QVERIFY(!core.dynamicQueueHasMore());
        QCOMPARE(core.queueAutoplaySource(), u"Radio fixture"_s);
        QVERIFY(log.open(QIODevice::ReadOnly));
        QCOMPARE(log.readAll(), QByteArray("radio.start\nradio.start\nradio.next\n"));

        const auto session = host->readyTrackSession(remote, u"catalogue"_s).value();
        player->resetQueue({remote}, 0);
        AppCore::DynamicQueueContinuation cont;
        cont.kind = u"finite"_s;
        cont.tail = player->queue().last().queueOccurrenceId;
        cont.extensionId = id;
        cont.connection = session.connection;
        cont.detailRef = ExtensionCatalogue::Reference{service, u"playlist"_s, u"list"_s};
        cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session, *cont.detailRef,
                                                             cont.detailKind, cont.limit, u"more"_s);
        QVERIFY(!cont.nextCursor.isNull());
        core.m_dynamicQueueContinuation = cont;
        QVERIFY(!core.queueAutoplay());
        QCOMPARE(core.queueAutoplaySource(), QString{});
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 3);
        QCOMPARE(player->queue()[1].path, player->queue()[2].path);
        QVERIFY(player->queue()[1].queueOccurrenceId != player->queue()[2].queueOccurrenceId);
        QVERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[2].queueOccurrenceId));

        // A finite cursor follows the collection through deliberate Queue edits.
        player->resetQueue({library[0], remote}, 0);
        player->playAt(0);
        player->setRepeatMode(RepeatMode::One);
        cont.tail = player->queue().last().queueOccurrenceId;
        cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session, *cont.detailRef,
                                                             cont.detailKind, cont.limit, u"more"_s);
        QVERIFY(!cont.nextCursor.isNull());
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
        QTRY_COMPARE(player->queue().size(), 5);
        QCOMPARE(player->queue()[2].title, u"Member"_s);
        QCOMPARE(player->queue()[3].title, u"Member"_s);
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
        const QString mediaUri = QUrl::fromLocalFile(root->filePath(u"track-0.flac"_s)).toString();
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
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {})[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(id, true, false));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, id}})[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(id).isEmpty());
        const auto makeExt = [&](const QString &key, const QString &title) {
            Track t;
            t.path = MediaRef{id, key}.toUri();
            t.title = title;
            t.extensionConnectionId = host->activeConnectionId(id);
            return t;
        };
        const QVector<Track> page1{makeExt(u"p1-1"_s, u"P1-1"_s), makeExt(u"p1-2"_s, u"P1-2"_s),
                                   makeExt(u"p1-3"_s, u"P1-3"_s), makeExt(u"p1-4"_s, u"P1-4"_s)};
        QTRY_VERIFY(host->readyTrackSession(page1.first(), u"catalogue"_s));
        const auto session = host->readyTrackSession(page1.first(), u"catalogue"_s).value();
        const auto installPage1 = [&](const QString &cursor) {
            player->resetQueue(page1, 0);
            player->playAt(0);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = u"finite"_s;
            cont.extensionId = id;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service, u"playlist"_s, u"pl-timing"_s};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor);
            QVERIFY(!cont.nextCursor.isNull());
            core.installDynamicQueueContinuation(std::move(cont));
        };
        const auto queuePaths = [&] {
            QStringList out;
            for (const auto &row : player->queue()) out.append(row.path);
            return out;
        };

        // 1. Enqueue X, Y before Page 2 arrives (no eager downloading while playing P1-1).
        installPage1(u"p2"_s);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        QVERIFY(!core.dynamicQueueLoading());
        QVERIFY(!QFile::exists(logPath));
        core.dispatchIpcCommand(u"queue-append"_s, {{u"paths"_s, QJsonArray{library[0].path}}}, u"ui"_s, 1);
        core.dispatchIpcCommand(u"queue-append"_s, {{u"paths"_s, QJsonArray{library[1].path}}}, u"ui"_s, 2);
        QCoreApplication::processEvents();
        QVERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 6);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 8);
        QVERIFY(!core.dynamicQueueHasMore());
        const QStringList beforeArrivalPaths = queuePaths();
        QCOMPARE(beforeArrivalPaths, (QStringList{
            page1[0].path, page1[1].path, page1[2].path, page1[3].path,
            MediaRef{id, u"p2-1"_s}.toUri(), MediaRef{id, u"p2-2"_s}.toUri(),
            library[0].path, library[1].path,
        }));
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().isEmpty());

        // 2. Compare against enqueueing X, Y after Page 2 has already arrived: order must match identically.
        installPage1(u"p2"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 6);
        core.dispatchIpcCommand(u"queue-append"_s, {{u"paths"_s, QJsonArray{library[0].path}}}, u"ui"_s, 3);
        core.dispatchIpcCommand(u"queue-append"_s, {{u"paths"_s, QJsonArray{library[1].path}}}, u"ui"_s, 4);
        QCOMPARE(queuePaths(), beforeArrivalPaths);

        // 3. Enqueue X, Y while Page 2 is in flight: consumed cursor delivers directly before X, Y.
        QFile::remove(gatePath);
        installPage1(u"gated-p2"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QVERIFY(core.dynamicQueueLoading());
        core.dispatchIpcCommand(u"queue-append"_s, {{u"paths"_s, QJsonArray{library[0].path}}}, u"ui"_s, 5);
        core.dispatchIpcCommand(u"queue-append"_s, {{u"paths"_s, QJsonArray{library[1].path}}}, u"ui"_s, 6);
        QCOMPARE(player->queue().size(), 6);
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTRY_COMPARE(player->queue().size(), 8);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QVERIFY(!core.dynamicQueueHasMore());
        QCOMPARE(queuePaths(), beforeArrivalPaths);
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().isEmpty());
    }

    void finitePlayPlayNextDuplicatesEditsAndUndo()
    {
        const auto id = u"fixture.queue.finite.edits"_s;
        const auto service = u"test-music"_s;
        const auto dir = root->filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(dir));
        const QString mediaUri = QUrl::fromLocalFile(root->filePath(u"track-0.flac"_s)).toString();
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
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {})[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(id, true, false));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, id}})[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(id).isEmpty());
        const auto makeExt = [&](const QString &key, const QString &title) {
            Track t;
            t.path = MediaRef{id, key}.toUri();
            t.title = title;
            t.extensionConnectionId = host->activeConnectionId(id);
            return t;
        };
        const QVector<Track> page1{makeExt(u"p1-1"_s, u"P1-1"_s), makeExt(u"p1-2"_s, u"P1-2"_s),
                                   makeExt(u"p1-3"_s, u"P1-3"_s), makeExt(u"p1-4"_s, u"P1-4"_s)};
        QTRY_VERIFY(host->readyTrackSession(page1.first(), u"catalogue"_s));
        const auto session = host->readyTrackSession(page1.first(), u"catalogue"_s).value();
        const auto seed = [&](const QVector<Track> &initial, int startIdx, const QString &cursor) {
            player->resetQueue(initial, startIdx);
            if (startIdx >= 0) player->playAt(startIdx);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = u"finite"_s;
            cont.extensionId = id;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service, u"playlist"_s, u"pl-edits"_s};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor);
            QVERIFY(!cont.nextCursor.isNull());
            core.installDynamicQueueContinuation(std::move(cont));
        };

        // 1. Explicit Play starts Z immediately, does not eagerly download Page 2,
        // and keeps Z playing undisturbed when Page 2 splices before X, Z.
        seed(page1, 0, u"p2"_s);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        core.submitQueueTracks({library[1]}, AppCore::QueuePlacement::Play, true, 0, u"ui"_s);
        QCOMPARE(player->queueIndex(), 5);
        QCOMPARE(player->currentTrack().path, library[1].path);
        QCOMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        player->backend()->seek(15000);
        const QString playingOcc = player->currentOccurrenceId();
        const QString playbackSession = player->currentPlaybackSessionId();
        QCoreApplication::processEvents();
        QVERIFY(!core.dynamicQueueLoading());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 8);
        QCOMPARE(player->queueIndex(), 7);
        QCOMPARE(player->currentOccurrenceId(), playingOcc);
        QCOMPARE(player->currentPlaybackSessionId(), playbackSession);
        QCOMPARE(player->backend()->position(), 15000);
        QCOMPARE(player->queue()[4].title, u"P2-1"_s);
        QCOMPARE(player->queue()[5].title, u"P2-2"_s);
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);

        // 2. Play Next keeps priority right at the finite tail ahead of Page 2 and manual X, Y.
        player->setRepeatMode(RepeatMode::One); // hold automatic top-up while staging the boundary
        seed({page1[0], page1[1]}, 1, u"p2"_s); // playing P1-2 (tail of Page 1)
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        core.submitQueueTracks({library[2]}, AppCore::QueuePlacement::Next, false, 0, u"ui"_s);
        QCOMPARE(player->playNextInsertIndex(), 3);
        QCOMPARE(player->queue()[2].path, library[2].path);
        player->setRepeatMode(RepeatMode::Off);
        QTRY_COMPARE(player->queue().size(), 7);
        QCOMPARE(player->queue()[2].path, library[2].path); // Play Next detour stays before Page 2
        QCOMPARE(player->playNextInsertIndex(), 3);         // Page 2 is NOT absorbed into Play Next
        QCOMPARE(player->queue()[3].title, u"P2-1"_s);
        QCOMPARE(player->queue()[4].title, u"P2-2"_s);
        QCOMPARE(player->queue()[5].path, library[0].path);
        QCOMPARE(player->queue()[6].path, library[1].path);

        // 3. Identical recordings with distinct occurrences use occurrence identity for the boundary.
        const Track dup = makeExt(u"dup"_s, u"Dup"_s);
        seed({page1[0], page1[1], page1[2], dup}, 0, u"dup-p2"_s);
        const QString p1DupOcc = player->queue()[3].queueOccurrenceId;
        core.submitQueueTracks({dup}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        const QString manualDupOcc = player->queue()[4].queueOccurrenceId;
        QVERIFY(p1DupOcc != manualDupOcc);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 6);
        QCOMPARE(player->queue()[3].queueOccurrenceId, p1DupOcc);
        QCOMPARE(player->queue()[4].path, dup.path);
        QVERIFY(player->queue()[4].queueOccurrenceId != p1DupOcc);
        QVERIFY(player->queue()[4].queueOccurrenceId != manualDupOcc);
        QCOMPARE(player->queue()[5].queueOccurrenceId, manualDupOcc);
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().isEmpty());

        // 4. Tail remove + Undo, tail move, and Enqueue Undo/Redo across Page 2 arrival.
        seed(page1, 0, u"p2"_s);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        const QString removedTailOcc = player->queue()[3].queueOccurrenceId;
        player->removeRows({3}, u"ui"_s);
        QCOMPARE(player->queue().size(), 4);
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 6);
        QCOMPARE(player->queue()[3].title, u"P2-1"_s);
        QCOMPARE(player->queue()[4].title, u"P2-2"_s);
        QCOMPARE(player->queue()[5].path, library[0].path);
        // Undo restores P1-4 in its exact original slot before P2-1.
        QCOMPARE(player->undoQueueEditForActor(u"ui"_s).status, PlayerCore::UndoStatus::Applied);
        QCOMPARE(player->queue().size(), 7);
        QCOMPARE(player->queue()[3].queueOccurrenceId, removedTailOcc);
        QCOMPARE(player->queue()[4].title, u"P2-1"_s);
        QCOMPARE(player->queue()[6].path, library[0].path);
        // Next Undo removes only manual library[0], never Page 2; Redo restores it after Page 2.
        QCOMPARE(player->undoQueueEditForActor(u"ui"_s).status, PlayerCore::UndoStatus::Applied);
        QCOMPARE(player->queue().size(), 6);
        QCOMPARE(player->queue().last().title, u"P2-2"_s);
        QCOMPARE(player->redoQueueEditForActor(u"ui"_s).status, PlayerCore::UndoStatus::Applied);
        QCOMPARE(player->queue().size(), 7);
        QCOMPARE(player->queue().last().path, library[0].path);

        // Moving the loaded tail earlier keeps finite paging intact and splices after the remaining finite tail.
        seed(page1, 0, u"p2"_s);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        player->moveRows({3}, 0, u"ui"_s); // [P1-4, P1-1, P1-2, P1-3, X]
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 7);
        QCOMPARE(player->queue()[0].title, u"P1-4"_s);
        QCOMPARE(player->queue()[3].title, u"P1-3"_s);
        QCOMPARE(player->queue()[4].title, u"P2-1"_s);
        QCOMPARE(player->queue()[5].title, u"P2-2"_s);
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
        const QString mediaUri = QUrl::fromLocalFile(root->filePath(u"track-0.flac"_s)).toString();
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
        QTRY_VERIFY(host->handleIpc(u"extensions-status"_s, {})[u"storage_ready"_s].toBool());
        QVERIFY(host->setEnabled(id, true, false));
        QVERIFY(host->handleIpc(u"extensions-connect"_s, {{u"id"_s, id}})[u"ok"_s].toBool());
        QTRY_VERIFY(!host->activeConnectionId(id).isEmpty());
        const auto makeExt = [&](const QString &key, const QString &title) {
            Track t;
            t.path = MediaRef{id, key}.toUri();
            t.title = title;
            t.extensionConnectionId = host->activeConnectionId(id);
            return t;
        };
        const QVector<Track> page1{makeExt(u"p1-1"_s, u"P1-1"_s), makeExt(u"p1-2"_s, u"P1-2"_s),
                                   makeExt(u"p1-3"_s, u"P1-3"_s), makeExt(u"p1-4"_s, u"P1-4"_s)};
        QTRY_VERIFY(host->readyTrackSession(page1.first(), u"catalogue"_s));
        const auto session = host->readyTrackSession(page1.first(), u"catalogue"_s).value();
        const auto readLog = [&] {
            QFile f(logPath);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split(u'\n', Qt::SkipEmptyParts)
                                               : QStringList{};
        };
        const auto seed = [&](int startIdx, const QString &cursor, const QJsonObject &outcome = {}) {
            player->resetQueue(page1, startIdx);
            if (startIdx >= 0) player->playAt(startIdx);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = u"finite"_s;
            cont.extensionId = id;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service, u"playlist"_s, u"pl-recovery"_s};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor,
                                                                 outcome);
            QVERIFY(!cont.nextCursor.isNull());
            core.installDynamicQueueContinuation(std::move(cont));
        };

        // 1. Repeat One buffers an in-flight consumed finite page; Repeat All delivers it before X, Y without re-fetching.
        QFile::remove(gatePath);
        QFile::remove(logPath);
        seed(0, u"buf-p2"_s);
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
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
        QCOMPARE(player->queue().size(), 6); // buffered, not dropped
        QVERIFY(core.dynamicQueueHasMore());
        const int callsAfterBuffer = readLog().size();
        QCOMPARE(callsAfterBuffer, 1);
        player->setRepeatMode(RepeatMode::All);
        QTRY_COMPARE(player->queue().size(), 8);
        QCOMPARE(readLog().size(), callsAfterBuffer); // delivered from buffer, no duplicate provider fetch
        QCOMPARE(player->queue()[4].title, u"P2-1"_s);
        QCOMPARE(player->queue()[5].title, u"P2-2"_s);
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);
        player->setRepeatMode(RepeatMode::Off);

        // 2. All-unavailable page follows automatically and splices Page 3 before X, Y.
        seed(0, u"empty-p2"_s);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 7);
        QCOMPARE(player->queue()[4].title, u"P3-1"_s);
        QCOMPARE(player->queue()[5].path, library[0].path);
        QCOMPARE(player->queue()[6].path, library[1].path);

        // 3. Failed continuation sets manual retry without losing X, Y or cursor; manual retry succeeds.
        seed(0, u"fail-once"_s);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 6);
        QVERIFY(core.dynamicQueueHasMore());
        QVERIFY(core.m_dynamicQueueContinuation && core.m_dynamicQueueContinuation->retryManually);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 8);
        QCOMPARE(player->queue()[4].title, u"P2-1"_s);
        QCOMPARE(player->queue()[5].title, u"P2-2"_s);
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
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        QTRY_COMPARE(player->queue().size(), 8);
        QVERIFY(!core.dynamicQueueHasMore());
        QCOMPARE(player->queue()[3].title, u"P1-4"_s);
        QCOMPARE(player->queue()[4].title, u"P2-1"_s);
        QCOMPARE(player->queue()[5].title, u"P2-2"_s);
        QCOMPARE(player->queue()[6].path, library[0].path);
        QCOMPARE(player->queue()[7].path, library[1].path);

        // 5. After finite exhaustion on a mixed queue: Autoplay off adds nothing; Autoplay on generates
        // recommendations after local Y; subsequent Enqueue and explicit Play stay BEFORE recommendations.
        QVERIFY(!core.queueAutoplay());
        QVERIFY(core.m_queueSession->generatedOccurrenceIds().isEmpty());
        core.setQueueAutoplay(true);
        player->playAt(7); // playing local Y at the tail
        QTRY_VERIFY(player->queue().size() > 8);
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(core.queueGeneratedStartIndex(), 8);
        const auto unusedLibraryTrack = [&] {
            QSet<QString> queuedPaths;
            for (const auto &row : player->queue()) queuedPaths.insert(row.path);
            for (const auto &cand : library) {
                if (!queuedPaths.contains(cand.path)) return cand;
            }
            return library.last();
        };
        const Track manualAppend = unusedLibraryTrack();
        core.submitQueueTracks({manualAppend}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        QCOMPARE(player->queue()[8].path, manualAppend.path);
        QVERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[8].queueOccurrenceId));
        QCOMPARE(core.queueGeneratedStartIndex(), 9);
        const Track manualPlay = unusedLibraryTrack();
        core.submitQueueTracks({manualPlay}, AppCore::QueuePlacement::Play, true, 0, u"ui"_s);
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
        core.submitQueueTracks({library[7]}, AppCore::QueuePlacement::Replace, true, 0, u"ui"_s);
        QVERIFY(!core.dynamicQueueHasMore());
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTest::qWait(50);
        QCOMPARE(player->queue().size(), 1);
        QCOMPARE(player->queue()[0].path, library[7].path);

        // Removing all finite rows while manual X remains clears continuation without delivering stale pages.
        QFile::remove(gatePath);
        seed(0, u"stale-p2"_s);
        core.submitQueueTracks({library[8]}, AppCore::QueuePlacement::Append, false, 0, u"ui"_s);
        QVERIFY(load({{u"paging"_s, true}})[u"loading"_s].toBool());
        player->removeRows({0, 1, 2, 3}, u"ui"_s);
        QVERIFY(!core.dynamicQueueHasMore());
        {
            QFile gate(gatePath);
            QVERIFY(gate.open(QIODevice::WriteOnly));
        }
        QTest::qWait(50);
        QCOMPARE(player->queue().size(), 1);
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
        QCOMPARE(core.queueAutoplayRun(), QString{});
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), -1);
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), QString{});
        QCOMPARE(core.dispatchIpcCommand(u"queue"_s, {}, u"test"_s, 1)[u"queue_generated_start_index"_s].toInt(), -1);
        QCOMPARE(core.dispatchIpcCommand(u"queue"_s, {}, u"test"_s, 1)[u"queue_autoplay_run"_s].toString(), QString{});

        // Load generated autoplay picks -> boundary at index 1 and run_... TypeID minted.
        const auto loadStart = load();
        QVERIFY(loadStart[u"loading"_s].toBool());
        QTRY_VERIFY(!core.dynamicQueueLoading());
        QCOMPARE(player->queue().size(), 5);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        QCOMPARE(core.queueGeneratedStartIndex(), 1);
        const QString runId = core.queueAutoplayRun();
        QVERIFY2(!runId.isEmpty(), "Expected opaque run_... TypeID after Autoplay generation");
        QCOMPARE(QString::fromStdString(muzaiten::musicdata::TypeId::parse(runId.toStdString()).prefix), u"run"_s);
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), 1);
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), runId);
        QCOMPARE(core.ipcStatus()[u"queue_autoplay_run"_s].toString(), runId);
        QCOMPARE(core.dispatchIpcCommand(u"queue"_s, {}, u"test"_s, 1)[u"queue_generated_start_index"_s].toInt(), 1);
        QCOMPARE(core.dispatchIpcCommand(u"queue"_s, {}, u"test"_s, 1)[u"queue_autoplay_run"_s].toString(), runId);
        QCOMPARE(core.dispatchIpcCommand(u"queue-slice"_s, {{u"offset"_s, 0}, {u"limit"_s, 2}}, u"test"_s, 1)
                     [u"queue_generated_start_index"_s].toInt(), 1);
        QCOMPARE(core.dispatchIpcCommand(u"queue-slice"_s, {{u"offset"_s, 0}, {u"limit"_s, 2}}, u"test"_s, 1)
                     [u"queue_autoplay_run"_s].toString(), runId);

        // markQueueAsSpontaneous() on an existing spontaneous queue must NOT mint a new UUID or wipe generated IDs.
        const QString originalQueueId = session->queueId();
        QVERIFY(!originalQueueId.isEmpty());
        session->markQueueAsSpontaneous();
        QCOMPARE(session->queueId(), originalQueueId);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        QCOMPARE(core.queueGeneratedStartIndex(), 1);
        QCOMPARE(core.queueAutoplayRun(), runId);

        // Transitioning from "album" to "queue" via Play Next preserves generated IDs and shifts boundary to 2.
        session->setQueueIdentity(u"album:test"_s, u"album"_s, 0, u"Album 0"_s, {}, /*preserveGenerated=*/true);
        QCOMPARE(session->sourceKind(), u"album"_s);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        player->playTracksNext({library[10]});
        QCOMPARE(session->sourceKind(), u"queue"_s);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        QCOMPARE(player->queue().size(), 6);
        QCOMPARE(core.queueGeneratedStartIndex(), 2);
        QCOMPARE(core.queueAutoplayRun(), runId);

        // Enqueuing another intended track inserts before the generated tail and shifts boundary to 3.
        core.submitQueueTracks({library[11]}, AppCore::QueuePlacement::Append);
        QCOMPARE(player->queue().size(), 7);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        QCOMPARE(core.queueGeneratedStartIndex(), 3);
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), 3);
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), runId);

        // Replacing the queue DOES clear generated IDs and resets boundary and autoplay run.
        core.submitQueueTracks({library[12]}, AppCore::QueuePlacement::Replace);
        QCOMPARE(player->queue().size(), 1);
        QVERIFY(session->generatedOccurrenceIds().isEmpty());
        QCOMPARE(core.queueGeneratedStartIndex(), -1);
        QCOMPARE(core.queueAutoplayRun(), QString{});
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_generated_start_index"_s].toInt(), -1);
        QCOMPARE(core.ipcStatus()[u"queue"_s].toObject()[u"queue_autoplay_run"_s].toString(), QString{});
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
        const QString liveOcc = player->queue().back().queueOccurrenceId;
        QVERIFY(!liveOcc.isEmpty());

        const QJsonArray ids{liveOcc};
        // Non-TypeID string is discarded.
        session->restoreEphemeralIds(ids, ids, u"not-a-typeid"_s, u"autoplay"_s);
        QCOMPARE(session->autoplayRun(), QString{});
        QCOMPARE(core.queueAutoplayRun(), QString{});

        // Valid TypeID with wrong prefix (not "run") is discarded.
        session->restoreEphemeralIds(ids, ids, u"playlist_00000000000000000000000001"_s, u"autoplay"_s);
        QCOMPARE(session->autoplayRun(), QString{});
        QCOMPARE(core.queueAutoplayRun(), QString{});

        // Valid canonical run_... TypeID is accepted.
        const QString validRun = QString::fromStdString(muzaiten::musicdata::TypeId::mint("run").format());
        session->restoreEphemeralIds(ids, ids, validRun, u"autoplay"_s);
        QCOMPARE(session->autoplayRun(), validRun);
        QCOMPARE(core.queueAutoplayRun(), validRun);
    }
};

QTEST_MAIN(QueueAutoplayTest)
#include "test_queue_autoplay.moc"
