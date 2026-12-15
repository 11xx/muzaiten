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
        QCOMPARE(player->queue()[2].path, library[2].path);
        QCOMPARE(player->queue()[3].title, u"Member"_s);
        QCOMPARE(player->queue()[4].title, u"Member"_s);
        QVERIFY(!core.dynamicQueueHasMore());
        QVERIFY(!core.queueAutoplay());
        core.m_dynamicQueueContinuation = cont;
        player->resetQueue({library[3]}, 0);
        QVERIFY(!core.dynamicQueueHasMore());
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
            manual0Occ = player->queue().at(0).queueOccurrenceId;
            QVERIFY(!manual0Occ.isEmpty());

            // 2. First generated run (via = "radio").
            session->beginGeneratedBatch(u"radio"_s, /*newRun=*/true);
            player->injectTracks({library[1], library[2]});
            QCOMPARE(player->queue().size(), 3);
            radio1Occ = player->queue().at(1).queueOccurrenceId;
            radio2Occ = player->queue().at(2).queueOccurrenceId;
            run1 = session->autoplayRun();
            QVERIFY(QueueSession::isValidEntryRunId(run1));

            // 3. Manual neighbor + explicit non-generated manual detour between runs.
            player->appendTracks({library[3]});
            manual1Occ = player->queue().at(3).queueOccurrenceId;
            const QStringList detourIds = session->enqueueEphemeral({library[4]}, /*playNext=*/false, u"test"_s);
            QCOMPARE(detourIds.size(), 1);
            detourOcc = detourIds.at(0);

            // 4. Second generated run (via = "autoplay", distinct run ID).
            session->beginGeneratedBatch(u"autoplay"_s, /*newRun=*/true);
            player->injectTracks({library[5], library[6]});
            auto1Occ = player->queue().at(5).queueOccurrenceId;
            auto2Occ = player->queue().at(6).queueOccurrenceId;
            run2 = session->autoplayRun();
            QVERIFY(QueueSession::isValidEntryRunId(run2));
            QVERIFY(run2 != run1);

            // 5. Trailing manual neighbor + a generated track that is removed before save.
            player->appendTracks({library[7]});
            manual2Occ = player->queue().at(7).queueOccurrenceId;
            player->injectTracks({library[8]});
            deadOcc = player->queue().at(8).queueOccurrenceId;
            QVERIFY(session->generatedOccurrenceIds().contains(deadOcc));
            player->removeRows({8});
            QCOMPARE(player->queue().size(), 8);

            // Persist queue state and verify live-only per-occurrence provenance in both queue.state and queue.ephemeral.
            session->saveQueueState();
            session->saveCoreEphemeralIds();
            QVERIFY(RuntimeFixture::flushSettings(*core.settings()));
            persistedQueueId = session->queueId();

            const QJsonObject persistedEphemeral = QJsonDocument::fromJson(
                core.settings()->setting(u"queue.ephemeral"_s).toUtf8()).object();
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
        QCOMPARE(session->queueId(), persistedQueueId);
        QCOMPARE(player->queue().size(), 8);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        QVERIFY(!session->generatedOccurrenceIds().contains(manual0Occ));
        QVERIFY(!session->generatedOccurrenceIds().contains(manual1Occ));
        QVERIFY(!session->generatedOccurrenceIds().contains(detourOcc));
        QVERIFY(!session->generatedOccurrenceIds().contains(manual2Occ));
        QVERIFY(!session->generatedOccurrenceIds().contains(deadOcc));
        QCOMPARE(session->autoplayRun(), run2);
        QCOMPARE(core.queueAutoplayRun(), run2);

        const auto trackByOcc = [&](const QString &occ) -> Track {
            for (const Track &t : player->queue()) {
                if (t.queueOccurrenceId == occ) return t;
            }
            return {};
        };

        // Verify per-occurrence playlist (act:listener) and queue (act:generated) provenance across restart.
        for (const QString &manualOcc : {manual0Occ, manual1Occ, detourOcc, manual2Occ}) {
            const Track t = trackByOcc(manualOcc);
            QVERIFY(!t.queueOccurrenceId.isEmpty());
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
        const QJsonArray allEphemeral{radio1Occ, radio2Occ, detourOcc, auto1Occ, auto2Occ, deadOcc};
        const QJsonArray allGenerated{radio1Occ, radio2Occ, auto1Occ, auto2Occ, deadOcc};
        const QString legacyRun = QString::fromStdString(muzaiten::musicdata::TypeId::mint("run").format());

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, u"radio"_s);
        QCOMPARE(session->autoplayRun(), legacyRun);
        QCOMPARE(session->generatedOccurrenceIds().size(), 4);
        QVERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(manual0Occ)).has_value());
        QVERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(detourOcc)).has_value());
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(radio1Occ));
            QVERIFY(qProv.has_value() && qProv->via == "radio" && qProv->run == legacyRun.toStdString());
        }

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, QString{});
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(auto1Occ));
            QVERIFY(qProv.has_value() && qProv->via == "autoplay" && qProv->run == legacyRun.toStdString());
        }

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, u"INVALID VIA!"_s);
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(auto1Occ));
            QVERIFY(qProv.has_value() && !qProv->via.has_value() && qProv->run == legacyRun.toStdString());
        }

        // Verify malformed generated_provenance shapes (non-object, bad run/via, manual/detour/dead rows).
        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, u"radio"_s, QJsonValue(u"corrupt"_s));
        QCOMPARE(session->autoplayRun(), QString{});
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
        session->restoreEphemeralIds(allEphemeral, allGenerated, run2, u"autoplay"_s, mixedProv);
        QCOMPARE(session->autoplayRun(), run2);
        QVERIFY(!session->generatedOccurrenceIds().contains(manual0Occ));
        QVERIFY(!session->generatedOccurrenceIds().contains(detourOcc));
        QVERIFY(!session->generatedOccurrenceIds().contains(deadOcc));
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
