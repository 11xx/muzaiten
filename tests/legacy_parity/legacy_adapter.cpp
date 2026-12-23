#include "../RuntimeFixture.h"

#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "runtime/LibraryReader.h"
#include "runtime/QueueSession.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSignalSpy>
#include <taglib/tpropertymap.h>
#include <taglib/wavfile.h>

#include <iostream>
#include <stdexcept>

namespace {

constexpr auto chorus = "chorus.wav";
constexpr auto copy = "chorus-copy.wav";
constexpr auto interlude = "interlude.wav";
constexpr auto absent = "absent.wav";
constexpr auto neverRadio = "never_radio";
constexpr auto noLearn = "no_learn";
constexpr qint64 firstPlay = 1704067200;  // 2024-01-01 UTC
constexpr qint64 secondPlay = 1704153600; // 2024-01-02 UTC

void require(bool ok, const QString &message)
{
    if (!ok) throw std::runtime_error(message.toStdString());
}

template <typename T, typename Submit>
T await(const QString &operation, Submit submit)
{
    const auto result = std::make_shared<std::optional<Async::Result<T>>>();
    muzaiten::native::AliveGuard context;
    submit(context.token(), [result](Async::Result<T> ready) { result->emplace(std::move(ready)); });
    require(QTest::qWaitFor([&] { return result->has_value(); }, 5000), operation + ": timed out");
    auto &ready = result->value();
    require(ready.ok(), operation + ": " + QString::fromStdString(ready.error.message));
    return std::move(ready.value.value());
}

template <typename Work>
auto read(LibraryReader &reader, const QString &operation, Work work)
{
    using T = std::invoke_result_t<Work, LibraryReader::Stores &>;
    return await<T>(operation, [&](muzaiten::native::AliveToken context, auto done) {
        reader.read(std::move(context), 1, std::move(work), std::move(done));
    });
}

LibraryReader::Paths readerPaths(CoreClient &client)
{
    const auto &environment = client.environment();
    return {environment.libraryPath, environment.playlistPath, environment.historyPath, environment.featuresPath};
}

void scan(RuntimeFixture &runtime, const QDir &music)
{
    QVector<ScanOutcome> finished;
    auto scanConn = runtime.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        finished.push_back(outcome);
    });
    runtime.client().post([path = music.path().toStdString()](AppCore &core) { core.scanService()->startScan(path); });
    require(QTest::qWaitFor([&] {
        return !finished.isEmpty() && runtime.core().scanService()->idle();
    }, 10000), "scan: timed out waiting for committed metadata");
    for (const auto &outcome : finished) {
        require(outcome.error.empty() && !outcome.canceled && !outcome.enumerationIncomplete,
                "scan: incomplete scan " + QString::fromStdString(outcome.error));
    }
}

QJsonValue relativePath(const QDir &music, const QString &path)
{
    return path.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(music.relativeFilePath(path));
}

QString rawRating(const QString &path)
{
    TagLib::RIFF::WAV::File file(QFile::encodeName(path).constData());
    require(file.isValid(), "rating: could not open synthetic WAV");
    const auto raw = file.properties().value("RATING");
    return raw.isEmpty() ? QString() : QString::fromStdString(raw.front().to8Bit(true));
}

struct PlaylistSeed {
    std::int64_t id;
    std::vector<std::int64_t> occurrences;
};

PlaylistSeed writePlaylist(AppCore &core, const QDir &music, const Track &a, const Track &other)
{
    auto &store = *core.playlistDatabase();
    const std::int64_t id = store.createPlaylist("Fixture playlist");
    require(id > 0, "playlist: create failed " + QString::fromStdString(store.lastError()));
    const PlaylistItem first{.trackPath = a.path, .titleSnapshot = a.title, .addedAt = firstPlay};
    const PlaylistItem between{.trackPath = other.path, .titleSnapshot = other.title, .addedAt = firstPlay};
    const PlaylistItem missing{.trackPath = music.filePath(absent).toStdString(), .titleSnapshot = "Absent song",
                               .addedAt = firstPlay, .status = PlaylistItemStatus::Missing};
    const auto ids = store.appendItems(id, {first, first, between, missing});
    require(ids.size() == 4, "playlist: append failed " + QString::fromStdString(store.lastError()));
    require(store.reorderItems(id, {ids.at(0), ids.at(2), ids.at(1), ids.at(3)}),
            "playlist: reorder failed " + QString::fromStdString(store.lastError()));
    return {id, ids};
}

QString occurrence(std::int64_t id, const std::vector<std::int64_t> &ids, const QStringList &names)
{
    const auto it = std::find(ids.begin(), ids.end(), id);
    return it == ids.end() ? QStringLiteral("unexpected id %1").arg(id)
                           : names.at(static_cast<qsizetype>(std::distance(ids.begin(), it)));
}

struct HistorySeed {
    std::vector<std::int64_t> listens;
    std::vector<std::int64_t> plays;
};

HistorySeed writeHistory(HistoryWriter &writer, const Track &track)
{
    HistorySeed ids;
    for (const std::int64_t start : {firstPlay, secondPlay}) {
        // Fixed, synthetic history through the same writer used by the runtime's trackers.
        ids.listens.push_back(await<std::int64_t>("history: record listen", [&](muzaiten::native::AliveToken, auto done) {
            writer.recordListen(track, start, {}, std::move(done));
        }));
        const ListenHistoryStore::PlayEvent event{
            .startedAtSecs = start, .endedAtSecs = start + 2, .playedMs = 2000, .durationMs = 2000,
            .completion = 1.0, .outcome = "completed", .userInitiated = true, .source = "queue",
            .shuffleMode = "off", .track = track, .sessionId = "fixture-session"};
        ids.plays.push_back(await<std::int64_t>("history: record play", [&](muzaiten::native::AliveToken, auto done) {
            writer.recordPlayEvent(event, std::move(done));
        }));
    }
    require(ids.listens.at(0) > 0 && ids.listens.at(1) > 0 && ids.plays.at(0) > 0 && ids.plays.at(1) > 0,
            "history: expected each write to create a row");
    return ids;
}

void writeQueues(CoreClient &client, const Track &a, const Track &b, const Track &other)
{
    client.player()->resetQueue({a, other, a, b}, 2, 4);
    client.post([](AppCore &core) { core.queueSession()->saveCurrentQueueAs("Fixture saved queue"); });
    client.player()->resetQueue({b, a, other, a}, 1, 3);
    client.post([](AppCore &core) {
        core.queueSession()->setQueueIdentity("fixture-current");
        core.queueSession()->scheduleQueueStateSave(true);
    });
}

QJsonObject observeLibrary(LibraryReader::Stores &stores, const QDir &music)
{
    // The batched frontend read preserves lookup positions, including an absent path.
    const auto tracks = stores.library.tracksForPaths({music.filePath(copy).toStdString(), music.filePath(absent).toStdString(),
                                                      music.filePath(chorus).toStdString(), music.filePath(interlude).toStdString()});
    QJsonArray lookups;
    for (Track track : tracks) {
        if (track.path.empty()) {
            lookups.append(QJsonValue::Null);
            continue;
        }
        stores.library.enrichTrackForStatus(track);
        lookups.append(QJsonObject{{"path", relativePath(music, QString::fromStdString(track.path))},
            {"title", QString::fromStdString(track.title)},
            {"artist", QString::fromStdString(track.artistName)},
            {"recording", QString::fromStdString(track.musicBrainz.recordingId)}});
    }
    Track rated = stores.library.trackForPath(music.filePath(chorus).toStdString());
    stores.library.enrichTrackForStatus(rated);
    return {{"library", lookups}, {"rating", QJsonObject{
        {"raw_tag", rawRating(music.filePath(chorus))}, {"scanned", rated.rating0To100},
        {"effective", rated.effectiveRating0To100}, {"stars", QString::fromStdString(Rating::displayText(rated.effectiveRating0To100))},
        {"musicbee_source", rated.ratingSource == Rating::Source::MusicBeeCompatible},
        {"has_user_rating", rated.hasUserRating}}}};
}

QJsonObject observePlaylist(LibraryReader::Stores &stores, const QDir &music, const PlaylistSeed &seed)
{
    const auto playlist = stores.playlists.playlist(seed.id);
    QJsonArray rows;
    for (const auto &item : stores.playlists.items(seed.id)) {
        const auto id = occurrence(item.id, seed.occurrences, {"first-chorus", "second-chorus", "interlude", "absent"});
        rows.append(QJsonObject{{"occurrence", id}, {"ordinal", item.ordinal},
            {"path", relativePath(music, QString::fromStdString(item.trackPath))},
            {"title_snapshot", QString::fromStdString(item.titleSnapshot)},
            {"added_at", static_cast<qint64>(item.addedAt)}, {"matched", item.status == PlaylistItemStatus::Matched},
            {"missing", item.status == PlaylistItemStatus::Missing}});
    }
    return {{"name", QString::fromStdString(playlist.name)}, {"item_count", playlist.itemCount}, {"rows", rows}};
}

QJsonObject observeHistory(LibraryReader::Stores &stores, const QDir &music, const HistorySeed &seed)
{
    const QStringList names{"first", "second"};
    QJsonArray listens;
    for (const auto &row : stores.history.historyRows(10)) {
        listens.append(QJsonObject{{"occurrence", occurrence(row.id, seed.listens, names)},
            {"path", relativePath(music, QString::fromStdString(row.track.path))}, {"listened_at", static_cast<qint64>(row.listenedAtSecs)},
            {"owed_destinations", row.owedCount()}});
    }
    QJsonArray plays;
    for (const auto &row : stores.history.recentPlayEvents(10)) {
        plays.append(QJsonObject{{"occurrence", occurrence(row.id, seed.plays, names)},
            {"path", relativePath(music, QString::fromStdString(row.track.path))}, {"started_at", static_cast<qint64>(row.startedAtSecs)},
            {"ended_at", static_cast<qint64>(row.endedAtSecs)}, {"played_ms", static_cast<qint64>(row.playedMs)},
            {"outcome", QString::fromStdString(row.outcome)},
            {"session", QString::fromStdString(row.sessionId)}});
    }
    return {{"listen_count", stores.history.totalCount()}, {"listens", listens},
            {"play_count", stores.history.playEventCount()}, {"plays", plays}};
}

QJsonObject observeQueues(CoreClient &client, const QDir &music)
{
    const auto queueId = QString::fromStdString(client.snapshot().queue.id);
    const auto loadSnapshotsRoot = [&]() -> QJsonObject {
        if (client.environment().localCatalogue) {
            return QJsonDocument::fromJson(
                QByteArray::fromStdString(muzaiten::native::dumpJsonSafe(client.queueSnapshots()))).object();
        }
        return QJsonDocument::fromJson(
            QByteArray::fromStdString(client.environment().stateSettings->setting("queue.snapshots"))).object();
    };
    const auto snapshotsRoot = loadSnapshotsRoot();
    const auto snapshotByKey = [&](const QString &key) -> QJsonObject {
        const auto matches = [&key](const QJsonObject &value) {
            return value.value(QStringLiteral("id")).toString() == key
                || value.value(QStringLiteral("key")).toString() == key
                || QStringLiteral("%1|%2|%3").arg(value.value(QStringLiteral("id")).toString(),
                    QString::number(value.value(QStringLiteral("savedAt")).toVariant().toLongLong()),
                    value.value(QStringLiteral("name")).toString()) == key;
        };
        for (const QString &collection : {QStringLiteral("backlog"), QStringLiteral("radioBacklog"), QStringLiteral("saved")})
            for (const auto &item : snapshotsRoot.value(collection).toArray()) if (matches(item.toObject())) return item.toObject();
        const auto previous = snapshotsRoot.value(QStringLiteral("previous")).toObject();
        return matches(previous) ? previous : QJsonObject{};
    };
    const PlayerClient &player = *client.player();
    QJsonArray current;
    for (const auto &track : player.queue()) current.append(relativePath(music, QString::fromStdString(track.path)));

    QJsonArray saved;
    for (const auto &entry : snapshotsRoot.value("saved").toArray()) {
        const auto snapshot = entry.toObject();
        const auto id = snapshot.value("id").toString();
        QJsonArray paths;
        for (const auto &track : snapshot.value("tracks").toArray()) {
            paths.append(relativePath(music, track.toObject().value("path").toString()));
        }
        saved.append(QJsonObject{{"name", snapshot.value("name")}, {"paths", paths},
            {"index", snapshot.value("index")}, {"play_next", snapshot.value("playNextInsertIndex")},
            {"has_distinct_id", !id.isEmpty() && id != queueId},
            {"lookup_matches", !id.isEmpty() && snapshotByKey(id) == snapshot}});
    }
    return {{"current", QJsonObject{{"id", queueId}, {"paths", current},
                {"index", player.queueIndex()}, {"play_next", player.playNextInsertIndex()}}}, {"saved", saved}};
}

QJsonObject readFlags(CoreClient &client, const QDir &music)
{
    return await<QJsonObject>("flags: read", [&](muzaiten::native::AliveToken context, auto done) {
        client.queryValue(std::move(context), [music](AppCore &core) {
            QJsonObject files;
            const auto radio = core.database()->flaggedPaths(Database::TrackFlag::NeverRadio);
            const auto learning = core.database()->flaggedPaths(Database::TrackFlag::NoLearn);
            for (const auto *file : {chorus, copy, interlude, absent}) {
                const std::string path = music.filePath(file).toStdString();
                files.insert(file, QJsonObject{{neverRadio, radio.contains(path)}, {noLearn, learning.contains(path)}});
            }
            return files;
        }, std::move(done));
    });
}

QJsonObject observe(const QDir &music)
{
    PlaylistSeed playlist;
    HistorySeed history;
    {
        RuntimeFixture runtime;
        require(runtime.start(), "seed: runtime startup failed " + runtime.startupError());
        scan(runtime, music);
        AppCore &core = runtime.core();
        const Track a = core.database()->trackForPath(music.filePath(chorus).toStdString());
        const Track b = core.database()->trackForPath(music.filePath(copy).toStdString());
        const Track other = core.database()->trackForPath(music.filePath(interlude).toStdString());
        require(!a.path.empty() && !b.path.empty() && !other.path.empty(), "seed: scanned paths unavailable");

        playlist = writePlaylist(core, music, a, other);
        history = writeHistory(*core.historyWriter(), a);
        // Deliberately seed different flags on the two copies before invoking the song command.
        require(core.database()->setTrackFlag(a.path, Database::TrackFlag::NeverRadio, true), "flags: seed radio exclusion");
        require(core.database()->setTrackFlag(b.path, Database::TrackFlag::NoLearn, true), "flags: seed learning exclusion");
        writeQueues(runtime.client(), a, b, other);
        require(runtime.drain() && runtime.shutdown(), "seed: runtime shutdown failed");
    }

    RuntimeFixture runtime;
    require(runtime.start(), "reopen: runtime startup failed " + runtime.startupError());
    auto &client = runtime.client();
    LibraryReader reader(readerPaths(client));
    auto result = read(reader, "library, playlist and history: read", [=](LibraryReader::Stores &stores) {
        auto value = observeLibrary(stores, music);
        value.insert("playlist", observePlaylist(stores, music, playlist));
        value.insert("history", observeHistory(stores, music, history));
        return value;
    });
    result.insert("queue", observeQueues(client, music));
    const auto perFile = readFlags(client, music);
    const bool updated = await<bool>("flags: apply track menu command", [&](muzaiten::native::AliveToken context, auto done) {
        client.queryValue(std::move(context), [path = music.filePath(copy).toStdString()](AppCore &core) {
            return core.setTrackFlagForSong(path, neverRadio, false);
        }, std::move(done));
    });
    result.insert("flags", QJsonObject{{"per_file_after_reopen", perFile}, {"song_write_succeeded", updated},
                                      {"after_song_write", readFlags(client, music)}});
    require(runtime.shutdown(), "reopen: runtime shutdown failed");
    return result;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto arguments = app.arguments();
    try {
        require(arguments.size() == 2 && !qEnvironmentVariableIsEmpty("MUZAITEN_STATE_ROOT")
                && !qEnvironmentVariableIsEmpty("DBUS_SESSION_BUS_ADDRESS"),
                "run the parity adapter through check.py with synthetic media and a private runtime");
        const auto report = QJsonDocument(observe(QDir(arguments.at(1)))).toJson();
        std::cout.write(report.constData(), report.size());
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
