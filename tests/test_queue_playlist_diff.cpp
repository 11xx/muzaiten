#include "core/QueuePlaylistDiff.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"

#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

namespace {

class StubPlaybackBackend final : public PlaybackBackend {
public:
    StubPlaybackBackend() = default;
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 0; }
    void setProfile(const PlaybackProfile &) override {}
    void prepareNext(const std::string &) override {}
    void play(const std::string &) override {}
    void loadPaused(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
};

Track makeTrack(const QString &name, const QString &occId = {})
{
    Track t;
    t.path = ("/music/" + name + ".flac").toStdString();
    t.title = name.toStdString();
    t.artistName = "Artist";
    t.queueOccurrenceId = occId.toStdString();
    return t;
}

QString titlesOf(const std::vector<Track> &tracks)
{
    QStringList out;
    for (const Track &t : tracks) out << QString::fromStdString(t.title);
    return out.join(QString());
}

} // namespace

class QueuePlaylistDiffTest final : public QObject {
    Q_OBJECT

private slots:
    void identicalListsProduceEmptyDiff()
    {
        const std::vector<Track> list{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        const auto diff = computeQueuePlaylistDiff(list, list);
        QVERIFY(diff.isEmpty());
        QVERIFY(!diff.hasSubstantiveChanges());
        QCOMPARE(diff.compactSummary(), std::string());
    }

    void minimalLisMoveDetectionAndApplyRevertRoundTrip()
    {
        const std::vector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("C"), makeTrack("D")};
        const std::vector<Track> live{makeTrack("D"), makeTrack("A"), makeTrack("X"), makeTrack("C")};

        const auto diff = computeQueuePlaylistDiff(base, live);
        QCOMPARE(diff.removedCount, 1); // B
        QCOMPARE(diff.movedCount, 1);   // D
        QCOMPARE(diff.addedCount, 1);   // X
        QCOMPARE(QString::fromStdString(diff.compactSummary()), QStringLiteral("+1 -1 ↕1"));

        std::unordered_set<int> allIds;
        int removedId = -1, movedId = -1, addedId = -1;
        for (const auto &h : diff.hunks) {
            allIds.insert(h.id);
            if (h.kind == QueuePlaylistDiffHunk::Kind::Removed) removedId = h.id;
            if (h.kind == QueuePlaylistDiffHunk::Kind::Moved) movedId = h.id;
            if (h.kind == QueuePlaylistDiffHunk::Kind::Added) addedId = h.id;
        }
        QVERIFY(removedId > 0 && movedId > 0 && addedId > 0);

        // Apply all -> exact live order.
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, allIds)), QStringLiteral("DAXC"));
        // Apply none -> exact base order.
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {})), QStringLiteral("ABCD"));
        // Cherry-pick single hunks independently.
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {addedId})), QStringLiteral("ABXCD"));
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {movedId})), QStringLiteral("DABC"));
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {removedId})), QStringLiteral("ACD"));

        // Revert all -> exact base order.
        QCOMPARE(titlesOf(revertSelectedDiffHunks(base, live, diff, allIds)), QStringLiteral("ABCD"));
        // Revert only Added X -> drops X from live.
        QCOMPARE(titlesOf(revertSelectedDiffHunks(base, live, diff, {addedId})), QStringLiteral("DAC"));
        // Revert only Removed B -> puts B back before C.
        QCOMPARE(titlesOf(revertSelectedDiffHunks(base, live, diff, {removedId})), QStringLiteral("DAXBC"));
    }

    void duplicateTrackOccurrencesAreTrackedIndividually()
    {
        const std::vector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("A")};
        const std::vector<Track> live{makeTrack("A"), makeTrack("B"), makeTrack("A"), makeTrack("A")};

        const auto diff = computeQueuePlaylistDiff(base, live);
        QCOMPARE(diff.addedCount, 1);
        QCOMPARE(diff.removedCount, 0);
        QCOMPARE(diff.movedCount, 0);

        std::unordered_set<int> all{diff.hunks.front().id};
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, all)), QStringLiteral("ABAA"));
    }

    void ephemeralPlayNextAndRadioDetoursAreExcludedByDefaultAndPromotable()
    {
        const std::vector<Track> base{makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")};
        const std::vector<Track> live{
            makeTrack("A", "o1"),
            makeTrack("P", "playnext-1"),
            makeTrack("B", "o2"),
            makeTrack("C", "o3"),
            makeTrack("R", "radio-1"),
        };
        const std::unordered_set<std::string> ephemeral{"radio-1"};

        const auto defaultDiff = computeQueuePlaylistDiff(base, live, ephemeral, /*playNextBegin=*/1, /*playNextEnd=*/2, /*includeEphemeral=*/false);
        QVERIFY(!defaultDiff.hasSubstantiveChanges());
        QVERIFY(defaultDiff.hunks.empty());
        QCOMPARE(defaultDiff.ephemeralCount, 2);

        const auto expandedDiff = computeQueuePlaylistDiff(base, live, ephemeral, /*playNextBegin=*/1, /*playNextEnd=*/2, /*includeEphemeral=*/true);
        QCOMPARE(expandedDiff.hunks.size(), std::size_t{2});
        QVERIFY(expandedDiff.hunks.at(0).ephemeralDetour);
        QVERIFY(expandedDiff.hunks.at(1).ephemeralDetour);

        // User explicitly promotes the radio track "R" into the playlist while leaving Play Next detour out.
        const int radioHunkId = expandedDiff.hunks.at(1).id;
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, expandedDiff, {radioHunkId})), QStringLiteral("ABCR"));
    }

    void queueSessionDefaultsToStagedAndAppliesRevisionsAndForks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Database db(("diff-lib-" + QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()));
        PlaylistDatabase playlists(("diff-pl-" + QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString());
        QVERIFY(playlists.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
        SettingsStore state(dir.filePath(QStringLiteral("state.sqlite")).toStdString());
        QVERIFY(state.isOpen());

        const qint64 playlistId = playlists.createPlaylist("Road Trip");
        QVERIFY(playlistId > 0);
        const std::vector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        for (const Track &t : base) {
            PlaylistItem item;
            item.trackPath = t.path;
            item.titleSnapshot = t.title;
            item.status = PlaylistItemStatus::Matched;
            QVERIFY(playlists.addItem(playlistId, item) > 0);
        }

        PlayerCore player(new StubPlaybackBackend());
        QueueSession session(player, db, playlists, state, /*legacyPlaylists=*/true);
        QCOMPARE(session.playlistSyncMode(), PlaylistSyncMode::Staged);

        player.resetQueue(base, 0);
        session.setQueueIdentity(QStringLiteral("queue:pl-1"), QStringLiteral("playlist"),
                                 playlistId, QStringLiteral("Road Trip"));
        session.setBasePlaylistTracks(QVector<Track>(base.begin(), base.end()));

        // Staged mode: appending D and moving C to top does NOT mutate the backing playlist yet!
        player.appendTracks({makeTrack("D")});
        player.moveRows({2}, 0);
        QCOMPARE(playlists.items(playlistId).size(), std::size_t{3});

        // Radio injection stays excluded from substantive diff.
        player.injectTracks({makeTrack("RadioPick")});
        const auto stagedDiff = session.currentPlaylistDiff(/*includeEphemeral=*/false);
        QCOMPARE(stagedDiff.addedCount, 1);
        QCOMPARE(stagedDiff.movedCount, 1);
        QCOMPARE(stagedDiff.ephemeralCount, 1);

        // Apply all substantive changes to the backing playlist.
        std::unordered_set<int> allSubstantive;
        for (const auto &h : stagedDiff.hunks) allSubstantive.insert(h.id);
        const auto baseVec = session.basePlaylistTracks();
        const std::vector<Track> baseStd(baseVec.begin(), baseVec.end());
        const std::vector<Track> appliedStd = applySelectedDiffHunks(
            baseStd, player.queue(), stagedDiff, allSubstantive);
        const QVector<Track> applied(appliedStd.begin(), appliedStd.end());
        QVERIFY(session.applyTracksToBackingPlaylist(applied, QStringLiteral("Before apply")));
        QCOMPARE(session.playlistRevisions().size(), 1);

        QStringList storedTitles;
        for (const PlaylistItem &item : playlists.items(playlistId)) storedTitles << QString::fromStdString(item.titleSnapshot);
        QCOMPARE(storedTitles.join(QString()), QStringLiteral("CABD"));

        // Fork current live queue (including radio pick) as a brand new playlist.
        const QVector<Track> liveQueueQt(player.queue().begin(), player.queue().end());
        QVERIFY(session.forkQueueAsNewPlaylist(QStringLiteral("Road Trip (fork)"), liveQueueQt));
        QCOMPARE(playlists.playlists().size(), std::size_t{2});

        // Restore earlier revision rolls backing playlist back to ABC!
        QVERIFY(session.applyTracksToBackingPlaylist(session.playlistRevisions().first().tracks, QStringLiteral("Restore")));
        storedTitles.clear();
        for (const PlaylistItem &item : playlists.items(playlistId)) storedTitles << QString::fromStdString(item.titleSnapshot);
        QCOMPARE(storedTitles.join(QString()), QStringLiteral("ABC"));
    }
};

QTEST_MAIN(QueuePlaylistDiffTest)
#include "test_queue_playlist_diff.moc"
