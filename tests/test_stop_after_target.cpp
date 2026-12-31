#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// A request to stop after the album or the queue is followed to the song that
// was playing when the player stopped. The songs last about 1.5 seconds each.
class StopAfterTargetTest final {
public:
    NT_SUITE(StopAfterTargetTest)
        NT_CASE(aSkipKeepsTheEndOfTheAlbum)
        NT_CASE(aSongAddedToPlayNextKeepsTheEndOfTheAlbum)
        NT_CASE(aSongAddedToPlayNextKeepsTheEndOfTheQueue)
        NT_CASE(leavingTheAlbumGivesTheStopUp)
    NT_END_SUITE()

    struct Player {
        ipc_v2_test::RuntimeFixture fx;
        JsonIpcClient client;

        Player()
        {
            NT_VERIFY(fx.seedSlice2Core());
            NT_VERIFY(fx.start());
            NT_VERIFY(client.connectTo(fx.socketPath));
            NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
            NT_VERIFY(nt::waitFor([&] {
                const Json scan = client.request("library-scan-status");
                return jBool(scan, "ok") && !jBool(scan, "running") && jVal(scan, "last_outcome").is_object();
            }, 15000));
        }

        Json ask(const char *command, const Json &args = Json::object())
        {
            const Json reply = client.request(command, args);
            NT_VERIFY2(jBool(reply, "ok"), command + std::string(": ") + jDump(reply));
            return reply;
        }

        void play(const std::vector<std::string> &paths)
        {
            ask("queue-replace", {{"paths", paths}, {"index", 0}});
            ask("queue-jump", {{"index", 0}});
            NT_VERIFY(nt::waitFor([&] { return state() == "playing"; }, 8000));
        }

        std::string state() { return jStr(jObj(ask("status"), "playback"), "state"); }

        int remaining()
        {
            const Json status = ask("stop-after-status");
            return jBool(status, "active") ? jInt(status, "remaining") : 0;
        }

        // The songs heard from now until the player stops, in order.
        std::vector<std::string> heardUntilStop()
        {
            std::vector<std::string> heard;
            const bool stopped = nt::waitFor([&] {
                const Json status = ask("status");
                if (jStr(jObj(status, "playback"), "state") != "playing") return true;
                const std::string path = jStr(jObj(status, "file"), "path");
                if (!path.empty() && (heard.empty() || heard.back() != path)) heard.push_back(path);
                return false;
            }, 20000);
            NT_VERIFY(stopped);
            return heard;
        }
    };

    void aSkipKeepsTheEndOfTheAlbum()
    {
        Player p;
        p.play({p.fx.track1Path, p.fx.track2Path, p.fx.track3Path, p.fx.track4Path});
        const Json reply = p.ask("stop-after-set", {{"mode", "album"}});
        NT_COMPARE(jStr(reply, "mode"), std::string("album"));
        NT_COMPARE(jInt(reply, "remaining"), 3);
        p.ask("next");
        NT_COMPARE(p.remaining(), 2);
        NT_COMPARE(p.heardUntilStop(), (std::vector<std::string>{p.fx.track2Path, p.fx.track3Path}));
        NT_COMPARE(p.remaining(), 0);
    }

    void aSongAddedToPlayNextKeepsTheEndOfTheAlbum()
    {
        Player p;
        p.play({p.fx.track1Path, p.fx.track2Path, p.fx.track4Path});
        NT_COMPARE(jInt(p.ask("stop-after-set", {{"mode", "album"}}), "remaining"), 2);
        p.ask("queue-play-next", {{"paths", Json::array({p.fx.track4Path})}});
        NT_COMPARE(p.remaining(), 3);
        NT_COMPARE(p.heardUntilStop(),
            (std::vector<std::string>{p.fx.track1Path, p.fx.track4Path, p.fx.track2Path}));
    }

    void aSongAddedToPlayNextKeepsTheEndOfTheQueue()
    {
        Player p;
        p.play({p.fx.track1Path, p.fx.track4Path});
        const Json reply = p.ask("stop-after-set", {{"mode", "end"}});
        NT_COMPARE(jStr(reply, "mode"), std::string("end"));
        NT_COMPARE(jInt(reply, "remaining"), 2);
        p.ask("queue-play-next", {{"paths", Json::array({p.fx.track3Path})}});
        NT_COMPARE(p.remaining(), 3);
        NT_COMPARE(p.heardUntilStop(),
            (std::vector<std::string>{p.fx.track1Path, p.fx.track3Path, p.fx.track4Path}));
    }

    void leavingTheAlbumGivesTheStopUp()
    {
        Player p;
        p.play({p.fx.track1Path, p.fx.track2Path, p.fx.track4Path});
        p.ask("stop-after-set", {{"mode", "album"}});
        p.ask("queue-jump", {{"index", 2}});
        const Json status = p.ask("stop-after-status");
        NT_VERIFY(!jBool(status, "active"));
        NT_COMPARE(jStr(status, "mode"), std::string("off"));
    }
};

NT_MAIN(StopAfterTargetTest)
