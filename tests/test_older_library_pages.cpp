#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

namespace {

constexpr int songCount = 20000;

Track inventedSong(const std::string &root, int i)
{
    const int mixed = static_cast<int>((static_cast<std::int64_t>(i) * 7919) % 100003);
    Track track;
    track.parentDir = joinPath(root, "Set" + std::to_string(i / 12));
    track.filename = std::to_string(i) + ".flac";
    track.path = joinPath(track.parentDir, track.filename);
    track.title = "Variation No. " + std::to_string(mixed) + " for piano and strings";
    track.artistName = "Invented Soloist " + std::to_string(mixed % 997);
    track.albumArtistName = "Invented Ensemble " + std::to_string((i / 12) % 700);
    track.albumTitle = "Concert Recordings, Volume " + std::to_string(i / 12);
    track.date = std::to_string(1950 + (i / 12) % 70);
    track.originalDate = track.date;
    track.trackNumber = i % 12 + 1;
    track.discNumber = 1;
    track.durationMs = 60000 + mixed;
    track.fileSize = 1000 + mixed;
    track.fileMtime = 1700000000 + i;
    track.codec = "flac";
    return track;
}

} // namespace

class TestOlderLibraryPages final {
public:
    NT_SUITE(TestOlderLibraryPages)
        NT_CASE(otherRequestsAreAnsweredWhileAPageIsSorted)
    NT_END_SUITE()

    void otherRequestsAreAnsweredWhileAPageIsSorted()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            Database db("seed-large");
            NT_VERIFY(db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY(db.beginImmediateTransaction());
            for (int i = 0; i < songCount; ++i) NT_VERIFY2(db.upsertTrack(inventedSong(fx.mediaDir, i)), db.lastError());
            NT_VERIFY(db.commitTransaction());
        }
        NT_VERIFY(fx.start());
        JsonIpcClient page;
        JsonIpcClient other;
        NT_VERIFY(page.connectTo(fx.socketPath) && other.connectTo(fx.socketPath));
        (void)page.request("library-tracks", {{"limit", 1}}, 60000);

        // A page takes many reads of the other client. The longest one shows how
        // long the runtime was busy with the page. The best of three rounds
        // leaves out pauses of the machine.
        for (const char *sort : {"title", "artist", "duration"}) {
            double best = 1.0;
            for (int round = 0; round < 3 && best > 0.2; ++round) {
                ElapsedTimer total;
                total.start();
                page.sendAsync("library-tracks", {{"sort", sort}, {"limit", 512}});
                page.flush();
                std::vector<Json> reply;
                std::int64_t slowest = 0;
                while (reply.empty() && total.elapsed() < 60000) {
                    ElapsedTimer one;
                    one.start();
                    NT_VERIFY(jBool(other.request("library-scan-status"), "ok"));
                    slowest = std::max<std::int64_t>(slowest, one.elapsed());
                    reply = page.readReplies(1, 0);
                }
                NT_COMPARE(reply.size(), std::size_t{1});
                NT_COMPARE(jInt(reply.front(), "total_count"), songCount + 3);
                NT_VERIFY(jBool(reply.front(), "has_more"));
                NT_COMPARE(jArr(reply.front(), "tracks").size(), std::size_t{512});
                best = std::min(best, static_cast<double>(slowest) / static_cast<double>(std::max<std::int64_t>(1, total.elapsed())));
            }
            NT_VERIFY2(best <= 0.2, std::string("Sorting by ") + sort + " kept another request waiting for "
                + std::to_string(static_cast<int>(best * 100)) + "% of the page");
        }

        std::int64_t last = 0;
        for (const int offset : {0, 512, 1024}) {
            const auto reply = page.request("library-tracks",
                {{"sort", "duration"}, {"filter", "variation"}, {"offset", offset}, {"limit", 512}}, 60000);
            NT_COMPARE(jInt(reply, "total_count"), songCount);
            NT_COMPARE(jInt(reply, "offset"), offset);
            for (const auto &row : jArr(reply, "tracks")) {
                const auto duration = jInt64(asObj(row), "duration_ms");
                NT_VERIFY(duration >= last);
                last = duration;
            }
        }
        const auto albums = page.request("library-albums", {{"filter", "Volume 12"}, {"sort", "title"}, {"limit", 2}}, 60000);
        NT_COMPARE(jStr(asObj(jArr(albums, "albums").at(0)), "title"), std::string("Concert Recordings, Volume 12"));
        NT_VERIFY(jBool(albums, "has_more"));
        const auto artists = page.request("library-artists", {{"offset", 700}, {"limit", 5}}, 60000);
        NT_COMPARE(jInt(artists, "total_count"), 702);
        NT_COMPARE(jArr(artists, "artists").size(), std::size_t{2});
        NT_VERIFY(!jBool(artists, "has_more", true));
    }
};

NT_MAIN(TestOlderLibraryPages)
