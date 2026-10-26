// Just-in-time radio through the real AppCore provider: one pick per played
// track. A pick prepared ahead of a track boundary is the one that plays, and
// a pick that never plays leaves no history event and no constraint state.
#include <sstream>
#define private public
#include "app/AppCore.h"
#include "player/PlayerCore.h"
#undef private
#include "RuntimeFixture.h"

#include "core/FoldKey.h"
#include "db/Database.h"
#include "playback/PlaybackBackend.h"
#include "reco/RadioSession.h"
#include "scrobble/ListenHistoryStore.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QtTest>

namespace {

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const QUrl &url) override { m_source = url; m_state = State::Playing; }
    void prepareNext(const QUrl &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(qint64) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    qint64 position() const override { return 0; }
    qint64 duration() const override { return 180000; }

private:
    QUrl m_source;
    State m_state = State::Stopped;
};

constexpr qint64 kNowSecs = 1'000'000'000;
constexpr quint32 kSessionSeed = 20261019;

struct LibraryTrack {
    Track track;
    TrackScorer::Candidate candidate;
};

QStringList pathsOf(const QVector<Track> &tracks, int from = 0)
{
    QStringList paths;
    for (int row = from; row < tracks.size(); ++row) {
        paths.push_back(tracks.at(row).path);
    }
    return paths;
}

QStringList historyPaths(RuntimeFixture &runtime)
{
    if (!runtime.flushHistory()) {
        QTest::qFail("Listening history did not commit", __FILE__, __LINE__);
        return {};
    }
    AppCore &core = runtime.core();
    QStringList paths;
    for (const ListenHistoryStore::RadioPickEvent &event : core.listenHistory()->radioPickEvents()) {
        paths.push_back(event.track.path);
    }
    return paths;
}

QStringList usedPaths(AppCore &core)
{
    QStringList paths;
    for (const QJsonValue &value : core.m_radioSession->constraintState().value(QStringLiteral("usedPaths")).toArray()) {
        paths.push_back(value.toString());
    }
    paths.sort();
    return paths;
}

} // namespace

class RadioJitTest final : public QObject {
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
        m_root = std::make_unique<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/radio-jit-XXXXXX"));
        QVERIFY(m_root->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_root->path().toUtf8());
        QVERIFY(QDir(m_root->path()).mkpath(QStringLiteral("music")));
        m_runtime = std::make_unique<RuntimeFixture>([this] {
            m_playback = new FakePlayback;
            return m_playback;
        });
        QVERIFY2(m_runtime->start(), qPrintable(m_runtime->startupError()));
        m_core = &m_runtime->core();
    }

    void cleanup()
    {
        if (m_runtime) QVERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_core = nullptr;
        m_playback = nullptr;
        m_root.reset();
    }

    // Caller-visible claim: the radio-pick history names exactly the picks
    // that played. Rejects a history that also records the pick prepared
    // ahead of each boundary and then discarded.
    void historyRecordsOnlyPlayedPicks()
    {
        startSession(pool(12));
        for (int step = 0; step < 5; ++step) {
            emit m_playback->finished();
        }

        const QStringList played = pathsOf(m_core->player()->queue(), 1);
        QCOMPARE(played.size(), 5);
        QCOMPARE(historyPaths(*m_runtime), played);
        QCOMPARE(m_core->m_radioPickPaths, QSet<QString>(played.cbegin(), played.cend()));
    }

    // Caller-visible claim: a pick that never plays leaves the repeat and
    // artist constraints untouched, so the next pick can still choose it or
    // its artist. Rejects a session that stops early because a discarded
    // pick used up the only candidate (repeat) or throttled the only
    // remaining artist (artist).
    void discardedPickDoesNotConstrainLaterPicks_data()
    {
        QTest::addColumn<int>("candidates");
        QTest::addColumn<bool>("sharedArtist");
        QTest::newRow("repeat") << 1 << false;
        QTest::newRow("artist") << 2 << true;
    }

    void discardedPickDoesNotConstrainLaterPicks()
    {
        QFETCH(int, candidates);
        QFETCH(bool, sharedArtist);
        const QVector<LibraryTrack> library = pool(candidates, sharedArtist);
        startSession(library);

        emit m_playback->finished();

        const QStringList played = pathsOf(m_core->player()->queue(), 1);
        QCOMPARE(played.size(), 1);
        QCOMPARE(historyPaths(*m_runtime), played);
        QStringList expectedUsed{m_seed.path, played.first()};
        expectedUsed.sort();
        QCOMPARE(usedPaths(*m_core), expectedUsed);
    }

    // Caller-visible claim: for a fixed session seed, radio plays the same
    // sequence a session produces when every pick it makes is played. Rejects
    // an owned RNG that advances for a discarded pick, which shifts every
    // later draw.
    void fixedSeedPlaysThePickSequence()
    {
        const QVector<LibraryTrack> library = pool(12);
        startSession(library);
        for (int step = 0; step < 6; ++step) {
            emit m_playback->finished();
        }

        QRandomGenerator referenceRng(kSessionSeed);
        RadioSession reference = session(library, &referenceRng);
        reference.notePlayed(m_seed);
        QSet<QString> exclude{m_seed.path};
        QStringList expected;
        for (int step = 0; step < 6; ++step) {
            const QVector<Track> picks = reference.nextTracks(1, exclude, [this](const QString &path) {
                return m_core->database()->trackForPath(path);
            });
            QCOMPARE(picks.size(), 1);
            expected.push_back(picks.first().path);
            exclude.insert(picks.first().path);
            reference.notePlayed(picks.first());
        }

        QCOMPARE(pathsOf(m_core->player()->queue(), 1), expected);
    }

    // Caller-visible claim: a pick prepared before the session changed is
    // replaced at the boundary by one drawn from the changed session, and
    // only the replacement is recorded. Rejects playing a pick scored against
    // settings the user has since changed, and recording both.
    void pickPreparedBeforeSessionChangeIsReplaced()
    {
        startSession(pool(12));
        int proposals = 0;
        countProposals(&proposals);
        m_core->setRadioExploration(90, /*persist=*/false);

        emit m_playback->finished();

        // The replacement, then the pick prepared for the next boundary.
        QCOMPARE(proposals, 2);
        const QStringList played = pathsOf(m_core->player()->queue(), 1);
        QCOMPARE(played.size(), 1);
        QCOMPARE(historyPaths(*m_runtime), played);
        QStringList expectedUsed{m_seed.path, played.first()};
        expectedUsed.sort();
        QCOMPARE(usedPaths(*m_core), expectedUsed);
    }

    // Caller-visible claim: a track excluded from radio after it was drawn
    // never plays as the prepared pick. Rejects playing a pick the user has
    // since marked Never play on radio.
    void pickExcludedBeforeItsBoundaryNeverPlays()
    {
        const QVector<LibraryTrack> library = pool(2);
        startSession(library);
        for (const LibraryTrack &entry : library) {
            QVERIFY(m_core->setTrackFlagForSong(entry.track.path, QStringLiteral("never_radio"), true));
        }

        emit m_playback->finished();

        QCOMPARE(pathsOf(m_core->player()->queue()), QStringList{m_seed.path});
        QVERIFY(historyPaths(*m_runtime).isEmpty());
    }

private:
    // Counts the provider's proposals from here on.
    void countProposals(int *proposals)
    {
        PlayerCore *player = m_core->player();
        player->m_radioTracks = [inner = player->m_radioTracks, proposals](int count, const QSet<QString> &exclude) {
            ++*proposals;
            return inner(count, exclude);
        };
    }

    Track libraryTrack(const QString &name, const QString &artist)
    {
        Track track;
        track.path = m_root->filePath(QStringLiteral("music/%1.flac").arg(name));
        track.parentDir = m_root->filePath(QStringLiteral("music"));
        track.filename = QFileInfo(track.path).fileName();
        track.title = name;
        track.artistName = track.albumArtistName = artist;
        track.albumTitle = QStringLiteral("Album %1").arg(name);
        track.durationMs = 180000;
        track.codec = QStringLiteral("flac");
        QFile file(track.path);
        if (!file.open(QIODevice::WriteOnly) || file.write("fake playback fixture\n") <= 0) {
            qFatal("cannot write fixture %s", qPrintable(track.path));
        }
        if (!m_core->database()->upsertTrack(track)) {
            qFatal("cannot store fixture %s", qPrintable(m_core->database()->lastError()));
        }
        return m_core->database()->trackForPath(track.path);
    }

    QVector<LibraryTrack> pool(int count, bool sharedArtist = false)
    {
        QVector<LibraryTrack> library;
        for (int index = 0; index < count; ++index) {
            const QString name = QStringLiteral("pick-%1").arg(index, 2, 10, QLatin1Char('0'));
            const QString artist = sharedArtist ? QStringLiteral("Shared artist") : QStringLiteral("Artist %1").arg(name);
            LibraryTrack entry;
            entry.track = libraryTrack(name, artist);
            entry.candidate.path = entry.track.path;
            entry.candidate.songKey = QStringLiteral("song:%1").arg(name);
            entry.candidate.artistFolded = FoldKey::fold(artist);
            entry.candidate.albumKey = QStringLiteral("album:%1").arg(name);
            entry.candidate.genresFolded = {QStringLiteral("rock")};
            library.push_back(entry);
        }
        return library;
    }

    static RadioSession session(const QVector<LibraryTrack> &library, QRandomGenerator *rng)
    {
        QVector<TrackScorer::Candidate> candidates;
        for (const LibraryTrack &entry : library) {
            candidates.push_back(entry.candidate);
        }
        return RadioSession(candidates, {}, {}, QVector<TrackScorer::Candidate>{},
                            RadioSession::ContextMode::MovingContext, 30, kNowSecs, rng);
    }

    // A drifting just-in-time session whose seed is current at the queue end.
    void startSession(const QVector<LibraryTrack> &library)
    {
        m_seed = libraryTrack(QStringLiteral("seed"), QStringLiteral("Seed artist"));
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        m_core->m_radioSession = std::make_unique<RadioSession>(session(library, &m_rng));
        m_core->m_radioSessionKind = QStringLiteral("seeded");
        m_core->m_radioSessionSeedPath = m_seed.path;
        m_core->m_radioSessionSeedPaths = {m_seed.path};
        m_core->m_radioSessionAnchorMode = QStringLiteral("drift");
        m_core->setRadioBatchSize(1);
        m_core->player()->setRadioActive(true);
        m_core->installRadioProvider(/*markPicksAsRadio=*/true);
        m_core->player()->playAt(0);
        QCOMPARE(m_core->player()->currentTrack().path, m_seed.path);
    }

    std::unique_ptr<QTemporaryDir> m_root;
    std::unique_ptr<RuntimeFixture> m_runtime;
    AppCore *m_core = nullptr;
    FakePlayback *m_playback = nullptr;
    QRandomGenerator m_rng;
    Track m_seed;
};

QTEST_MAIN(RadioJitTest)
#include "test_radio_jit.moc"
