#include "RuntimeFixture.h"
#include "domain/CoreStore.h"
#include "domain/HistoryStore.h"
#include "ipc/IpcSocket.h"
#include "musicdata/ReaderRules.h"
#include "runtime/LibraryReader.h"
#include "runtime/QueueSession.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <algorithm>
#include <array>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {
class CapturePlayback final : public PlaybackBackend {
public:
    QList<QUrl> starts;
    void setProfile(const PlaybackProfile &) override {}
    void play(const QUrl &url) override { starts.append(url); change(State::Playing); }
    void prepareNext(const QUrl &) override {}
    void pause() override { change(State::Paused); }
    void resume() override { change(State::Playing); }
    void stop() override { change(State::Stopped); }
    void seek(qint64) override {}
    void setVolume(double) override {}
    State state() const override { return current; }
    bool hasSource() const override { return current != State::Stopped; }
    qint64 position() const override { return 0; }
    qint64 duration() const override { return 180000; }

private:
    void change(State state) { current = state; emit stateChanged(state); }
    State current = State::Stopped;
};

QJsonObject request(const AppPaths::Profile &profile, const QString &command, const QJsonObject &args = {})
{
    QLocalSocket socket;
    socket.connectToServer(IpcSocket::serverPath(AppPaths::stateDir(profile, false)));
    if (!socket.waitForConnected(1000)) return {};
    socket.write(QJsonDocument(QJsonObject{{u"command"_s, command}, {u"args"_s, args}}).toJson(QJsonDocument::Compact) + '\n');
    if (!QTest::qWaitFor([&] { return socket.canReadLine(); }, 5000)) return {};
    return QJsonDocument::fromJson(socket.readLine()).object();
}
}

class MigratedPlaybackTest final : public QObject {
    Q_OBJECT
private slots:
    void exercise()
    {
        const auto fixture = qEnvironmentVariable("MUZAITEN_BRIDGE_PLAYBACK_FIXTURE");
        QVERIFY(!fixture.isEmpty() && fixture == qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        QCOMPARE(qEnvironmentVariable("MUZAITEN_STORE_GENERATION"), u"selected"_s);
        const auto phase = qEnvironmentVariable("MUZAITEN_BRIDGE_PLAYBACK_PHASE");
        QVERIFY(phase == u"scan"_s || phase == u"play"_s || phase == u"blocked"_s || phase == u"saved"_s);
        const auto path = QDir(fixture).filePath(u"data/media/02.mp3"_s);
        const auto root = QFileInfo(path).absolutePath();
        const auto stores = StoreGeneration::select();
        const auto selected = stores.selectedCore();
        QVERIFY(selected && stores.legacyBridge());

        CapturePlayback *backend = nullptr;
        RuntimeFixture runtime([&] { backend = new CapturePlayback; return backend; });
        QVERIFY2(runtime.start([](AppCore &core) { core.setScrobbleOffline(true); }), qPrintable(runtime.startupError()));
        if (phase == u"scan"_s) {
            QSignalSpy finished(&runtime.client(), &CoreClient::scanFinished);
            runtime.client().post([root](AppCore &core) { core.scanService()->startScan(root); });
            QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && runtime.core().scanService()->idle(), 15000);
            const auto outcome = finished.last().first().value<ScanOutcome>();
            QVERIFY2(outcome.error.isEmpty() && !outcome.canceled && !outcome.enumerationIncomplete, qPrintable(outcome.error));
        }

        const auto core = CoreStore::open(*selected);
        QVERIFY(core);
        const auto queue = core->currentQueue();
        QVERIFY(queue && *queue && !(**queue).occurrences.empty());
        const auto &body = (**queue).occurrences.front().body;
        const auto occurrence = QString::fromStdString(std::string(textMember(body, "id")));
        const auto recording = std::string(textMember(body, "recording"));
        const auto bound = std::string(textMember(body, "bound_to"));
        QVERIFY(occurrence.startsWith(u"occurrence_"_s) && !recording.empty() && !bound.empty());
        const auto token = core->fileRoot(QFile::encodeName(root).toStdString());
        QVERIFY(token && *token);
        const auto file = core->filePlacement((**token).root, "02.mp3");
        QVERIFY(file && *file && (**file).present && !(**file).pending);
        const auto capture = core->currentFileCapture((**file).handle.file);
        QVERIFY(capture && *capture && (**capture).witness && !(**capture).archive.empty());
        QVERIFY((**file).handle.file != bound && (**capture).recording != recording);
        const auto aliases = core->canonical(AliasRelation::SameAs, recording);
        QVERIFY(aliases && !std::ranges::binary_search(aliases->members, (**capture).recording));
        if (phase == u"scan"_s) return;

        const auto installation = core->installation();
        QVERIFY(installation);
        const std::array subjects{recording};
        const auto ratings = core->personalViews(installation->listener, subjects);
        QVERIFY(ratings && ratings->size() == 1 && ratings->front().active.state == PersonalState::Cleared);
        const auto history = HistoryStore::open(*stores.selectedHistory());
        QVERIFY(history);
        const auto listens = history->recentListens(10);
        QVERIFY(listens && std::ranges::any_of(*listens, [&](const auto &listen) {
            return textMember(decodeRecord(listen.entry.listen.body), "recording") == recording;
        }));

        const auto rows = request(stores.profile(), u"queue"_s)[u"tracks"_s].toArray();
        QVERIFY(!rows.isEmpty());
        const auto first = rows.first().toObject();
        const auto keys = first[u"portable"_s].toObject();
        QCOMPARE(keys[u"occurrence_id"_s].toString(), occurrence);
        QCOMPARE(keys[u"recording_id"_s].toString(), QString::fromStdString(recording));
        const bool available = phase != u"blocked"_s;
        QCOMPARE(first[u"path"_s].toString(), available ? path : QString{});
        QCOMPARE(keys[u"file_id"_s].toString(), available ? QString::fromStdString((**file).handle.file) : QString{});

        const auto &env = runtime.client().environment();
        LibraryReader reader({env.libraryPath, env.playlistPath, env.historyPath, env.featuresPath}, selected, nullptr);
        std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapshot;
        reader.corePlaylists(&reader, 1, std::nullopt, true, [&](auto reply) { snapshot = std::move(reply); });
        QTRY_VERIFY(snapshot.has_value());
        QVERIFY(snapshot->ok());
        QCOMPARE(snapshot->value->playlists.size(), 1);
        const auto items = snapshot->value->items.value(snapshot->value->playlists.first().id);
        const auto migrated = std::ranges::find(items, QString::fromStdString(bound), &PlaylistItem::boundSourceId);
        QVERIFY(migrated != items.end());
        QCOMPARE(migrated->trackPath, available ? path : QString{});
        QCOMPARE(migrated->status, available ? PlaylistItemStatus::Matched : PlaylistItemStatus::Missing);
        if (available) {
            const auto track = snapshot->value->tracks.value(migrated->occurrenceId);
            QVERIFY(track.localCatalogue && track.localFile && track.hasUserRating);
            QCOMPARE(track.localCatalogue->recording, QString::fromStdString(recording));
            QCOMPARE(track.effectiveRating0To100, -1);
        }

        const auto priorStarts = backend->starts.size();
        if (phase == u"saved"_s) {
            const auto named = core->savedQueues();
            QVERIFY(named && named->size() == 1 && named->front().occurrences.size() == 2);
            const auto &saved = named->front();
            QVERIFY(textMember(saved.occurrences.at(1).body, "recording") == recording);
            QVERIFY(textMember(saved.occurrences.at(1).body, "bound_to") == bound);
            auto *session = runtime.core().queueSession();
            const auto key = QString::fromStdString(saved.id);
            const auto snapshot = session->queueSnapshotByKey(key);
            QVERIFY(!snapshot.isEmpty());
            session->restoreSnapshot(snapshot, key, 1);
        } else {
            const auto reply = request(stores.profile(), u"queue-jump"_s, {{u"occurrence"_s, occurrence}});
            QVERIFY(!reply.isEmpty() && !reply.contains(u"error"_s));
        }
        if (available) {
            QTRY_COMPARE(backend->starts.sliced(priorStarts), QList<QUrl>{QUrl::fromLocalFile(path)});
            const auto &playing = runtime.core().player()->currentTrack();
            if (phase == u"play"_s) QCOMPARE(playing.queueOccurrenceId, occurrence);
            QVERIFY(playing.localCatalogue && playing.hasUserRating);
            QCOMPARE(playing.localCatalogue->recording, QString::fromStdString(recording));
        } else {
            QVERIFY(runtime.drain());
            QVERIFY(backend->starts.isEmpty());
        }
        QVERIFY(runtime.shutdown());
    }
};

QTEST_GUILESS_MAIN(MigratedPlaybackTest)
#include "migrated_playback.moc"
