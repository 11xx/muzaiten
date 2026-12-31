#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

namespace {

constexpr int songCount = 20000;

} // namespace

class TestAnalysisStatusCount final {
public:
    NT_SUITE(TestAnalysisStatusCount)
        NT_CASE(theLibraryIsCountedOncePerChange)
    NT_END_SUITE()

    void theLibraryIsCountedOncePerChange()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            Database db("seed-large");
            NT_VERIFY(db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY(db.beginImmediateTransaction());
            for (int i = 0; i < songCount; ++i) {
                Track track;
                track.parentDir = joinPath(fx.mediaDir, "Set" + std::to_string(i / 12));
                track.filename = std::to_string(i) + ".flac";
                track.path = joinPath(track.parentDir, track.filename);
                track.title = "Variation No. " + std::to_string(i);
                track.artistName = track.albumArtistName = "Invented Ensemble " + std::to_string(i / 120);
                track.albumTitle = "Concert Recordings, Volume " + std::to_string(i / 12);
                track.durationMs = 60000 + i;
                NT_VERIFY2(db.upsertTrack(track), db.lastError());
            }
            NT_VERIFY(db.commitTransaction());
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const auto total = [&](const char *command) {
            return jInt(client.request(command, {}, 60000), "total_tracks");
        };
        const auto fastestOfFive = [&](const char *command) {
            std::int64_t best = 60000;
            for (int i = 0; i < 5; ++i) {
                ElapsedTimer timer;
                timer.start();
                NT_COMPARE(total(command), songCount + 3);
                best = std::min(best, timer.elapsed());
            }
            return best;
        };
        ElapsedTimer timer;
        timer.start();
        NT_COMPARE(total("analysis-status"), songCount + 3);
        const auto counted = timer.elapsed();
        for (const char *command : {"analysis-status", "semantic-search-status"}) {
            const auto repeated = fastestOfFive(command);
            NT_VERIFY2(repeated * 4 < counted, std::string(command) + " took " + std::to_string(repeated)
                + " ms again after a first count of " + std::to_string(counted) + " ms");
        }

        // A folder that leaves the library leaves the count.
        NT_VERIFY(jBool(client.request("library-scan-config",
            {{"excluded_directories", Json::array({"ArtistAlpha"})}}), "ok"));
        NT_COMPARE(total("analysis-status"), songCount + 1);
        NT_COMPARE(total("semantic-search-status"), songCount + 1);
    }
};

NT_MAIN(TestAnalysisStatusCount)
