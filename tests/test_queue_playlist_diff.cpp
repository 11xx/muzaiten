#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "core/QueuePlaylistDiff.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"

#include <sqlite3.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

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

Track makeTrack(const std::string &name, const std::string &occId = {})
{
    Track t;
    t.path = "/music/" + name + ".flac";
    t.title = name;
    t.artistName = "Artist";
    t.queueOccurrenceId = occId;
    return t;
}

std::string titlesOf(const std::vector<Track> &tracks)
{
    std::string out;
    for (const Track &t : tracks) {
        out += t.title;
    }
    return out;
}

bool failNextItemRead = false;

// Refuses to prepare one read of the playlist items, and nothing after it.
int refuseItemRead(void *, int action, const char *table, const char *column, const char *, const char *)
{
    if (!failNextItemRead || action != SQLITE_READ || std::string_view(table) != "playlist_items"
        || std::string_view(column) != "source_text") return SQLITE_OK;
    failNextItemRead = false;
    return SQLITE_DENY;
}

int watchReads(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_set_authorizer(db, refuseItemRead, nullptr);
}

} // namespace

class QueuePlaylistDiffTest final {
public:
    NT_SUITE(QueuePlaylistDiffTest)
        NT_CASE(identicalListsProduceEmptyDiff)
        NT_CASE(minimalLisMoveDetectionAndApplyRevertRoundTrip)
        NT_CASE(duplicateTrackOccurrencesAreTrackedIndividually)
        NT_CASE(ephemeralPlayNextAndRadioDetoursAreExcludedByDefaultAndPromotable)
        NT_CASE(queueSessionDefaultsToStagedAndAppliesRevisionsAndForks)
        NT_CASE(aFailedReadOfThePlaylistSavesNothing)
        NT_CASE(entriesThatNeverWereInTheQueueStay)
    NT_END_SUITE()

    void identicalListsProduceEmptyDiff()
    {
        const std::vector<Track> list{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        const auto diff = computeQueuePlaylistDiff(list, list);
        NT_VERIFY(diff.isEmpty());
        NT_VERIFY(!diff.hasSubstantiveChanges());
        NT_COMPARE(diff.compactSummary(), std::string());
    }

    void minimalLisMoveDetectionAndApplyRevertRoundTrip()
    {
        const std::vector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("C"), makeTrack("D")};
        const std::vector<Track> live{makeTrack("D"), makeTrack("A"), makeTrack("X"), makeTrack("C")};

        const auto diff = computeQueuePlaylistDiff(base, live);
        NT_COMPARE(diff.removedCount, 1); // B
        NT_COMPARE(diff.movedCount, 1);   // D
        NT_COMPARE(diff.addedCount, 1);   // X
        NT_COMPARE(diff.compactSummary(), std::string("+1 -1 ↕1"));

        std::unordered_set<int> allIds;
        int removedId = -1;
        int movedId = -1;
        int addedId = -1;
        for (const auto &h : diff.hunks) {
            allIds.insert(h.id);
            if (h.kind == QueuePlaylistDiffHunk::Kind::Removed) removedId = h.id;
            if (h.kind == QueuePlaylistDiffHunk::Kind::Moved) movedId = h.id;
            if (h.kind == QueuePlaylistDiffHunk::Kind::Added) addedId = h.id;
        }
        NT_VERIFY(removedId > 0 && movedId > 0 && addedId > 0);

        // Apply all -> exact live order.
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, allIds)), std::string("DAXC"));
        // Apply none -> exact base order.
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {})), std::string("ABCD"));
        // Cherry-pick single hunks independently.
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {addedId})), std::string("ABXCD"));
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {movedId})), std::string("DABC"));
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, {removedId})), std::string("ACD"));

        // Revert all -> exact base order.
        NT_COMPARE(titlesOf(revertSelectedDiffHunks(base, live, diff, allIds)), std::string("ABCD"));
        // Revert only Added X -> drops X from live.
        NT_COMPARE(titlesOf(revertSelectedDiffHunks(base, live, diff, {addedId})), std::string("DAC"));
        // Revert only Removed B -> puts B back before C.
        NT_COMPARE(titlesOf(revertSelectedDiffHunks(base, live, diff, {removedId})), std::string("DAXBC"));
    }

    void duplicateTrackOccurrencesAreTrackedIndividually()
    {
        const std::vector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("A")};
        const std::vector<Track> live{makeTrack("A"), makeTrack("B"), makeTrack("A"), makeTrack("A")};

        const auto diff = computeQueuePlaylistDiff(base, live);
        NT_COMPARE(diff.addedCount, 1);
        NT_COMPARE(diff.removedCount, 0);
        NT_COMPARE(diff.movedCount, 0);

        std::unordered_set<int> all{diff.hunks.front().id};
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, diff, all)), std::string("ABAA"));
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
        NT_VERIFY(!defaultDiff.hasSubstantiveChanges());
        NT_VERIFY(defaultDiff.hunks.empty());
        NT_COMPARE(defaultDiff.ephemeralCount, 2);

        const auto expandedDiff = computeQueuePlaylistDiff(base, live, ephemeral, /*playNextBegin=*/1, /*playNextEnd=*/2, /*includeEphemeral=*/true);
        NT_COMPARE(expandedDiff.hunks.size(), std::size_t{2});
        NT_VERIFY(expandedDiff.hunks.at(0).ephemeralDetour);
        NT_VERIFY(expandedDiff.hunks.at(1).ephemeralDetour);

        // User explicitly promotes the radio track "R" into the playlist while leaving Play Next detour out.
        const int radioHunkId = expandedDiff.hunks.at(1).id;
        NT_COMPARE(titlesOf(applySelectedDiffHunks(base, live, expandedDiff, {radioHunkId})), std::string("ABCR"));
    }

    void queueSessionDefaultsToStagedAndAppliesRevisionsAndForks()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        Database db("diff-lib-" + nt::randomUuid());
        NT_VERIFY(db.open(dir.filePathString("library.sqlite")));
        PlaylistDatabase playlists("diff-pl-" + nt::randomUuid());
        NT_VERIFY(playlists.open(dir.filePathString("playlists.sqlite")));
        SettingsStore state(dir.filePathString("state.sqlite"));
        NT_VERIFY(state.isOpen());

        const std::int64_t playlistId = playlists.createPlaylist("Road Trip");
        NT_VERIFY(playlistId > 0);
        const std::vector<Track> base{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        for (const Track &t : base) {
            PlaylistItem item;
            item.trackPath = t.path;
            item.titleSnapshot = t.title;
            item.status = PlaylistItemStatus::Matched;
            NT_VERIFY(playlists.addItem(playlistId, item) > 0);
        }

        PlayerCore player(new StubPlaybackBackend());
        QueueSession session(player, db, playlists, state, /*legacyPlaylists=*/true);
        NT_COMPARE(session.playlistSyncMode(), PlaylistSyncMode::Staged);

        player.resetQueue(base, 0);
        session.setQueueIdentity("queue:pl-1", "playlist", playlistId, "Road Trip");
        session.setBasePlaylistTracks(base);

        // Staged mode: appending D and moving C to top does NOT mutate the backing playlist yet!
        player.appendTracks({makeTrack("D")});
        player.moveRows({2}, 0);
        NT_COMPARE(playlists.items(playlistId).size(), std::size_t{3});

        // Radio injection stays excluded from substantive diff.
        player.injectTracks({makeTrack("RadioPick")});
        const auto stagedDiff = session.currentPlaylistDiff(/*includeEphemeral=*/false);
        NT_COMPARE(stagedDiff.addedCount, 1);
        NT_COMPARE(stagedDiff.movedCount, 1);
        NT_COMPARE(stagedDiff.ephemeralCount, 1);

        // Apply all substantive changes to the backing playlist.
        std::unordered_set<int> allSubstantive;
        for (const auto &h : stagedDiff.hunks) {
            allSubstantive.insert(h.id);
        }
        const auto baseVec = session.basePlaylistTracks();
        const std::vector<Track> baseStd(baseVec.begin(), baseVec.end());
        const std::vector<Track> appliedStd = applySelectedDiffHunks(
            baseStd, player.queue(), stagedDiff, allSubstantive);
        NT_VERIFY(session.applyTracksToBackingPlaylist(appliedStd, "Before apply"));
        NT_COMPARE(session.playlistRevisions().size(), std::size_t{1});

        std::string storedTitles;
        for (const PlaylistItem &item : playlists.items(playlistId)) {
            storedTitles += item.titleSnapshot;
        }
        NT_COMPARE(storedTitles, std::string("CABD"));

        // Fork current live queue (including radio pick) as a brand new playlist.
        NT_VERIFY(session.forkQueueAsNewPlaylist("Road Trip (fork)", player.queue()));
        NT_COMPARE(playlists.playlists().size(), std::size_t{2});

        // Restore earlier revision rolls backing playlist back to ABC!
        NT_VERIFY(session.applyTracksToBackingPlaylist(session.playlistRevisions().front().tracks, "Restore"));
        storedTitles.clear();
        for (const PlaylistItem &item : playlists.items(playlistId)) {
            storedTitles += item.titleSnapshot;
        }
        NT_COMPARE(storedTitles, std::string("ABC"));
    }

    void aFailedReadOfThePlaylistSavesNothing()
    {
        NT_VERIFY(sqlite3_auto_extension(reinterpret_cast<void (*)()>(watchReads)) == SQLITE_OK);
        const auto forget = nt::makeScopeGuard([] {
            sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(watchReads));
        });
        nt::TempDir dir;
        Database db("failed-read");
        NT_VERIFY(db.open(dir.filePathString("library.sqlite")));
        PlaylistDatabase playlists("failed-read-playlists");
        NT_VERIFY(playlists.open(dir.filePathString("playlists.sqlite")));
        SettingsStore state(dir.filePathString("state.sqlite"));
        const std::int64_t playlistId = playlists.createPlaylist("Mix");
        const std::vector<Track> base{makeTrack("A"), makeTrack("B")};
        for (const Track &t : base) {
            PlaylistItem item;
            item.trackPath = t.path;
            item.titleSnapshot = t.title;
            NT_VERIFY(playlists.addItem(playlistId, item) > 0);
        }
        PlayerCore player(new StubPlaybackBackend());
        QueueSession session(player, db, playlists, state, /*legacyPlaylists=*/true);
        player.resetQueue(base, 0);
        session.setQueueIdentity("queue:pl-1", "playlist", playlistId, "Mix");
        session.setBasePlaylistTracks(base);

        const std::vector<Track> edited{makeTrack("A"), makeTrack("B"), makeTrack("C")};
        failNextItemRead = true;
        NT_VERIFY(!session.applyTracksToBackingPlaylist(edited, "Save"));
        NT_VERIFY2(!failNextItemRead, "The save did not read the playlist");
        const auto titles = [&] {
            std::string out;
            for (const PlaylistItem &item : playlists.items(playlistId)) out += item.titleSnapshot;
            return out;
        };
        NT_COMPARE(titles(), std::string("AB"));
        NT_VERIFY(session.applyTracksToBackingPlaylist(edited, "Save again"));
        NT_COMPARE(titles(), std::string("ABC"));
    }

    void entriesThatNeverWereInTheQueueStay()
    {
        const std::vector<Track> base{makeTrack("A", "a"), makeTrack("M", "m"), makeTrack("B", "b")};
        const auto diff = computeQueuePlaylistDiff(base, {base[0]}, {}, -1, -1, false, true, {"m"});
        NT_COMPARE(diff.removedCount, 1);
        NT_COMPARE(diff.hunks.front().occurrenceId, std::string("b"));
        NT_COMPARE(diff.hunks.front().baseIndex, 2);
        // An entry that is in the queue after all counts like the others.
        NT_VERIFY(computeQueuePlaylistDiff(base, base, {}, -1, -1, false, true, {"m"}).isEmpty());

        const auto kept = [](const std::string &order, const std::string &stored) {
            const auto out = keepEntriesLeftOut(std::vector<char>(order.begin(), order.end()),
                std::vector<char>(stored.begin(), stored.end()), [](char entry) { return entry >= 'm'; });
            return std::string(out.begin(), out.end());
        };
        NT_COMPARE(kept("ba", "amb"), std::string("bam"));
        NT_COMPARE(kept("ab", "mnab"), std::string("mnab"));
        NT_COMPARE(kept("b", "amnbo"), std::string("mnbo"));
        NT_COMPARE(kept("xb", "bm"), std::string("xbm"));
        NT_COMPARE(kept("mab", "amb"), std::string("mab"));
        NT_COMPARE(kept("", "amb"), std::string("m"));
    }
};

NT_MAIN(QueuePlaylistDiffTest)
