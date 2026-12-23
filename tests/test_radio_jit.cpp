// Just-in-time radio through the real AppCore provider: one pick per played
// track. A pick prepared ahead of a track boundary is the one that plays, and
// a pick that never plays leaves no history event and no constraint state.
#include <sstream>
#include <any>
#define private public
#include "app/AppCore.h"
#include "player/PlayerCore.h"
#undef private
#include "NativeSignalSpy.h"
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
#include <random>
#include <QTemporaryDir>
#include <QtTest>

namespace {

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void setOutputMode(OutputMode mode, const std::string &device = {}) override
    {
        outputMode = mode;
        outputDevice = QString::fromStdString(device);
    }
    void play(const std::string &url) override
    {
        m_source = QString::fromStdString(url);
        m_state = State::Playing;
        emit stateChanged(m_state);
    }
    void prepareNext(const std::string &) override {}
    void pause() override
    {
        m_state = State::Paused;
        emit stateChanged(m_state);
    }
    void resume() override
    {
        m_state = State::Playing;
        emit stateChanged(m_state);
    }
    void stop() override
    {
        m_source.clear();
        m_state = State::Stopped;
        emit stateChanged(m_state);
    }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }

    OutputMode outputMode = OutputMode::Normal;
    QString outputDevice;

private:
    QString m_source;
    State m_state = State::Stopped;
};

constexpr qint64 kNowSecs = 1'000'000'000;
constexpr quint32 kSessionSeed = 20261019;

struct LibraryTrack {
    Track track;
    TrackScorer::Candidate candidate;
};

QStringList pathsOf(const std::vector<Track> &tracks, int from = 0)
{
    QStringList paths;
    for (std::size_t row = static_cast<std::size_t>(from); row < tracks.size(); ++row) {
        paths.push_back(QString::fromStdString(tracks.at(row).path));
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
        paths.push_back(QString::fromStdString(event.track.path));
    }
    return paths;
}

QStringList usedPaths(AppCore &core)
{
    QStringList paths;
    for (const auto &s : muzaiten::native::getStringList(core.m_radioSession->constraintState(), "usedPaths")) {
        paths.append(QString::fromStdString(s));
    }
    paths.sort();
    return paths;
}

std::unordered_set<std::string> toStdSet(const QStringList &items)
{
    std::unordered_set<std::string> out;
    for (const auto &s : items) out.insert(s.toStdString());
    return out;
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
        QCOMPARE(m_core->m_radioPickPaths, toStdSet(played));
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
        QStringList expectedUsed{QString::fromStdString(m_seed.path), played.first()};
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

        std::mt19937_64 referenceRng(kSessionSeed);
        RadioSession reference = session(library, &referenceRng);
        reference.notePlayed(m_seed);
        std::unordered_set<std::string> exclude{m_seed.path};
        QStringList expected;
        for (int step = 0; step < 6; ++step) {
            const std::vector<Track> picks = reference.nextTracks(1, exclude, [this](const std::string &path) {
                return m_core->database()->trackForPath(path);
            });
            QCOMPARE(picks.size(), std::size_t{1});
            expected.push_back(QString::fromStdString(picks.front().path));
            exclude.insert(picks.front().path);
            reference.notePlayed(picks.front());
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
        QStringList expectedUsed{QString::fromStdString(m_seed.path), played.first()};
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
            QVERIFY(m_core->setTrackFlagForSong(entry.track.path, "never_radio", true));
        }

        emit m_playback->finished();

        QCOMPARE(pathsOf(m_core->player()->queue()), QStringList{QString::fromStdString(m_seed.path)});
        QVERIFY(historyPaths(*m_runtime).isEmpty());
    }

    // Caller-visible claim: a JIT pick rejected by PlaybackStartPlan::Skip
    // leaves no radio pick history and does not consume repeat or artist
    // constraints. A later playable pick by the same artist, or the skipped
    // pick once playable, still plays and commits once.
    void skippedPickLeavesHistoryAndConstraintsUntouched()
    {
        // Single candidate skipped: stops cleanly with zero history/constraints,
        // and remains eligible once the planner admits it.
        const QVector<LibraryTrack> single = pool(1);
        startSession(single);
        bool skipCandidate = true;
        m_core->player()->setPlaybackStartPlanner([&](const Track &track) {
            PlayerCore::PlaybackStartPlan plan;
            if (skipCandidate && track.path == single.first().track.path) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
                plan.reason = "output policy skipped track";
            }
            return plan;
        });

        muzaiten::test::NativeSignalSpy skippedSpy(m_core->player()->trackStartSkipped);
        emit m_playback->finished();

        QCOMPARE(skippedSpy.count(), 1);
        QCOMPARE(skippedSpy.first().first().value<Track>().path, single.first().track.path);
        QCOMPARE(pathsOf(m_core->player()->queue()), QStringList{QString::fromStdString(m_seed.path)});
        QCOMPARE(m_playback->state(), PlaybackBackend::State::Stopped);
        QVERIFY(historyPaths(*m_runtime).isEmpty());
        QCOMPARE(usedPaths(*m_core), QStringList{QString::fromStdString(m_seed.path)});
        QVERIFY(m_core->m_radioPickPaths.empty());

        skipCandidate = false;
        m_core->player()->playAt(0);
        emit m_playback->finished();

        const QString singlePathQ = QString::fromStdString(single.first().track.path);
        QCOMPARE(pathsOf(m_core->player()->queue(), 1), QStringList{singlePathQ});
        QCOMPARE(historyPaths(*m_runtime), QStringList{singlePathQ});
        QStringList expectedSingle{QString::fromStdString(m_seed.path), singlePathQ};
        expectedSingle.sort();
        QCOMPARE(usedPaths(*m_core), expectedSingle);
        QCOMPARE(m_core->m_radioPickPaths, toStdSet({singlePathQ}));

        // Two same-artist candidates: skipping the prepared pick leaves the
        // artist unthrottled so the fallback plays and commits once.
        const QVector<LibraryTrack> pair = pool(2, /*sharedArtist=*/true, QStringLiteral("pair"));
        const QStringList historyBeforePair = historyPaths(*m_runtime);
        m_core->player()->setPlaybackStartPlanner({});
        startSession(pair);
        const std::string firstPrepared = m_core->player()->m_preparedNext.injected.path;
        QVERIFY(!firstPrepared.empty());
        const std::string fallbackPath = pair.at(0).track.path == firstPrepared
            ? pair.at(1).track.path : pair.at(0).track.path;
        const QString fallbackPathQ = QString::fromStdString(fallbackPath);
        m_core->player()->setPlaybackStartPlanner([firstPrepared](const Track &track) {
            PlayerCore::PlaybackStartPlan plan;
            if (track.path == firstPrepared) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
                plan.reason = "skipped for fallback test";
            }
            return plan;
        });

        emit m_playback->finished();

        QCOMPARE(pathsOf(m_core->player()->queue(), 1), QStringList{fallbackPathQ});
        QCOMPARE(m_core->player()->currentTrack().path, fallbackPath);
        QCOMPARE(historyPaths(*m_runtime), historyBeforePair + QStringList{fallbackPathQ});
        QStringList expectedFallback{QString::fromStdString(m_seed.path), fallbackPathQ};
        expectedFallback.sort();
        QCOMPARE(usedPaths(*m_core), expectedFallback);
        QCOMPARE(m_core->m_radioPickPaths, toStdSet({fallbackPathQ}));
    }

    // Caller-visible claim: a JIT pick deferred for DSD takeover is not
    // committed while waiting, on decline, or on supersession; accepting it
    // commits cleanly once and switches to native DSD.
    void deferredDsdTakeoverCommitsOnlyWhenAccepted()
    {
        auto makeDsdPair = [this](const QString &prefix) {
            const std::string prefixStd = prefix.toStdString();
            QVector<LibraryTrack> pair;
            LibraryTrack dsd;
            dsd.track = libraryTrack(prefix + QStringLiteral("-dsd"), QStringLiteral("DSD Artist"),
                                     QStringLiteral("dsf"), QStringLiteral("dsf"));
            dsd.candidate.path = dsd.track.path;
            dsd.candidate.songKey = "song:" + prefixStd + "-dsd";
            dsd.candidate.artistFolded = FoldKey::fold(dsd.track.artistName);
            dsd.candidate.albumKey = "album:" + prefixStd + "-dsd";
            dsd.candidate.genresFolded = {"rock"};
            dsd.candidate.effectiveRating0To100 = 100;
            dsd.candidate.hasUserRating = true;
            pair.push_back(dsd);

            LibraryTrack pcm;
            pcm.track = libraryTrack(prefix + QStringLiteral("-pcm"), QStringLiteral("DSD Artist"));
            pcm.candidate.path = pcm.track.path;
            pcm.candidate.songKey = "song:" + prefixStd + "-pcm";
            pcm.candidate.artistFolded = FoldKey::fold(pcm.track.artistName);
            pcm.candidate.albumKey = "album:" + prefixStd + "-pcm";
            pcm.candidate.genresFolded = {"rock"};
            pcm.candidate.effectiveRating0To100 = 0;
            pcm.candidate.hasUserRating = true;
            pair.push_back(pcm);
            return pair;
        };

        auto installDsdPlanner = [this](const std::string &dsdPath) {
            m_core->player()->setPlaybackStartPlanner([dsdPath](const Track &track) {
                PlayerCore::PlaybackStartPlan plan;
                if (track.path == dsdPath) {
                    plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                    plan.device = "hw:0,0";
                }
                return plan;
            });
        };

        // 1. Declined takeover: nothing committed for the DSD pick; same-artist
        // PCM fallback plays and commits once.
        const QVector<LibraryTrack> declinePair = makeDsdPair(QStringLiteral("decline"));
        startSession(declinePair, /*exploration=*/0);
        QCOMPARE(m_core->player()->m_preparedNext.injected.path, declinePair.at(0).track.path);
        installDsdPlanner(declinePair.at(0).track.path);

        emit m_playback->finished();
        QVERIFY(m_core->player()->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(m_core->player()->pendingDsdTakeoverRequest()->track.path, declinePair.at(0).track.path);
        QCOMPARE(pathsOf(m_core->player()->queue()), QStringList{QString::fromStdString(m_seed.path)});
        QVERIFY(historyPaths(*m_runtime).isEmpty());
        QCOMPARE(usedPaths(*m_core), QStringList{QString::fromStdString(m_seed.path)});
        QVERIFY(m_core->m_radioPickPaths.empty());

        m_core->player()->resolveDsdTakeover(false);

        const QString declinePcmQ = QString::fromStdString(declinePair.at(1).track.path);
        QCOMPARE(m_core->player()->currentTrack().path, declinePair.at(1).track.path);
        QCOMPARE(pathsOf(m_core->player()->queue(), 1), QStringList{declinePcmQ});
        QCOMPARE(historyPaths(*m_runtime), QStringList{declinePcmQ});
        QStringList expectedDecline{QString::fromStdString(m_seed.path), declinePcmQ};
        expectedDecline.sort();
        QCOMPARE(usedPaths(*m_core), expectedDecline);
        QCOMPARE(m_core->m_radioPickPaths, toStdSet({declinePcmQ}));

        // 2. Accepted takeover control: commits once and plays in NativeDsd mode.
        m_core->player()->setPlaybackStartPlanner({});
        const QVector<LibraryTrack> acceptPair = makeDsdPair(QStringLiteral("accept"));
        startSession(acceptPair, /*exploration=*/0);
        QCOMPARE(m_core->player()->m_preparedNext.injected.path, acceptPair.at(0).track.path);
        installDsdPlanner(acceptPair.at(0).track.path);
        const int historyBeforeAccept = historyPaths(*m_runtime).size();

        emit m_playback->finished();
        QVERIFY(m_core->player()->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(historyPaths(*m_runtime).size(), historyBeforeAccept);
        QCOMPARE(usedPaths(*m_core), QStringList{QString::fromStdString(m_seed.path)});
        QVERIFY(m_core->m_radioPickPaths.empty());

        m_core->player()->resolveDsdTakeover(true);

        const QString acceptDsdQ = QString::fromStdString(acceptPair.at(0).track.path);
        QCOMPARE(m_core->player()->currentTrack().path, acceptPair.at(0).track.path);
        QCOMPARE(m_playback->outputMode, PlaybackBackend::OutputMode::NativeDsd);
        QCOMPARE(m_playback->outputDevice, QStringLiteral("hw:0,0"));
        QCOMPARE(pathsOf(m_core->player()->queue(), 1), QStringList{acceptDsdQ});
        const QStringList historyAfterAccept = historyPaths(*m_runtime);
        QCOMPARE(historyAfterAccept.size(), historyBeforeAccept + 1);
        QCOMPARE(historyAfterAccept.last(), acceptDsdQ);
        QStringList expectedAccept{QString::fromStdString(m_seed.path), acceptDsdQ};
        expectedAccept.sort();
        QCOMPARE(usedPaths(*m_core), expectedAccept);
        QCOMPARE(m_core->m_radioPickPaths, toStdSet({acceptDsdQ}));

        // 3. Superseded while deferred: stop() cancels pending takeover and late
        // resolveDsdTakeover(true) is a no-op with zero commit.
        m_core->player()->setPlaybackStartPlanner({});
        const QVector<LibraryTrack> supersedePair = makeDsdPair(QStringLiteral("supersede"));
        startSession(supersedePair, /*exploration=*/0);
        QCOMPARE(m_core->player()->m_preparedNext.injected.path, supersedePair.at(0).track.path);
        installDsdPlanner(supersedePair.at(0).track.path);
        const int historyBeforeSupersede = historyPaths(*m_runtime).size();

        emit m_playback->finished();
        QVERIFY(m_core->player()->pendingDsdTakeoverRequest().has_value());
        m_core->player()->stop();
        QVERIFY(!m_core->player()->pendingDsdTakeoverRequest().has_value());
        m_core->player()->resolveDsdTakeover(true);

        QCOMPARE(pathsOf(m_core->player()->queue()), QStringList{QString::fromStdString(m_seed.path)});
        QCOMPARE(historyPaths(*m_runtime).size(), historyBeforeSupersede);
        QCOMPARE(usedPaths(*m_core), QStringList{QString::fromStdString(m_seed.path)});
        QVERIFY(m_core->m_radioPickPaths.empty());
    }

    // Caller-visible claim: in a permanent single-anchor JIT session, an
    // unresolvable candidate neither consumes repeat/song-key/artist/album
    // constraints nor persists a mutated clone when all candidates fail.
    void unresolvedPinnedJitCandidateLeavesConstraintsUntouched()
    {
        m_seed = libraryTrack(QStringLiteral("pinned-seed"), QStringLiteral("Seed artist"));
        TrackScorer::Candidate seedCandidate;
        seedCandidate.path = m_seed.path;
        seedCandidate.songKey = "song:pinned-seed";
        seedCandidate.artistFolded = FoldKey::fold(m_seed.artistName);
        seedCandidate.albumKey = "album:pinned-seed";
        seedCandidate.genresFolded = {"rock"};

        LibraryTrack missing;
        missing.track = libraryTrack(QStringLiteral("pinned-missing"), QStringLiteral("Shared Pinned Artist"));
        missing.candidate.path = missing.track.path;
        missing.candidate.songKey = "song:pinned-missing";
        missing.candidate.artistFolded = FoldKey::fold(missing.track.artistName);
        missing.candidate.albumKey = "album:shared-pinned";
        missing.candidate.genresFolded = {"rock"};
        missing.candidate.effectiveRating0To100 = 100;
        missing.candidate.hasUserRating = true;

        LibraryTrack playable;
        playable.track = libraryTrack(QStringLiteral("pinned-playable"), QStringLiteral("Shared Pinned Artist"));
        playable.candidate.path = playable.track.path;
        playable.candidate.songKey = "song:pinned-playable";
        playable.candidate.artistFolded = FoldKey::fold(playable.track.artistName);
        playable.candidate.albumKey = "album:shared-pinned";
        playable.candidate.genresFolded = {"rock"};
        playable.candidate.effectiveRating0To100 = 40;
        playable.candidate.hasUserRating = true;

        // First mark the highest-rated candidate unresolvable by removing it from the DB.
        QCOMPARE(m_core->database()->markTracksMissing({missing.track.path}), 1);
        QCOMPARE(m_core->database()->removeMissingTracks(), 1);

        std::vector<TrackScorer::Candidate> candidates{missing.candidate, playable.candidate};
        m_core->m_radioPickPaths.clear();
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        auto pinnedSession = std::make_unique<RadioSession>(
            candidates, std::unordered_map<std::string, TrackScorer::Affinity>{},
            std::unordered_map<std::string, double>{},
            seedCandidate, /*exploration0To100=*/0, kNowSecs, &m_rng);
        // Pre-populate album count to 1 so consuming an album slot on the missing
        // candidate would hit kAlbumCap (2) and block the same-album fallback.
        muzaiten::native::Json preState = pinnedSession->constraintState();
        preState["albumGroupCounts"] = muzaiten::native::Json{{"album:shared-pinned", 1}};
        pinnedSession->restoreConstraintState(preState);
        m_core->m_radioSession = std::move(pinnedSession);
        m_core->m_radioSessionKind = "seeded";
        m_core->m_radioSessionSeedPath = m_seed.path;
        m_core->m_radioSessionSeedPaths = {m_seed.path};
        m_core->m_radioSessionAnchorMode = "pinned";
        m_core->setRadioBatchSize(1);
        m_core->player()->setRadioActive(true);
        m_core->installRadioProvider(/*markPicksAsRadio=*/true);
        m_core->player()->playAt(0);

        // Next falls through to the same-artist, same-album playable candidate.
        emit m_playback->finished();
        const QString playablePathQ = QString::fromStdString(playable.track.path);
        const QString missingPathQ = QString::fromStdString(missing.track.path);
        QCOMPARE(pathsOf(m_core->player()->queue(), 1), QStringList{playablePathQ});
        QCOMPARE(m_core->player()->currentTrack().path, playable.track.path);

        const muzaiten::native::Json stateAfter = m_core->m_radioSession->constraintState();
        QVERIFY(!usedPaths(*m_core).contains(missingPathQ));
        QVERIFY(usedPaths(*m_core).contains(playablePathQ));
        const auto usedKeys = muzaiten::native::getStringList(stateAfter, "usedSongKeys");
        QVERIFY(std::ranges::find(usedKeys, missing.candidate.songKey) == usedKeys.end());
        QVERIFY(std::ranges::find(usedKeys, playable.candidate.songKey) != usedKeys.end());
        QCOMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(stateAfter, "albumGroupCounts"),
                     "album:shared-pinned"), 2);
        QVERIFY(m_core->m_radioSession->reasonFor(missing.track.path).empty());

        // When every candidate fails to resolve, proposeRadioPicks must not
        // mutate or persist constraint state, so once a track returns it can still play.
        LibraryTrack sole;
        sole.track = libraryTrack(QStringLiteral("pinned-sole"), QStringLiteral("Sole Pinned Artist"));
        sole.candidate.path = sole.track.path;
        sole.candidate.songKey = "song:pinned-sole";
        sole.candidate.artistFolded = FoldKey::fold(sole.track.artistName);
        sole.candidate.albumKey = "album:pinned-sole";
        sole.candidate.genresFolded = {"rock"};
        QCOMPARE(m_core->database()->markTracksMissing({sole.track.path}), 1);
        QCOMPARE(m_core->database()->removeMissingTracks(), 1);

        m_core->m_radioPickPaths.clear();
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        m_core->m_radioSession = std::make_unique<RadioSession>(
            std::vector<TrackScorer::Candidate>{sole.candidate},
            std::unordered_map<std::string, TrackScorer::Affinity>{},
            std::unordered_map<std::string, double>{},
            seedCandidate, /*exploration0To100=*/0, kNowSecs, &m_rng);
        m_core->installRadioProvider(/*markPicksAsRadio=*/true);
        m_core->player()->playAt(0);

        const muzaiten::native::Json beforeEmpty = m_core->m_radioSession->constraintState();
        emit m_playback->finished();
        QCOMPARE(pathsOf(m_core->player()->queue()), QStringList{QString::fromStdString(m_seed.path)});
        QCOMPARE(m_core->m_radioSession->constraintState(), beforeEmpty);
        QVERIFY(m_core->m_radioSession->reasonFor(sole.track.path).empty());

        // Restore sole track to DB: because constraints were untouched, it now plays.
        QVERIFY(m_core->database()->upsertTrack(sole.track));
        m_core->player()->playAt(0);
        emit m_playback->finished();
        QCOMPARE(pathsOf(m_core->player()->queue(), 1), QStringList{QString::fromStdString(sole.track.path)});
    }

private:
    // Counts the provider's proposals from here on.
    void countProposals(int *proposals)
    {
        PlayerCore *player = m_core->player();
        player->m_radioTracks = [inner = player->m_radioTracks, proposals](int count, const std::unordered_set<std::string> &exclude) {
            ++*proposals;
            return inner(count, exclude);
        };
    }

    Track libraryTrack(const QString &name, const QString &artist,
                       const QString &extension = QStringLiteral("flac"),
                       const QString &codec = QStringLiteral("flac"))
    {
        const QString pathQ = m_root->filePath(QStringLiteral("music/%1.%2").arg(name, extension));
        Track track;
        track.path = pathQ.toStdString();
        track.parentDir = m_root->filePath(QStringLiteral("music")).toStdString();
        track.filename = QFileInfo(pathQ).fileName().toStdString();
        track.title = name.toStdString();
        track.artistName = track.albumArtistName = artist.toStdString();
        track.albumTitle = QStringLiteral("Album %1").arg(name).toStdString();
        track.durationMs = 180000;
        track.codec = codec.toStdString();
        QFile file(pathQ);
        if (!file.open(QIODevice::WriteOnly) || file.write("fake playback fixture\n") <= 0) {
            qFatal("cannot write fixture %s", track.path.c_str());
        }
        if (!m_core->database()->upsertTrack(track)) {
            qFatal("cannot store fixture %s", m_core->database()->lastError().c_str());
        }
        return m_core->database()->trackForPath(track.path);
    }

    QVector<LibraryTrack> pool(int count, bool sharedArtist = false, const QString &prefix = QStringLiteral("pick"))
    {
        QVector<LibraryTrack> library;
        for (int index = 0; index < count; ++index) {
            const QString name = QStringLiteral("%1-%2").arg(prefix).arg(index, 2, 10, QLatin1Char('0'));
            const QString artist = sharedArtist ? QStringLiteral("Shared artist") : QStringLiteral("Artist %1").arg(name);
            const std::string nameStd = name.toStdString();
            LibraryTrack entry;
            entry.track = libraryTrack(name, artist);
            entry.candidate.path = entry.track.path;
            entry.candidate.songKey = "song:" + nameStd;
            entry.candidate.artistFolded = FoldKey::fold(artist.toStdString());
            entry.candidate.albumKey = "album:" + nameStd;
            entry.candidate.genresFolded = {"rock"};
            library.push_back(entry);
        }
        return library;
    }

    static RadioSession session(const QVector<LibraryTrack> &library, std::mt19937_64 *rng,
                                int exploration = 30)
    {
        std::vector<TrackScorer::Candidate> candidates;
        for (const LibraryTrack &entry : library) {
            candidates.push_back(entry.candidate);
        }
        return RadioSession(candidates, {}, {}, std::vector<TrackScorer::Candidate>{},
                            RadioSession::ContextMode::MovingContext, exploration, kNowSecs, rng);
    }

    // A drifting just-in-time session whose seed is current at the queue end.
    void startSession(const QVector<LibraryTrack> &library, int exploration = 30)
    {
        m_seed = libraryTrack(QStringLiteral("seed"), QStringLiteral("Seed artist"));
        m_core->m_radioPickPaths.clear();
        m_core->player()->resetQueue({m_seed}, 0);
        m_rng.seed(kSessionSeed);
        m_core->m_radioSession = std::make_unique<RadioSession>(session(library, &m_rng, exploration));
        m_core->m_radioSessionKind = "seeded";
        m_core->m_radioSessionSeedPath = m_seed.path;
        m_core->m_radioSessionSeedPaths = {m_seed.path};
        m_core->m_radioSessionAnchorMode = "drift";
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
    std::mt19937_64 m_rng;
    Track m_seed;
};

QTEST_MAIN(RadioJitTest)
#include "test_radio_jit.moc"
