#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

namespace {

// More songs than the reader turns into whole tracks before it sorts.
constexpr int songCount = 2100;

std::string soloist(int i)
{
    return "Soloist " + std::to_string((i * 37) % songCount);
}

} // namespace

class TestLargeTrackListOrder final {
public:
    NT_SUITE(TestLargeTrackListOrder)
        NT_CASE(sortsAndFiltersByTheSongsOwnValues)
    NT_END_SUITE()

    void sortsAndFiltersByTheSongsOwnValues()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedCore(true));
        for (int i = 0; i < songCount; ++i) {
            const auto path = joinPath(fx.mediaDir, "Set" + std::to_string(i / 14) + "/" + std::to_string(i) + ".wav");
            // Four songs share one duration, so the order has ties as well.
            NT_VERIFY(writeTaggedWav(path, ("Piece " + std::to_string(i)).c_str(), soloist(i).c_str(),
                "Invented Ensemble", ("Volume " + std::to_string(i / 14)).c_str(), "2024",
                std::to_string(i % 14 + 1).c_str(), 100 + 10 * ((i * 11) % 525), std::uint8_t(1 + i % 250), "Chamber",
                "Invented Composer", i));
            const timespec times[2]{{0, UTIME_OMIT}, {1700000000 + (i * 101) % songCount, 0}};
            NT_COMPARE(::utimensat(AT_FDCWD, path.c_str(), times, 0), 0);
        }
        NT_VERIFY(fx.start(true));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request("library-scan-status");
            return !jBool(status, "running") && jVal(status, "last_outcome").is_object();
        }, 60000));

        const auto page = [&](Json args, int offset = 0, int limit = 30) {
            args["group_mode"] = "track_artist";
            args["offset"] = offset;
            args["limit"] = limit;
            return client.request("library-tracks", args, 60000);
        };
        const auto title = [](const Json &reply, std::size_t row) {
            const auto rows = jArr(reply, "tracks");
            return row < rows.size() ? jStr(asObj(rows.at(row)), "title") : std::string{};
        };
        // Every order is read before the first check, so one run names each wrong one.
        std::string wrong;
        const auto expect = [&](const std::string &what, const std::string &actual, const std::string &expected) {
            if (actual != expected) wrong += what + ": got \"" + actual + "\", expected \"" + expected + "\"\n";
        };

        const auto all = page({{"filter", "Piece"}});
        NT_COMPARE(jInt(all, "total_count"), songCount);
        expect("filter by track artist", title(page({{"filter", soloist(30)}}), 0), "Piece 30");
        for (const char *dir : {"asc", "desc"}) {
            const bool descending = std::string_view(dir) == "desc";
            for (const int offset : {0, 1000}) {
                const auto place = std::string(" ") + dir + " at " + std::to_string(offset);
                const auto rank = descending ? songCount - 1 - offset : offset;
                const auto byArtist = page({{"filter", "Piece"}, {"sort", "artist"}, {"dir", dir}}, offset);
                expect("artist" + place, jStr(asObj(jArr(byArtist, "tracks").at(0)), "artist"),
                    "Soloist " + std::to_string(rank));
                const auto byDate = page({{"filter", "Piece"}, {"sort", "date"}, {"dir", dir}}, offset);
                expect("date" + place, std::to_string((std::stoi(title(byDate, 0).substr(6)) * 101) % songCount),
                    std::to_string(rank));
                const auto byDuration = page({{"filter", "Piece"}, {"sort", "duration"}, {"dir", dir}}, offset);
                expect("duration" + place, std::to_string(jInt(asObj(jArr(byDuration, "tracks").at(0)), "duration_ms")),
                    std::to_string(100 + 10 * (rank / 4)));
            }
        }

        const auto song = asObj(jArr(page({{"filter", "Piece 700"}}), "tracks").at(0));
        NT_COMPARE(jStr(song, "title"), std::string("Piece 700"));
        NT_VERIFY(jBool(client.request("rate", {{"path", jStr(song, "path")}, {"rating", 90}}), "ok"));
        const auto best = [&] { return title(page({{"sort", "rating"}, {"dir", "desc"}}, 0, 1), 0); };
        (void)nt::waitFor([&] { return best() == "Piece 700"; }, 5000);
        expect("rating desc", best(), "Piece 700");
        NT_VERIFY2(wrong.empty(), wrong);
    }
};

NT_MAIN(TestLargeTrackListOrder)
