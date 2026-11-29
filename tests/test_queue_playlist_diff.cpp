#include "core/QueuePlaylistDiff.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"
#include "ui/QueuePlaylistDiffDialog.h"

#include <QCheckBox>
#include <QListWidget>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

namespace {

class StubPlaybackBackend final : public PlaybackBackend {
public:
    explicit StubPlaybackBackend(QObject *parent = nullptr) : PlaybackBackend(parent) {}
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    qint64 position() const override { return 0; }
    qint64 duration() const override { return 0; }
    void setProfile(const PlaybackProfile &) override {}
    void prepareNext(const QUrl &) override {}
    void play(const QUrl &) override {}
    void loadPaused(const QUrl &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(qint64) override {}
    void setVolume(double) override {}
};

Track makeTrack(const QString &name, const QString &occId = {})
{
    Track t;
    t.path = QStringLiteral("/music/%1.flac").arg(name);
    t.title = name;
    t.artistName = QStringLiteral("Artist");
    t.queueOccurrenceId = occId;
    return t;
}

QString titlesOf(const QVector<Track> &tracks)
{
    QStringList out;
    for (const Track &t : tracks) out << t.title;
    return out.join(QString());
}

} // namespace

class QueuePlaylistDiffTest final : public QObject {
    Q_OBJECT

private slots:
    void identicalListsProduceEmptyDiff()
    {
        const QVector<Track> list{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        const auto diff = computeQueuePlaylistDiff(list, list);
        QVERIFY(diff.isEmpty());
        QVERIFY(!diff.hasSubstantiveChanges());
        QCOMPARE(diff.compactSummary(), QString());
    }

    void minimalLisMoveDetectionAndApplyRevertRoundTrip()
    {
        const QVector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("C"), makeTrack("D")};
        const QVector<Track> live{makeTrack("D"), makeTrack("A"), makeTrack("X"), makeTrack("C")};

        const auto diff = computeQueuePlaylistDiff(base, live);
        QCOMPARE(diff.removedCount, 1); // B
        QCOMPARE(diff.movedCount, 1);   // D
        QCOMPARE(diff.addedCount, 1);   // X
        QCOMPARE(diff.compactSummary(), QStringLiteral("+1 -1 ↕1"));

        QSet<int> allIds;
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
        const QVector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("A")};
        const QVector<Track> live{makeTrack("A"), makeTrack("B"), makeTrack("A"), makeTrack("A")};

        const auto diff = computeQueuePlaylistDiff(base, live);
        QCOMPARE(diff.addedCount, 1);
        QCOMPARE(diff.removedCount, 0);
        QCOMPARE(diff.movedCount, 0);

        QSet<int> all{diff.hunks.first().id};
        QCOMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, all)), QStringLiteral("ABAA"));
    }

    void ephemeralPlayNextAndRadioDetoursAreExcludedByDefaultAndPromotable()
    {
        const QVector<Track> base{makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")};
        const QVector<Track> live{
            makeTrack("A", "o1"),
            makeTrack("P", "playnext-1"),
            makeTrack("B", "o2"),
            makeTrack("C", "o3"),
            makeTrack("R", "radio-1"),
        };
        const QSet<QString> ephemeral{QStringLiteral("radio-1")};

        const auto defaultDiff = computeQueuePlaylistDiff(base, live, ephemeral, /*playNextBegin=*/1, /*playNextEnd=*/2, /*includeEphemeral=*/false);
        QVERIFY(!defaultDiff.hasSubstantiveChanges());
        QVERIFY(defaultDiff.hunks.isEmpty());
        QCOMPARE(defaultDiff.ephemeralCount, 2);

        const auto expandedDiff = computeQueuePlaylistDiff(base, live, ephemeral, /*playNextBegin=*/1, /*playNextEnd=*/2, /*includeEphemeral=*/true);
        QCOMPARE(expandedDiff.hunks.size(), 2);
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
        Database db(QStringLiteral("diff-lib-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("library.sqlite"))));
        PlaylistDatabase playlists(QStringLiteral("diff-pl-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(playlists.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        SettingsStore state(dir.filePath(QStringLiteral("state.sqlite")));
        QVERIFY(state.isOpen());

        const qint64 playlistId = playlists.createPlaylist(QStringLiteral("Road Trip"));
        QVERIFY(playlistId > 0);
        const QVector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        for (const Track &t : base) {
            PlaylistItem item;
            item.trackPath = t.path;
            item.titleSnapshot = t.title;
            item.status = PlaylistItemStatus::Matched;
            QVERIFY(playlists.addItem(playlistId, item) > 0);
        }

        PlayerCore player(new StubPlaybackBackend());
        QueueSession session(player, db, playlists, state, nullptr, /*legacyPlaylists=*/true);
        QCOMPARE(session.playlistSyncMode(), PlaylistSyncMode::Staged);

        player.resetQueue(base, 0);
        session.setQueueIdentity(QStringLiteral("queue:pl-1"), QStringLiteral("playlist"),
                                 playlistId, QStringLiteral("Road Trip"));
        session.setBasePlaylistTracks(base);

        // Staged mode: appending D and moving C to top does NOT mutate the backing playlist yet!
        player.appendTracks({makeTrack("D")});
        player.moveRows({2}, 0);
        QCOMPARE(playlists.items(playlistId).size(), 3);

        // Radio injection stays excluded from substantive diff.
        player.injectTracks({makeTrack("RadioPick")});
        const auto stagedDiff = session.currentPlaylistDiff(/*includeEphemeral=*/false);
        QCOMPARE(stagedDiff.addedCount, 1);
        QCOMPARE(stagedDiff.movedCount, 1);
        QCOMPARE(stagedDiff.ephemeralCount, 1);

        // Apply all substantive changes to the backing playlist.
        QSet<int> allSubstantive;
        for (const auto &h : stagedDiff.hunks) allSubstantive.insert(h.id);
        const QVector<Track> applied = applySelectedDiffHunks(
            session.basePlaylistTracks(), player.queue(), stagedDiff, allSubstantive);
        QVERIFY(session.applyTracksToBackingPlaylist(applied, QStringLiteral("Before apply")));
        QCOMPARE(session.playlistRevisions().size(), 1);

        QStringList storedTitles;
        for (const PlaylistItem &item : playlists.items(playlistId)) storedTitles << item.titleSnapshot;
        QCOMPARE(storedTitles.join(QString()), QStringLiteral("CABD"));

        // Fork current live queue (including radio pick) as a brand new playlist.
        QVERIFY(session.forkQueueAsNewPlaylist(QStringLiteral("Road Trip (fork)"), player.queue()));
        QCOMPARE(playlists.playlists().size(), 2);

        // Restore earlier revision rolls backing playlist back to ABC!
        QVERIFY(session.applyTracksToBackingPlaylist(session.playlistRevisions().first().tracks, QStringLiteral("Restore")));
        storedTitles.clear();
        for (const PlaylistItem &item : playlists.items(playlistId)) storedTitles << item.titleSnapshot;
        QCOMPARE(storedTitles.join(QString()), QStringLiteral("ABC"));
    }

    void diffDialogTogglesDetoursAndCherryPicks()
    {
        QueuePlaylistDiffDialog::Inputs inputs;
        inputs.playlistName = QStringLiteral("Favorites");
        inputs.baseTracks = {makeTrack("A", "o1"), makeTrack("B", "o2"), makeTrack("C", "o3")};
        inputs.liveTracks = {makeTrack("A", "o1"), makeTrack("X", "add-1"), makeTrack("C", "o3"), makeTrack("R", "rad-1")};
        inputs.ephemeralOccurrenceIds = {QStringLiteral("rad-1")};

        QueuePlaylistDiffDialog dialog(inputs);
        auto *list = dialog.findChild<QListWidget *>();
        QVERIFY(list != nullptr);
        QCOMPARE(list->count(), 2); // Removed B, Added X (R excluded by default)
        QCOMPARE(dialog.selectedHunkIds().size(), 2);

        // Toggle include ephemeral detours -> now 3 items, detour starts unchecked.
        QCheckBox *ephemeralCheck = nullptr;
        for (auto *cb : dialog.findChildren<QCheckBox *>()) {
            if (cb->text().contains(QStringLiteral("detour"))) {
                ephemeralCheck = cb;
                break;
            }
        }
        QVERIFY(ephemeralCheck != nullptr);
        ephemeralCheck->setChecked(true);
        QCOMPARE(list->count(), 3);
        QCOMPARE(dialog.selectedHunkIds().size(), 2);
    }
};

QTEST_MAIN(QueuePlaylistDiffTest)
#include "test_queue_playlist_diff.moc"
