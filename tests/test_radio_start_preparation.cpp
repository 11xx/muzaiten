#include <sstream>
#include <any>
#define private public
#include "app/AppCore.h"
#undef private
#include "RuntimeFixture.h"

#include "core/MetadataBlob.h"
#include "core/GenreTags.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "TestSqlUtilQt.h"
#include "features/FeatureStore.h"
#include "ipc/IpcServer.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioSession.h"
#include "reco/TasteProfile.h"
#include "scrobble/ListenHistoryStore.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include "NativeTestSockets.h"
#include <QProcess>
#include <QProcessEnvironment>
#include <random>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>

namespace {

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { m_source = QString::fromStdString(url); m_state = State::Playing; }
    void prepareNext(const std::string &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }
private:
    QString m_source;
    State m_state = State::Stopped;
};

constexpr int kArtists = 6;
constexpr int kTracksPerArtist = 8;

QString artistName(int artist)
{
    return QStringLiteral("Preparation artist %1").arg(artist);
}

QStringList componentList(const std::vector<TrackScorer::Component> &components)
{
    QStringList listed;
    for (const TrackScorer::Component &component : components) {
        listed.push_back(QStringLiteral("%1=%2").arg(QString::fromStdString(component.name)).arg(component.value, 0, 'g', 17));
    }
    return listed;
}

} // namespace

// Radio starts prepare their session on a worker. These tests pin what that
// must not change: the picks a seeded start makes, and that a preparation
// overtaken by a later start, a Stop or a library change never reaches the
// queue or the listening history. A library that changes on every completion
// (a scan importing tracks) still starts after a bounded number of
// preparations, and what the start queues at once is checked live.
class RadioStartPreparationTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        const auto environment = QProcessEnvironment::systemEnvironment();
        for (const QString &key : environment.keys()) {
            if (key.startsWith(QLatin1String("MUZAITEN_"))) {
                qunsetenv(key.toUtf8().constData());
            }
        }
    }

    void init()
    {
        m_root = std::make_unique<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/radio-preparation-XXXXXX"));
        QVERIFY(m_root->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_root->path().toUtf8());
    }

    void cleanup()
    {
        m_root.reset();
    }

    // Claim: a seeded start prepared on the worker queues the same first picks,
    // with the same explanations, as the synchronous preparation of the same
    // seed and library with the generator in the same state. Rejects a worker
    // preparation that reads a different library view or drops one of its
    // inputs (seed genres, aliases, neighbours), which moves picks or scores.
    void seededStartMatchesSynchronousPreparation()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "6");
        const Track seed = core.database()->trackForPath(tracks.at(3).path);
        QVERIFY(!seed.path.empty());

        // The synchronous preparation, step for step as Start Radio ran it on
        // the GUI thread.
        const RadioSources sources = core.radioSources();
        const std::unordered_map<std::string, std::string> genreAliases = core.database()->genreAliases();
        const std::unordered_set<std::string> ignoredRadioGenres = core.database()->ignoredRadioGenres();
        const std::unordered_map<std::string, std::string> resolvedSongKeys = sources.resolvedSongKeys();
        const std::vector<std::string> seedGenres = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
        const TrackScorer::Candidate anchor = sources.seedCandidate(seed, seedGenres, resolvedSongKeys);
        std::vector<std::string> informativeSeedGenres;
        for (const std::string &g : seedGenres) {
            if (!GenreTags::isNonGenre(g)) informativeSeedGenres.push_back(g);
        }
        std::vector<TrackScorer::Candidate> pool = sources.candidatePool(
            informativeSeedGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys, {seed.path});
        std::unordered_map<std::int64_t, std::vector<float>> embeddings = sources.embeddingsForSession(pool, {anchor});
        std::mt19937_64 synchronousRng(20261019);
        RadioSession synchronous(std::move(pool), sources.affinities(resolvedSongKeys),
                                 sources.genreIdf(genreAliases, ignoredRadioGenres), anchor, core.radioExploration(),
                                 QDateTime::currentSecsSinceEpoch(), &synchronousRng, core.radioScoringWeights(),
                                 std::move(embeddings), core.radioSessionDecay());
        synchronous.notePlayed(seed);
        const std::vector<Track> expected = synchronous.nextTracks(5, {seed.path}, [&sources, &seed](const std::string &path) {
            return sources.resolvePick(path, {seed.path});
        });
        QCOMPARE(expected.size(), std::size_t(5));

        {
            // The worker reads the same library snapshot through its own
            // read-only connections.
            const RadioWorkerStores stores(core.radioStorePaths());
            QVERIFY2(stores.isOpen(), stores.error().c_str());
            QCOMPARE(stores.libraryRevision(), core.liveLibraryRevision());
        }
        std::mt19937_64 workerRng(20261019);
        core.m_radioSessionFactory.makeSeeded = [&workerRng](
            std::vector<TrackScorer::Candidate> sessionPool, std::unordered_map<std::string, TrackScorer::Affinity> sessionAffinities,
            std::unordered_map<std::string, double> sessionGenreIdf, TrackScorer::Candidate sessionSeed, int exploration,
            std::int64_t nowSecs, TrackScorer::Weights weights, std::unordered_map<std::int64_t, std::vector<float>> sessionEmbeddings,
            TrackScorer::RadioSessionDecay decay) {
            return std::make_unique<RadioSession>(
                std::move(sessionPool), std::move(sessionAffinities), std::move(sessionGenreIdf),
                std::move(sessionSeed), exploration, nowSecs, &workerRng, weights,
                std::move(sessionEmbeddings), decay);
        };
        QVERIFY(core.startRadio(QString::fromStdString(seed.path)));
        QTRY_VERIFY_WITH_TIMEOUT(core.m_radioSession != nullptr && !core.radioLoading()
                                     && core.player()->queue().size() == 6, 10000);
        const std::vector<Track> queue = core.player()->queue();
        QCOMPARE(queue.front().path, seed.path);
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const std::string &path = expected.at(index).path;
            QCOMPARE(queue.at(index + 1).path, path);
            QCOMPARE(componentList(core.m_radioSession->reasonComponentsFor(path)),
                     componentList(synchronous.reasonComponentsFor(path)));
        }
        core.stopRadio();
        core.m_radioSessionFactory = {};
    }

    // Claim: when a second start supersedes one still preparing, only the
    // second replaces the queue and records picks; the first reports Canceled.
    // Rejects a superseded preparation that still installs its session.
    void secondStartDiscardsEarlierPreparation()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        populateLibrary(core);
        core.database()->setSetting("radio.batchSize", "3");
        const Track sentinel = sentinelQueue(core);

        Outcome first;
        Outcome second;
        QVERIFY(core.startArtistRadio(artistName(0), first.hooks()));
        QVERIFY(core.startArtistRadio(artistName(4), second.hooks()));
        QTRY_VERIFY_WITH_TIMEOUT(first.outcome && second.outcome && !core.radioLoading(), 10000);

        QCOMPARE(*first.outcome, AppCore::RadioStartOutcome::Canceled);
        QCOMPARE(first.queueReplacements, 0);
        QCOMPARE(*second.outcome, AppCore::RadioStartOutcome::Started);
        QCOMPARE(second.queueReplacements, 1);
        QCOMPARE(core.m_radioSessionArtistName, artistName(4));
        const std::vector<Track> queue = core.player()->queue();
        QVERIFY(queue.front().path != sentinel.path);
        QCOMPARE(QString::fromStdString(queue.front().artistName), artistName(4));
        QVERIFY(runtime.flushHistory());
        const auto events = core.listenHistory()->radioPickEvents();
        QVERIFY(!events.empty());
        for (const auto &event : events) {
            QVERIFY2(!core.m_radioSession->reasonComponentsFor(event.track.path).empty(),
                     event.track.path.c_str());
        }
        core.stopRadio();
    }

    // Claim: Stop discards a start still preparing: the queue, playback and
    // history stay as they were and the start reports Canceled. Rejects a
    // preparation that installs after Stop.
    void stopDiscardsPreparation()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        populateLibrary(core);
        const Track sentinel = sentinelQueue(core);

        Outcome start;
        QVERIFY(core.startArtistRadio(artistName(1), start.hooks()));
        QVERIFY(core.radioLoading());
        core.stopRadio();
        QVERIFY(!core.radioLoading());
        QTRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        QCOMPARE(*start.outcome, AppCore::RadioStartOutcome::Canceled);
        QCOMPARE(start.queueReplacements, 0);
        QVERIFY(!core.player()->radioActive());
        QVERIFY(core.m_radioSession == nullptr);
        QCOMPARE(core.player()->queue().size(), std::size_t(1));
        QCOMPARE(core.player()->queue().front().path, sentinel.path);
        QVERIFY(runtime.flushHistory());
        QVERIFY(core.listenHistory()->radioPickEvents().empty());
    }

    // Claim: a library change after an artist start's preparation read its
    // snapshot discards that preparation and prepares again from the changed
    // library; with the artist gone the start ends Unavailable and nothing
    // reaches the queue or history. Rejects installing the stale preparation,
    // which would queue tracks that have left the library.
    void libraryChangeDiscardsArtistPreparation()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        const Track sentinel = sentinelQueue(core);

        Outcome start;
        QVERIFY(core.startArtistRadio(artistName(2), start.hooks()));
        // The preparation has read its snapshot and finished; its completion
        // waits for the event loop.
        QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
        QVERIFY(!start.outcome);
        removeArtist(core, tracks, artistName(2));
        QTRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        QCOMPARE(*start.outcome, AppCore::RadioStartOutcome::Unavailable);
        QCOMPARE(start.queueReplacements, 0);
        QVERIFY(!core.radioLoading());
        QVERIFY(!core.player()->radioActive());
        QCOMPARE(core.player()->queue().size(), std::size_t(1));
        QCOMPARE(core.player()->queue().front().path, sentinel.path);
        QVERIFY(runtime.flushHistory());
        QVERIFY(core.listenHistory()->radioPickEvents().empty());
    }

    // Claim: a seeded start whose seed leaves the library after the
    // preparation's snapshot never queues picks from that snapshot: it is
    // prepared again, finds the seed gone, and ends. Rejects installing the
    // stale preparation, which would queue and record picks.
    void libraryChangeDiscardsSeededPreparation()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "4");
        const Track seed = tracks.at(9);

        QVERIFY(core.startRadio(QString::fromStdString(seed.path)));
        QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
        QVERIFY(core.m_radioSession == nullptr);
        QCOMPARE(core.database()->markTracksMissing({seed.path}), 1);
        QCOMPARE(core.database()->removeMissingTracks(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(!core.player()->radioActive(), 10000);

        QVERIFY(core.m_radioSession == nullptr);
        QVERIFY(!core.radioLoading());
        QCOMPARE(core.player()->queue().size(), std::size_t(1));
        QCOMPARE(core.player()->queue().front().path, seed.path);
        QVERIFY(runtime.flushHistory());
        QVERIFY(core.listenHistory()->radioPickEvents().empty());
    }

    // Claim: Stop while the saved session is still being rebuilt at startup
    // wins: radio stays off and the saved state stays cleared. Rejects a late
    // restore that brings back the session the user just stopped.
    void stopDuringRestoreKeepsRadioOff()
    {
        std::vector<Track> tracks;
        {
            RuntimeFixture runtime([] { return new FakePlayback; });
            QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
            AppCore &core = runtime.core();
            populateLibrary(core, &tracks);
        }
        const QJsonObject saved{
            {QStringLiteral("active"), true},
            {QStringLiteral("kind"), QStringLiteral("seeded")},
            {QStringLiteral("seedPaths"), QJsonArray{QString::fromStdString(tracks.at(1).path)}},
        };
        {
            SettingsStore state(QDir(m_root->path()).filePath(QStringLiteral("state/state.sqlite")).toStdString());
            QVERIFY(state.isOpen());
            QVERIFY(state.setSetting("radio.session.state",
                                     QJsonDocument(saved).toJson(QJsonDocument::Compact).toStdString()));
            QVERIFY(RuntimeFixture::flushSettings(state));
        }

        {
            // Control: left alone, the saved session comes back.
            RuntimeFixture runtime([] { return new FakePlayback; });
            QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
            AppCore &core = runtime.core();
            QTRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
            QCOMPARE(core.m_radioSessionSeedPaths, QStringList{QString::fromStdString(tracks.at(1).path)});
        }

        RuntimeFixture runtime([] { return new FakePlayback; });
        bool preparationPending = false;
        QVERIFY2(runtime.start([&preparationPending](AppCore &value) {
            preparationPending = value.m_radioSession == nullptr && !value.m_radioWorkers.empty();
            value.stopRadio();
        }), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        QVERIFY(preparationPending);
        QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
        QTest::qWait(50);

        QVERIFY(!core.player()->radioActive());
        QVERIFY(core.m_radioSession == nullptr);
        QVERIFY(core.settings()->setting("radio.session.state").empty());
    }

    // Claim: a seeded start finishes after kRadioPreparationRetries
    // re-preparations even when the library changes on every completion, as
    // it does while a scan imports tracks. Rejects an unbounded retry, which
    // discards every preparation and never queues the tail.
    void seededStartFinishesWhileLibraryKeepsChanging()
    {
        int completions = 0;
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "4");
        core.m_radioPreparationFinishedHook = [this, &core, &completions]() {
            ++completions;
            addTrack(core, completions);
        };

        QVERIFY(core.startRadio(QString::fromStdString(tracks.at(5).path)));
        QTRY_VERIFY_WITH_TIMEOUT(core.m_radioSession != nullptr && !core.radioLoading(), 10000);

        QCOMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        QVERIFY(core.player()->radioActive());
        QCOMPARE(core.player()->queue().front().path, tracks.at(5).path);
        QVERIFY(core.player()->queue().size() > 1);
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
    }

    // Claim: an artist start finishes after kRadioPreparationRetries
    // re-preparations even when the library changes on every completion.
    // Rejects an unbounded retry, which never starts.
    void artistStartFinishesWhileLibraryKeepsChanging()
    {
        int completions = 0;
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        populateLibrary(core);
        sentinelQueue(core);
        core.m_radioPreparationFinishedHook = [this, &core, &completions]() {
            ++completions;
            addTrack(core, completions);
        };

        Outcome start;
        QVERIFY(core.startArtistRadio(artistName(3), start.hooks()));
        QTRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        QCOMPARE(*start.outcome, AppCore::RadioStartOutcome::Started);
        QCOMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        QCOMPARE(QString::fromStdString(core.player()->queue().front().artistName), artistName(3));
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
    }

    // Claim: a seed removed after the last preparation's snapshot still ends
    // the start, although that preparation installs without another retry.
    // Rejects installing the snapshot unchecked, which queues and records
    // picks for a seed that has left the library, and an unbounded retry,
    // which never ends.
    void seedRemovedAfterLastSnapshotEndsStart()
    {
        int completions = 0;
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        core.database()->setSetting("radio.batchSize", "4");
        const Track seed = tracks.at(11);
        core.m_radioPreparationFinishedHook = [this, &core, &completions, &seed]() {
            ++completions;
            if (completions == AppCore::kRadioPreparationRetries + 1) {
                QCOMPARE(core.database()->markTracksMissing({seed.path}), 1);
                QCOMPARE(core.database()->removeMissingTracks(), 1);
            } else {
                addTrack(core, completions);
            }
        };

        QVERIFY(core.startRadio(QString::fromStdString(seed.path)));
        QTRY_VERIFY_WITH_TIMEOUT(!core.player()->radioActive(), 10000);

        QCOMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        QVERIFY(core.m_radioSession == nullptr);
        QVERIFY(!core.radioLoading());
        QCOMPARE(core.player()->queue().size(), std::size_t(1));
        QCOMPARE(core.player()->queue().front().path, seed.path);
        QVERIFY(runtime.flushHistory());
        QVERIFY(core.listenHistory()->radioPickEvents().empty());
        core.m_radioPreparationFinishedHook = {};
    }

    // Claim: a pool start's opening picks, drawn on the worker, are resolved
    // again against the live library, so a pick removed after the last
    // snapshot is never queued or recorded. Rejects queueing the worker's
    // picks unchecked, and an unbounded retry, which never starts.
    void openingPickRemovedAfterSnapshotIsNotQueued()
    {
        int completions = 0;
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        std::vector<Track> tracks;
        populateLibrary(core, &tracks);
        sentinelQueue(core);
        core.database()->setSetting("radio.batchSize", "15");
        core.setRadioRefillThreshold(0);
        TasteProfile taste;
        taste.genres = {{"bebop", 0.5}, {"krautrock", 0.5}};
        const QString name = QStringLiteral("Preparation seed");
        std::string error;
        QVERIFY2(TasteProfiles::importProfile(name.toStdString(), taste, false, false, &error), error.c_str());
        std::mt19937_64 rng(20261019);
        core.m_radioSessionFactory.makeAnchorless = [&rng](
            std::vector<TrackScorer::Candidate> sessionPool, std::unordered_map<std::string, TrackScorer::Affinity> sessionAffinities,
            std::unordered_map<std::string, double> sessionGenreIdf, int exploration, std::int64_t nowSecs,
            TrackScorer::Weights weights, std::unordered_map<std::int64_t, std::vector<float>> sessionEmbeddings,
            TrackScorer::RadioSessionDecay decay) {
            return std::make_shared<RadioSession>(
                std::move(sessionPool), std::move(sessionAffinities), std::move(sessionGenreIdf),
                exploration, nowSecs, &rng, weights, std::move(sessionEmbeddings), decay);
        };
        // The last preparation's 15 picks come from 48 tracks of 6 artists;
        // removing all but one artist's 8 leaves at least 7 of them gone.
        core.m_radioPreparationFinishedHook = [this, &core, &completions, &tracks]() {
            ++completions;
            if (completions == AppCore::kRadioPreparationRetries + 1) {
                for (int artist = 1; artist < kArtists; ++artist) {
                    removeArtist(core, tracks, artistName(artist));
                }
            } else {
                addTrack(core, completions);
            }
        };

        Outcome start;
        QCOMPARE(core.startTasteRadio(name, start.hooks()), AppCore::TasteRadioStart::Started);
        QTRY_VERIFY_WITH_TIMEOUT(start.outcome.has_value(), 10000);

        QCOMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        QCOMPARE(*start.outcome, AppCore::RadioStartOutcome::Started);
        const std::vector<Track> queue = core.player()->queue();
        QVERIFY(!queue.empty());
        for (const Track &track : queue) {
            QVERIFY2(!core.database()->trackForPath(track.path).path.empty(), track.path.c_str());
        }
        QVERIFY(runtime.flushHistory());
        const auto events = core.listenHistory()->radioPickEvents();
        QCOMPARE(events.size(), queue.size());
        for (const auto &event : events) {
            QVERIFY2(!core.database()->trackForPath(event.track.path).path.empty(), event.track.path.c_str());
        }
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
        core.m_radioSessionFactory = {};
    }

    // Claim: the saved session comes back after kRadioPreparationRetries
    // re-preparations even when the library changes on every completion.
    // Rejects an unbounded retry, which never resumes radio.
    void restoreFinishesWhileLibraryKeepsChanging()
    {
        std::vector<Track> tracks;
        {
            RuntimeFixture runtime([] { return new FakePlayback; });
            QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
            AppCore &core = runtime.core();
            populateLibrary(core, &tracks);
        }
        const QJsonObject saved{
            {QStringLiteral("active"), true},
            {QStringLiteral("kind"), QStringLiteral("seeded")},
            {QStringLiteral("seedPaths"), QJsonArray{QString::fromStdString(tracks.at(2).path)}},
        };
        {
            SettingsStore state(QDir(m_root->path()).filePath(QStringLiteral("state/state.sqlite")).toStdString());
            QVERIFY(state.isOpen());
            QVERIFY(state.setSetting("radio.session.state",
                                     QJsonDocument(saved).toJson(QJsonDocument::Compact).toStdString()));
            QVERIFY(RuntimeFixture::flushSettings(state));
        }

        int completions = 0;
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start([this, &completions](AppCore &value) {
            value.m_radioPreparationFinishedHook = [this, &value, &completions] {
                ++completions;
                addTrack(value, completions);
            };
        }), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        QTRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);

        QCOMPARE(completions, AppCore::kRadioPreparationRetries + 1);
        QCOMPARE(core.m_radioSessionSeedPaths, QStringList{QString::fromStdString(tracks.at(2).path)});
        core.m_radioPreparationFinishedHook = {};
        core.stopRadio();
    }

    // Claim: a delayed radio start taking longer than the generic 5s CLI reply
    // timeout still completes cleanly through muzaiten with a matching
    // queue replacement.
    void delayedIpcStartSucceedsBeyondDefaultCliTimeout()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        if (core.ipc() == nullptr || core.ipc()->serverPath().empty()) {
            QSKIP("IPC server socket is unavailable in this environment");
        }
        populateLibrary(core);
        const Track sentinel = sentinelQueue(core);

        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool abortDelay = false;
        const auto releaseDelay = qScopeGuard([&] {
            {
                std::lock_guard lock(gateMutex);
                abortDelay = true;
            }
            gateCv.notify_all();
            core.m_radioPreparationWorkerHook = {};
        });
        core.m_radioPreparationWorkerHook = [&]() {
            std::unique_lock lock(gateMutex);
            gateCv.wait_for(lock, std::chrono::milliseconds(5300), [&] { return abortDelay; });
        };

        const QString cliBinary = QCoreApplication::applicationDirPath() + QStringLiteral("/../muzaiten");
        QVERIFY2(QFileInfo::exists(cliBinary), qPrintable(cliBinary));

        QProcess cli;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("MUZAITEN_STATE_ROOT"), m_root->path());
        cli.setProcessEnvironment(env);
        cli.start(cliBinary, {QStringLiteral("--json"), QStringLiteral("start-artist-radio"), artistName(0)});
        QVERIFY(cli.waitForStarted(5000));
        QTRY_VERIFY_WITH_TIMEOUT(cli.state() == QProcess::NotRunning, 20000);

        const QByteArray stdoutBytes = cli.readAllStandardOutput().trimmed();
        const QByteArray stderrBytes = cli.readAllStandardError().trimmed();
        QVERIFY2(cli.exitStatus() == QProcess::NormalExit && cli.exitCode() == 0,
                 qPrintable(QStringLiteral("exit=%1 stdout=%2 stderr=%3")
                                .arg(cli.exitCode())
                                .arg(QString::fromUtf8(stdoutBytes), QString::fromUtf8(stderrBytes))));
        const QJsonObject reply = QJsonDocument::fromJson(stdoutBytes).object();
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        QCOMPARE(reply.value(QStringLiteral("radio")).toString(), QStringLiteral("started"));
        QVERIFY(core.player()->radioActive());
        QVERIFY(!core.player()->queue().empty());
        QVERIFY(core.player()->queue().front().path != sentinel.path);
        QCOMPARE(QString::fromStdString(core.player()->queue().front().artistName), artistName(0));
        core.stopRadio();
    }

    // Claim: when an IPC client disconnects or its server deadline expires
    // before deferred radio preparation finishes, the late preparation is
    // canceled and never mutates the queue or history.
    void disconnectedOrTimedOutIpcStartNeverReplacesQueue()
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        if (core.ipc() == nullptr || core.ipc()->serverPath().empty()) {
            QSKIP("IPC server socket is unavailable in this environment");
        }
        populateLibrary(core);
        const Track sentinel = sentinelQueue(core);
        const QString serverPath = QString::fromStdString(core.ipc()->serverPath());
        const QString cliBinary = QCoreApplication::applicationDirPath() + QStringLiteral("/../muzaiten");
        QVERIFY2(QFileInfo::exists(cliBinary), qPrintable(cliBinary));

        struct Gate {
            std::mutex mutex;
            std::condition_variable cv;
            bool arrived = false;
            bool released = false;

            void reset()
            {
                std::lock_guard lock(mutex);
                arrived = false;
                released = false;
            }
            void enter()
            {
                std::unique_lock lock(mutex);
                arrived = true;
                cv.notify_all();
                cv.wait(lock, [this] { return released; });
            }
            bool waitArrived()
            {
                return QTest::qWaitFor([this] {
                    std::lock_guard lock(mutex);
                    return arrived;
                }, 5000);
            }
            void release()
            {
                {
                    std::lock_guard lock(mutex);
                    released = true;
                }
                cv.notify_all();
            }
        } gate;

        const auto cleanupHook = qScopeGuard([&] {
            gate.release();
            core.m_radioPreparationWorkerHook = {};
        });
        core.m_radioPreparationWorkerHook = [&gate]() { gate.enter(); };

        // 1. Real muzaiten terminated mid-preparation: disconnect cancels
        // preparation and late worker completion never touches the queue.
        {
            gate.reset();
            QProcess cli;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("MUZAITEN_STATE_ROOT"), m_root->path());
            cli.setProcessEnvironment(env);
            cli.start(cliBinary, {QStringLiteral("--json"), QStringLiteral("start-artist-radio"), artistName(1)});
            QVERIFY(cli.waitForStarted(5000));
            QVERIFY(gate.waitArrived());
            QVERIFY(core.radioLoading());

            cli.kill();
            QVERIFY(cli.waitForFinished(5000));
            QTRY_VERIFY_WITH_TIMEOUT(!core.radioLoading(), 5000);

            gate.release();
            QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
            QTest::qWait(50);

            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.m_radioSession == nullptr);
            QCOMPARE(core.player()->queue().size(), std::size_t(1));
            QCOMPARE(core.player()->queue().front().path, sentinel.path);
            QVERIFY(runtime.flushHistory());
            QVERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 2. Disconnect race before the event loop delivers disconnected():
        // synchronous socket liveness check blocks late queue replacement.
        {
            gate.reset();
            muzaiten::test::NativeTestSocket socket;
            socket.connectToServer(serverPath);
            QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
            const QJsonObject req{
                {QStringLiteral("command"), QStringLiteral("start-mix")},
                {QStringLiteral("args"), QJsonObject{{QStringLiteral("mode"), QStringLiteral("rediscovery")}}},
            };
            socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
            socket.flush();
            QVERIFY(gate.waitArrived());

            socket.abort();
            gate.release();
            QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
            QTest::qWait(50);

            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.m_radioSession == nullptr);
            QVERIFY(!core.radioLoading());
            QCOMPARE(core.player()->queue().size(), std::size_t(1));
            QCOMPARE(core.player()->queue().front().path, sentinel.path);
            QVERIFY(runtime.flushHistory());
            QVERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 3. Server-side deadline expires before worker finishes: client gets a
        // definitive timeout error and late completion leaves the queue intact.
        {
            gate.reset();
            muzaiten::test::NativeTestSocket socket;
            socket.connectToServer(serverPath);
            QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
            const QJsonObject req{
                {QStringLiteral("command"), QStringLiteral("start-artist-radio")},
                {QStringLiteral("args"), QJsonObject{
                    {QStringLiteral("artist"), artistName(2)},
                    {QStringLiteral("timeout_ms"), 150},
                }},
            };
            socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
            socket.flush();
            QVERIFY(gate.waitArrived());

            QByteArray rawReply;
            QVERIFY(QTest::qWaitFor([&] {
                rawReply += socket.readAll();
                return rawReply.contains('\n');
            }, 3000));
            const QJsonObject reply = QJsonDocument::fromJson(rawReply.left(rawReply.indexOf('\n'))).object();
            QVERIFY(!reply.value(QStringLiteral("ok")).toBool());
            QCOMPARE(reply.value(QStringLiteral("error")).toString(), QStringLiteral("radio start timed out"));
            QVERIFY(!core.radioLoading());

            gate.release();
            QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
            QTest::qWait(50);

            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.m_radioSession == nullptr);
            QCOMPARE(core.player()->queue().size(), std::size_t(1));
            QCOMPARE(core.player()->queue().front().path, sentinel.path);
            QVERIFY(runtime.flushHistory());
            QVERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 4. Completion dispatched after the monotonic deadline elapsed before
        // the overdue QTimer fires: final boundary rejects queue mutation and
        // replies with the timeout error.
        {
            core.m_radioPreparationWorkerHook = {};
            const auto clearFinishedHook = qScopeGuard([&] { core.m_radioPreparationFinishedHook = {}; });
            core.m_radioPreparationFinishedHook = []() {
                QThread::msleep(220);
            };
            muzaiten::test::NativeTestSocket socket;
            socket.connectToServer(serverPath);
            QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
            const QJsonObject req{
                {QStringLiteral("command"), QStringLiteral("start-artist-radio")},
                {QStringLiteral("args"), QJsonObject{
                    {QStringLiteral("artist"), artistName(3)},
                    {QStringLiteral("timeout_ms"), 120},
                }},
            };
            socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
            socket.flush();

            QByteArray rawReply;
            QVERIFY(QTest::qWaitFor([&] {
                rawReply += socket.readAll();
                return rawReply.contains('\n');
            }, 5000));
            const QJsonObject reply = QJsonDocument::fromJson(rawReply.left(rawReply.indexOf('\n'))).object();
            QVERIFY(!reply.value(QStringLiteral("ok")).toBool());
            QCOMPARE(reply.value(QStringLiteral("error")).toString(), QStringLiteral("radio start timed out"));
            QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
            QTest::qWait(50);

            QVERIFY(!core.radioLoading());
            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.m_radioSession == nullptr);
            QCOMPARE(core.player()->queue().size(), std::size_t(1));
            QCOMPARE(core.player()->queue().front().path, sentinel.path);
            QVERIFY(runtime.flushHistory());
            QVERIFY(core.listenHistory()->radioPickEvents().empty());
        }

        // 5. Invalid timeout_ms overrides (non-numeric, non-positive, oversized)
        // are rejected explicitly without starting preparation or touching the queue.
        {
            core.m_radioPreparationWorkerHook = {};
            const QList<QJsonValue> badTimeouts{
                QJsonValue(0),
                QJsonValue(-50),
                QJsonValue(QStringLiteral("500")),
                QJsonValue(QJsonValue::Null),
                QJsonValue(true),
                QJsonValue(9999999),
            };
            for (const QJsonValue &bad : badTimeouts) {
                muzaiten::test::NativeTestSocket socket;
                socket.connectToServer(serverPath);
                QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
                const QJsonObject req{
                    {QStringLiteral("command"), QStringLiteral("start-artist-radio")},
                    {QStringLiteral("args"), QJsonObject{
                        {QStringLiteral("artist"), artistName(4)},
                        {QStringLiteral("timeout_ms"), bad},
                    }},
                };
                socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
                socket.flush();

                QByteArray rawReply;
                QVERIFY(QTest::qWaitFor([&] {
                    rawReply += socket.readAll();
                    return rawReply.contains('\n');
                }, 3000));
                const QJsonObject reply = QJsonDocument::fromJson(rawReply.left(rawReply.indexOf('\n'))).object();
                QVERIFY(!reply.value(QStringLiteral("ok")).toBool());
                QVERIFY(!reply.value(QStringLiteral("error")).toString().isEmpty());
                QVERIFY(!core.radioLoading());
                QVERIFY(!core.player()->radioActive());
                QCOMPARE(core.player()->queue().size(), std::size_t(1));
                QCOMPARE(core.player()->queue().front().path, sentinel.path);
            }
        }

        // 6. Omitted timeout_ms still enforces a bounded server-side deadline timer.
        {
            gate.reset();
            core.m_radioPreparationWorkerHook = [&gate]() { gate.enter(); };
            muzaiten::test::NativeTestSocket socket;
            socket.connectToServer(serverPath);
            QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
            const QJsonObject req{
                {QStringLiteral("command"), QStringLiteral("start-artist-radio")},
                {QStringLiteral("args"), QJsonObject{
                    {QStringLiteral("artist"), artistName(4)},
                }},
            };
            socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
            socket.flush();
            QVERIFY(gate.waitArrived());

            bool foundBoundedTimer = false;
            for (const auto &[prepId, intervalMs] : core.m_activeDeferredRadioDeadlines) {
                Q_UNUSED(prepId);
                if (intervalMs > 0 && intervalMs <= 30000) {
                    foundBoundedTimer = true;
                    break;
                }
            }
            QVERIFY2(foundBoundedTimer, "Expected bounded default deadline timer when timeout_ms is omitted");

            gate.release();
            QByteArray rawReply;
            QVERIFY(QTest::qWaitFor([&] {
                rawReply += socket.readAll();
                return rawReply.contains('\n');
            }, 5000));
            const QJsonObject reply = QJsonDocument::fromJson(rawReply.left(rawReply.indexOf('\n'))).object();
            QVERIFY(reply.value(QStringLiteral("ok")).toBool());
            QCOMPARE(reply.value(QStringLiteral("radio")).toString(), QStringLiteral("started"));
            core.stopRadio();
        }

        // 7. Deadline crossed after the outer acceptance check and before the
        // installation commit boundary: rejects queue replacement and replies
        // with the timeout error.
        {
            core.m_radioPreparationWorkerHook = {};
            const Track freshSentinel = sentinelQueue(core);
            const auto clearCommitHook = qScopeGuard([&] { core.m_radioPreparationBeforeCommitHook = {}; });
            core.m_radioPreparationBeforeCommitHook = []() {
                QThread::msleep(220);
            };
            muzaiten::test::NativeTestSocket socket;
            socket.connectToServer(serverPath);
            QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
            const QJsonObject req{
                {QStringLiteral("command"), QStringLiteral("start-artist-radio")},
                {QStringLiteral("args"), QJsonObject{
                    {QStringLiteral("artist"), artistName(1)},
                    {QStringLiteral("timeout_ms"), 120},
                }},
            };
            socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
            socket.flush();

            QByteArray rawReply;
            QVERIFY(QTest::qWaitFor([&] {
                rawReply += socket.readAll();
                return rawReply.contains('\n');
            }, 5000));
            const QJsonObject reply = QJsonDocument::fromJson(rawReply.left(rawReply.indexOf('\n'))).object();
            QVERIFY(!reply.value(QStringLiteral("ok")).toBool());
            QCOMPARE(reply.value(QStringLiteral("error")).toString(), QStringLiteral("radio start timed out"));
            QVERIFY(RuntimeFixture::waitForThreads(core.m_radioWorkers));
            QTest::qWait(50);

            QVERIFY(!core.radioLoading());
            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.m_radioSession == nullptr);
            QCOMPARE(core.player()->queue().size(), std::size_t(1));
            QCOMPARE(core.player()->queue().front().path, freshSentinel.path);
        }

        // 8. Deadline crossed inside a synchronous observer after the commit
        // boundary (radioActiveChanged(true) before clearAll): once committed,
        // the queue replacement and IPC reply stay consistent ("started",
        // never "radio start timed out").
        {
            core.m_radioPreparationWorkerHook = {};
            core.m_radioPreparationBeforeCommitHook = {};
            const Track freshSentinel = sentinelQueue(core);
            bool stalledOnActivate = false;
            const auto stallConn = core.player()->radioActiveChanged.connectScoped(
                [&stalledOnActivate](bool active) {
                    if (active && !stalledOnActivate) {
                        stalledOnActivate = true;
                        QThread::msleep(220);
                    }
                });

            muzaiten::test::NativeTestSocket socket;
            socket.connectToServer(serverPath);
            QVERIFY(QTest::qWaitFor([&] { return socket.isConnected(); }, 2000));
            const QJsonObject req{
                {QStringLiteral("command"), QStringLiteral("start-artist-radio")},
                {QStringLiteral("args"), QJsonObject{
                    {QStringLiteral("artist"), artistName(2)},
                    {QStringLiteral("timeout_ms"), 120},
                }},
            };
            socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
            socket.flush();

            QByteArray rawReply;
            QVERIFY(QTest::qWaitFor([&] {
                rawReply += socket.readAll();
                return rawReply.contains('\n');
            }, 5000));
            const QJsonObject reply = QJsonDocument::fromJson(rawReply.left(rawReply.indexOf('\n'))).object();
            QVERIFY(stalledOnActivate);
            QVERIFY(reply.value(QStringLiteral("ok")).toBool());
            QCOMPARE(reply.value(QStringLiteral("radio")).toString(), QStringLiteral("started"));
            QVERIFY(core.player()->radioActive());
            QVERIFY(!core.player()->queue().empty());
            QVERIFY(core.player()->queue().front().path != freshSentinel.path);
            core.stopRadio();
        }
    }

    void expandedNeighborCandidatePathsFindsTwoHopNeighborsAndPrefersSonicPool()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Database db(QStringLiteral("radio-two-hop-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

        const auto addFileTrack = [&](const QString &name, const QStringList &genres,
                                      const QString &rgMbid = {}) -> Track {
            Track t;
            t.parentDir = dir.path().toStdString();
            t.filename = name.toStdString();
            t.path = dir.filePath(name).toStdString();
            t.title = name.toStdString();
            t.artistName = t.albumArtistName = (QStringLiteral("Artist ") + name).toStdString();
            t.albumTitle = (QStringLiteral("Album ") + name).toStdString();
            t.musicBrainz.releaseGroupId = rgMbid.toStdString();
            t.codec = "flac";
            t.durationMs = 180000;
            MetadataBlob::FullMetadata md;
            if (!genres.isEmpty()) {
                std::vector<std::string> gs;
                for (const QString &g : genres) gs.push_back(g.toStdString());
                md.tags.emplace("GENRE", std::move(gs));
            }
            const auto enc = MetadataBlob::encode(md);
            t.fullMetadataBlob = enc.data;
            t.fullMetadataRawSize = enc.rawSize;
            QFile f(QString::fromStdString(t.path));
            if (!f.open(QIODevice::WriteOnly)) return {};
            f.write("x");
            if (!db.upsertTrack(t)) return {};
            return t;
        };

        const Track anchor = addFileTrack(QStringLiteral("anchor.flac"), {QStringLiteral("Rock")}, QStringLiteral("rg-anchor"));
        const Track hop1 = addFileTrack(QStringLiteral("hop1.flac"), {});
        const Track hop2 = addFileTrack(QStringLiteral("hop2.flac"), {});
        const Track unrelated = addFileTrack(QStringLiteral("unrelated.flac"), {QStringLiteral("Rock")});
        QVERIFY(!anchor.path.empty() && !hop1.path.empty() && !hop2.path.empty() && !unrelated.path.empty());

        // Build a minimal v3 FeatureStore with 1-hop (100 -> 200) and 2-hop (200 -> 300) edges.
        const QString featuresPath = dir.filePath(QStringLiteral("features.sqlite"));
        {
            auto fdb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(featuresPath));
            QVERIFY(fdb.has_value());
            QVERIFY(fdb->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            QVERIFY(fdb->exec("INSERT INTO meta VALUES('schema_version','3')").has_value());
            QVERIFY(fdb->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
            QVERIFY(fdb->exec("CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT DEFAULT 'ok')").has_value());
            QVERIFY(fdb->exec("CREATE TABLE track_neighbors(content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER, cosine REAL, PRIMARY KEY(content_group_id, neighbor_group_id))").has_value());
            for (int g : {100, 200, 300, 400}) {
                QVERIFY(fdb->exec("INSERT INTO content_groups VALUES(" + std::to_string(g) + ")").has_value());
            }
            const std::vector<std::pair<std::string, int>> fileGroups{
                {anchor.path, 100}, {hop1.path, 200}, {hop2.path, 300}, {unrelated.path, 400},
            };
            auto q = fdb->prepare("INSERT INTO files(path, content_group_id, status) VALUES(?, ?, 'ok')");
            QVERIFY(q.has_value());
            for (const auto &[p, g] : fileGroups) {
                q->resetAndClear();
                q->bind(1, p);
                q->bind(2, g);
                QVERIFY(q->exec().has_value());
            }
            q->reset();
            QVERIFY(fdb->exec("INSERT INTO track_neighbors VALUES(100, 200, 1, 0.92)").has_value());
            QVERIFY(fdb->exec("INSERT INTO track_neighbors VALUES(200, 100, 1, 0.92)").has_value());
            QVERIFY(fdb->exec("INSERT INTO track_neighbors VALUES(200, 300, 2, 0.85)").has_value());
        }

        FeatureStore features(featuresPath.toStdString());
        QVERIFY(features.isOpen());
        const RadioSources sources(&db, &features, static_cast<const ListenHistoryStore *>(nullptr));

        // 1-hop helper stays 1-hop; expanded helper reaches hop2 via hop1.
        QCOMPARE(sources.neighborCandidatePaths({anchor.path}), (std::vector<std::string>{hop1.path}));
        QCOMPARE(sources.expandedNeighborCandidatePaths({anchor.path}, 10),
                 (std::vector<std::string>{hop1.path, hop2.path}));

        // seedCandidate uses unified albumGroupKey (rg:<mbid>).
        const TrackScorer::Candidate seedCand = sources.seedCandidate(anchor, {"rock"}, {});
        QCOMPARE(seedCand.albumKey, std::string("rg:rg-anchor"));

        // candidatePool puts 1-hop + 2-hop sonic neighbors ahead of genre rows.
        const std::vector<TrackScorer::Candidate> pool = sources.candidatePool(
            {"rock"}, {}, {}, {}, {anchor.path});
        QVERIFY(pool.size() >= 2);
        QCOMPARE(pool.at(0).path, hop1.path);
        QCOMPARE(pool.at(1).path, hop2.path);
    }

    // Claim: prepareArtistRadio and prepareRestoredRadio both build the same
    // L2-normalized multi-recording CLAP centroid from up to 8 distinct eligible
    // analyzed artist audio groups (honoring NeverRadio and duplicate copies),
    // shift scoring on a contrasting synthetic example in both pinned and drift
    // modes, keep synthetic seed identity and artist song eligibility intact,
    // and fall back cleanly when embeddings are absent or mixed incompatible.
    void artistRadioPreparationAndRestoreShareMultiRecordingCentroidAndFallbacks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Database db(QStringLiteral("artist-centroid-prep-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

        const auto encodeFloats = [](std::initializer_list<float> values) {
            QByteArray blob(static_cast<qsizetype>(values.size() * sizeof(float)), Qt::Uninitialized);
            auto *dst = reinterpret_cast<uchar *>(blob.data());
            qsizetype i = 0;
            for (float v : values) {
                quint32 bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                qToLittleEndian(bits, dst + i * static_cast<qsizetype>(sizeof(quint32)));
                ++i;
            }
            return blob;
        };

        const auto addFileTrack = [&](const QString &name, const QString &artist, const QString &title,
                                      int rating, bool userRating, const QString &genre = QStringLiteral("Rock"),
                                      const QString &mbid = {}) -> Track {
            Track t;
            t.parentDir = dir.path().toStdString();
            t.filename = name.toStdString();
            t.path = dir.filePath(name).toStdString();
            t.title = title.toStdString();
            t.artistName = t.albumArtistName = artist.toStdString();
            t.albumTitle = (QStringLiteral("Album ") + name).toStdString();
            t.date = "2005";
            t.musicBrainz.recordingId = mbid.toStdString();
            t.codec = "flac";
            t.durationMs = 200000;
            t.rating0To100 = rating;
            t.effectiveRating0To100 = rating;
            t.hasUserRating = userRating;
            MetadataBlob::FullMetadata md;
            md.tags.emplace("GENRE", std::vector<std::string>{genre.toStdString()});
            const auto enc = MetadataBlob::encode(md);
            t.fullMetadataBlob = enc.data;
            t.fullMetadataRawSize = enc.rawSize;
            QFile f(QString::fromStdString(t.path));
            if (!f.open(QIODevice::WriteOnly)) return {};
            f.write(name.toUtf8());
            if (!db.upsertTrack(t)) return {};
            if (userRating && rating >= 0) {
                if (!db.setUserTrackRating(t.path, rating)) return {};
            }
            return db.trackForPath(t.path);
        };

        const QString targetArtist = QStringLiteral("Centroid Band");
        // Representative (rating 100) is an outlier along [1, 0], duplicated by repDup in the same group.
        const Track rep = addFileTrack(QStringLiteral("a-rep.flac"), targetArtist, QStringLiteral("Ballad Intro"),
                                       100, true, QStringLiteral("Rock"), QStringLiteral("mbid-rep"));
        const Track repDup = addFileTrack(QStringLiteral("a-rep-dup.flac"), targetArtist, QStringLiteral("Ballad Intro"),
                                          98, true, QStringLiteral("Rock"), QStringLiteral("mbid-rep"));
        // NeverRadio track (rating 99) points along [1, 0] and must be excluded from the centroid.
        const Track neverTrack = addFileTrack(QStringLiteral("a-never.flac"), targetArtist, QStringLiteral("Excluded Skit"),
                                              99, true);
        QVERIFY(db.setTrackFlag(neverTrack.path, Database::TrackFlag::NeverRadio, true));
        // Unanalyzed sparse track (rating 97) must not block analyzed lower-rated tracks.
        const Track sparseTrack = addFileTrack(QStringLiteral("a-sparse.flac"), targetArtist, QStringLiteral("Unanalyzed"),
                                               97, true);
        // Three core tracks point along [0, 1].
        const Track core1 = addFileTrack(QStringLiteral("a-core1.flac"), targetArtist, QStringLiteral("Core 1"), 95, true);
        const Track core2 = addFileTrack(QStringLiteral("a-core2.flac"), targetArtist, QStringLiteral("Core 2"), 90, true);
        const Track core3 = addFileTrack(QStringLiteral("a-core3.flac"), targetArtist, QStringLiteral("Core 3"), 85, true);

        // Two contrasting candidate pool tracks with identical metadata/ratings:
        const Track outlierCandidate = addFileTrack(QStringLiteral("cand-outlier.flac"), QStringLiteral("Other Outlier"),
                                                    QStringLiteral("Outlier Match"), 70, false);
        const Track coreCandidate = addFileTrack(QStringLiteral("cand-core.flac"), QStringLiteral("Other Core"),
                                                 QStringLiteral("Core Match"), 70, false);
        QVERIFY(!rep.path.empty() && !repDup.path.empty() && !neverTrack.path.empty()
                && !sparseTrack.path.empty() && !core1.path.empty() && !core2.path.empty()
                && !core3.path.empty() && !outlierCandidate.path.empty() && !coreCandidate.path.empty());

        const QString featuresPath = dir.filePath(QStringLiteral("features.sqlite"));
        {
            auto fdb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(featuresPath));
            QVERIFY(fdb.has_value());
            QVERIFY(fdb->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            QVERIFY(fdb->exec("INSERT INTO meta VALUES('schema_version','5')").has_value());
            QVERIFY(fdb->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
            QVERIFY(fdb->exec(
                "CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL DEFAULT 0,"
                " size INTEGER NOT NULL DEFAULT 0, content_group_id INTEGER,"
                " analyzed_at INTEGER NOT NULL DEFAULT 0, status TEXT NOT NULL DEFAULT 'ok')").has_value());
            QVERIFY(fdb->exec(
                "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                " spectral_centroid_mean_hz REAL, energy REAL, extractor TEXT NOT NULL, version TEXT NOT NULL)").has_value());
            QVERIFY(fdb->exec(
                "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)").has_value());
            QVERIFY(fdb->exec(
                "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
                " vector BLOB, PRIMARY KEY(content_group_id, generation_id))").has_value());
            QVERIFY(fdb->exec(
                "CREATE TABLE track_neighbors(content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER,"
                " cosine REAL, generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
                " PRIMARY KEY(content_group_id, generation_id, rank))").has_value());
            const QString sha = QString(64, u'a');
            {
                auto q = fdb->prepare(
                    "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-clap', ?, 'rev1', 2, 1)");
                QVERIFY(q.has_value());
                SqlUtil::bindText(*q, 1, sha);
                QVERIFY(q->exec().has_value());
            }

            for (int g : {10, 11, 12, 13, 14, 100, 200}) {
                QVERIFY(fdb->exec("INSERT INTO content_groups VALUES(" + std::to_string(g) + ")").has_value());
            }
            const std::vector<std::pair<std::string, int>> fileGroups{
                {rep.path, 10},
                {repDup.path, 10},
                {neverTrack.path, 11},
                {core1.path, 12},
                {core2.path, 13},
                {core3.path, 14},
                {outlierCandidate.path, 100},
                {coreCandidate.path, 200},
            };
            {
                auto q = fdb->prepare("INSERT INTO files(path, content_group_id, status) VALUES(?, ?, 'ok')");
                QVERIFY(q.has_value());
                for (const auto &[p, g] : fileGroups) {
                    q->resetAndClear();
                    q->bind(1, p);
                    q->bind(2, g);
                    QVERIFY(q->exec().has_value());
                }
            }
            const QList<QPair<int, QByteArray>> embRows{
                {10, encodeFloats({2.0F, 0.0F})},  // non-unit outlier rep
                {11, encodeFloats({1.0F, 0.0F})},  // NeverRadio excluded
                {12, encodeFloats({0.0F, 3.0F})},  // non-unit core 1
                {13, encodeFloats({0.0F, 1.0F})},  // core 2
                {14, encodeFloats({0.0F, 1.0F})},  // core 3
                {100, encodeFloats({1.0F, 0.0F})}, // outlier pool match
                {200, encodeFloats({0.0F, 1.0F})}, // core pool match
            };
            {
                auto q = fdb->prepare("INSERT INTO embeddings VALUES(?, 1, 2, ?)");
                QVERIFY(q.has_value());
                for (const auto &[g, blob] : embRows) {
                    q->resetAndClear();
                    q->bind(1, g);
                    SqlUtil::bindBlob(*q, 2, blob);
                    QVERIFY(q->exec().has_value());
                }
            }
        }

        const auto audioComponent = [](const std::vector<TrackScorer::Component> &components) {
            for (const auto &c : components) {
                if (c.name == "audio") return c.value;
            }
            return 0.0;
        };
        const auto resolve = [&](const std::string &path) { return db.trackForPath(path); };

        // 1. Fresh preparation produces the normalized 4-group centroid ([1, 3] / sqrt(10)),
        //    preserves synthetic seed identity, and scores coreCandidate above outlierCandidate.
        FeatureStore features(featuresPath.toStdString());
        QVERIFY(features.isOpen());
        const RadioSources sources(&db, &features, static_cast<const ListenHistoryStore *>(nullptr));
        const ArtistRadioInputs inputs = prepareArtistRadio(sources, targetArtist.toStdString());
        QCOMPARE(inputs.representative.path, rep.path);
        QVERIFY(inputs.seedCandidate.path.empty());
        QVERIFY(inputs.seedCandidate.songKey.empty());
        QCOMPARE(inputs.seedCandidate.contentGroupId, std::int64_t(-1));
        QCOMPARE(inputs.seedCandidate.audioCentroid.size(), std::size_t(2));
        const float expectedX = static_cast<float>(1.0 / std::sqrt(10.0));
        const float expectedY = static_cast<float>(3.0 / std::sqrt(10.0));
        QVERIFY(std::abs(inputs.seedCandidate.audioCentroid.at(0) - expectedX) < 1e-5F);
        QVERIFY(std::abs(inputs.seedCandidate.audioCentroid.at(1) - expectedY) < 1e-5F);

        // Compare matching session modes. A drifting session updates its
        // musical context as it selects tracks, unlike a pinned session.
        const muzaiten::native::Json savedArtistState{
            {"active", true},
            {"kind", "artist"},
            {"artistName", targetArtist.toStdString()},
        };
        for (const std::string &anchorMode : {std::string("pinned"), std::string("drift")}) {
            RestoredRadioRequest req;
            req.state = savedArtistState;
            req.kind = "artist";
            req.anchorMode = anchorMode;
            req.exploration = 0;
            req.nowSecs = 1'700'000'000;
            req.weights = TrackScorer::defaultWeights();
            req.sessionDecay = TrackScorer::defaultSessionDecay();
            std::mt19937_64 rng(777u);
            auto fresh = anchorMode == "pinned"
                ? std::make_unique<RadioSession>(inputs.pool, inputs.affinities, inputs.genreIdf,
                    inputs.seedCandidate, req.exploration, req.nowSecs, &rng, req.weights,
                    inputs.embeddings, req.sessionDecay)
                : std::make_unique<RadioSession>(inputs.pool, inputs.affinities, inputs.genreIdf,
                    std::vector<TrackScorer::Candidate>{inputs.seedCandidate}, RadioSession::ContextMode::MovingContext,
                    req.exploration, req.nowSecs, &rng, req.weights, inputs.embeddings, req.sessionDecay);
            QCOMPARE(fresh->nextTracks(2, {}, resolve).size(), std::size_t(2));
            const double freshCoreAudio = audioComponent(fresh->reasonComponentsFor(coreCandidate.path));
            const double freshOutlierAudio = audioComponent(fresh->reasonComponentsFor(outlierCandidate.path));
            QVERIFY(freshCoreAudio > freshOutlierAudio + 0.5);
            const RestoredRadio restored = prepareRestoredRadio(sources, req);
            QVERIFY2(restored.session != nullptr, restored.discardReason.c_str());
            QCOMPARE(restored.representativePath, rep.path);
            const std::vector<Track> picks = restored.session->nextTracks(2, {}, resolve);
            QCOMPARE(picks.size(), std::size_t(2));
            const double restoredCoreAudio = audioComponent(restored.session->reasonComponentsFor(coreCandidate.path));
            const double restoredOutlierAudio = audioComponent(restored.session->reasonComponentsFor(outlierCandidate.path));
            QVERIFY(restoredCoreAudio > restoredOutlierAudio + 0.5);
            QVERIFY(std::abs(restoredCoreAudio - freshCoreAudio) < 1e-5);
            QVERIFY(std::abs(restoredOutlierAudio - freshOutlierAudio) < 1e-5);
        }

        // 3. Mixed incompatible active generations in v5 fall back cleanly to genre/era scoring.
        {
            auto fdb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(featuresPath));
            QVERIFY(fdb.has_value());
            QVERIFY(fdb->exec(SqlUtil::toUtf8(QStringLiteral(
                "INSERT INTO semantic_generations VALUES(2, 'clap', 'other-clap', '%1', 'rev2', 2, 1)")
                .arg(QString(64, u'b')))).has_value());
        }
        {
            FeatureStore mixedFeatures(featuresPath.toStdString());
            QVERIFY(mixedFeatures.isOpen());
            const RadioSources mixedSources(&db, &mixedFeatures, static_cast<const ListenHistoryStore *>(nullptr));
            const ArtistRadioInputs fallbackInputs = prepareArtistRadio(mixedSources, targetArtist.toStdString());
            QCOMPARE(fallbackInputs.representative.path, rep.path);
            QVERIFY(fallbackInputs.seedCandidate.audioCentroid.empty());
            QCOMPARE(fallbackInputs.seedCandidate.contentGroupId, std::int64_t(-1));
        }
    }

private:
    struct Outcome {
        std::optional<AppCore::RadioStartOutcome> outcome;
        int queueReplacements = 0;

        AppCore::RadioStartHooks hooks()
        {
            AppCore::RadioStartHooks hooks;
            hooks.beforeQueueReplaced = [this]() { ++queueReplacements; };
            hooks.finished = [this](AppCore::RadioStartOutcome finished) { outcome = finished; };
            return hooks;
        }
    };

    void populateLibrary(AppCore &core, std::vector<Track> *tracks = nullptr)
    {
        const QStringList genres{QStringLiteral("Bebop"), QStringLiteral("Hard Bop"), QStringLiteral("Krautrock")};
        QVERIFY(QDir(m_root->path()).mkpath(QStringLiteral("music")));
        for (int artist = 0; artist < kArtists; ++artist) {
            for (int number = 0; number < kTracksPerArtist; ++number) {
                Track track;
                track.parentDir = m_root->filePath(QStringLiteral("music")).toStdString();
                track.filename = QStringLiteral("a%1-t%2.flac").arg(artist).arg(number).toStdString();
                track.path = track.parentDir + "/" + track.filename;
                track.title = QStringLiteral("Track %1 by %2").arg(number).arg(artist).toStdString();
                track.artistName = track.albumArtistName = artistName(artist).toStdString();
                track.albumTitle = QStringLiteral("Album %1-%2").arg(artist).arg(number % 2).toStdString();
                track.trackNumber = number + 1;
                track.date = std::to_string(1960 + artist * 7 + number);
                track.durationMs = 180000 + number * 1000;
                track.codec = "flac";
                MetadataBlob::FullMetadata metadata;
                std::vector<std::string> trackGenres{genres.at(artist % genres.size()).toStdString()};
                if (number % 3 == 0) {
                    trackGenres.push_back(genres.at((artist + 1) % genres.size()).toStdString());
                }
                metadata.tags.emplace("GENRE", std::move(trackGenres));
                const auto encoded = MetadataBlob::encode(metadata);
                track.fullMetadataBlob = encoded.data;
                track.fullMetadataRawSize = encoded.rawSize;
                QFile file(QString::fromStdString(track.path));
                QVERIFY(file.open(QIODevice::WriteOnly));
                QVERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
                if (tracks != nullptr) {
                    tracks->push_back(track);
                }
            }
        }
        QVERIFY(core.database()->setGenreAlias("hard bop", "bebop"));
    }

    // A track the library did not have, which moves its revision.
    void addTrack(AppCore &core, int number)
    {
        Track track;
        track.parentDir = m_root->filePath(QStringLiteral("music")).toStdString();
        track.filename = QStringLiteral("added-%1.flac").arg(number).toStdString();
        track.path = track.parentDir + "/" + track.filename;
        track.title = QStringLiteral("Added track %1").arg(number).toStdString();
        track.artistName = track.albumArtistName = "Added artist";
        track.durationMs = 180000;
        track.codec = "flac";
        QVERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
    }

    Track sentinelQueue(AppCore &core)
    {
        Track sentinel;
        sentinel.path = "/radio-preparation-sentinel.flac";
        core.player()->resetQueue({sentinel}, 0);
        return sentinel;
    }

    void removeArtist(AppCore &core, const std::vector<Track> &tracks, const QString &artist)
    {
        const std::string artistStd = artist.toStdString();
        std::vector<std::string> paths;
        for (const Track &track : tracks) {
            if (track.artistName == artistStd) {
                paths.push_back(track.path);
            }
        }
        QCOMPARE(core.database()->markTracksMissing(paths), static_cast<int>(paths.size()));
        QCOMPARE(core.database()->removeMissingTracks(), static_cast<int>(paths.size()));
    }

    std::unique_ptr<QTemporaryDir> m_root;
};

QTEST_MAIN(RadioStartPreparationTest)
#include "test_radio_start_preparation.moc"
