// Skipping a run of missing files reports every skipped song, and the player's
// full status once instead of several times per song.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "ipc/IpcServer.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"

#include <memory>
#include <string>
#include <vector>

namespace nj = muzaiten::native;
using nj::Json;

class MissingQueueRunTest final {
public:
    NT_SUITE(MissingQueueRunTest)
        NT_CASE(statusIsSentOncePerRun)
    NT_END_SUITE()

    void statusIsSentOncePerRun()
    {
        constexpr int kMissing = 25;
        nt::TempDir root("muzaiten-missing-queue-");
        NT_VERIFY(root.isValid());
        nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
        nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        AppCore &core = runtime.core();
        PlayerCore *player = core.player();

        std::vector<Track> queue;
        for (int i = 0; i < kMissing + 2; ++i) {
            Track track;
            track.path = root.filePathString("song-" + std::to_string(i) + ".flac");
            track.title = "Song " + std::to_string(i);
            track.durationMs = 180000;
            queue.push_back(track);
        }
        NT_VERIFY(nt::writeFile(queue.front().path, ""));
        NT_VERIFY(nt::writeFile(queue.back().path, ""));
        player->resetQueue(queue, 0);
        player->playAt(0);
        NT_COMPARE(player->queueIndex(), 0);

        std::string socketPath = core.m_ipc->serverPath();
        if (socketPath.empty()) {
            socketPath = root.filePathString("ipc.sock");
            NT_VERIFY2(core.m_ipc->listen(socketPath), core.m_ipc->lastError());
        }
        nt::TestSocket client;
        NT_VERIFY(client.connectToUnix(socketPath));
        client.write(Json{{"command", "hello"}, {"args", Json{{"client_id", "test"}, {"access_tier", "admin"}}}}.dump() + "\n");
        client.write(Json{{"command", "subscribe"}, {"args", Json{{"domains", Json::array({"playback", "queue", "notices"})}}}}.dump() + "\n");
        (void)messages(client);

        // The end of a song, a media key and a sleep timer all arrive this way,
        // outside a command.
        player->next();
        NT_COMPARE(player->queueIndex(), kMissing + 1);

        int statuses = 0;
        int skipped = 0;
        int lastIndex = -1;
        for (const Json &message : messages(client)) {
            if (message.contains("status")) {
                ++statuses;
                lastIndex = nj::getInt(message, "queue_index", -1);
            }
            if (nj::getString(message, "event") == "track_skipped") ++skipped;
        }
        NT_COMPARE(skipped, kMissing);
        NT_VERIFY2(statuses > 0 && statuses < kMissing, std::to_string(statuses));
        NT_COMPARE(lastIndex, kMissing + 1);
    }

private:
    static std::vector<Json> messages(nt::TestSocket &client)
    {
        std::vector<Json> result;
        while (client.waitForReadyRead(300)) {
            while (client.canReadLine()) {
                if (auto parsed = nj::parseJsonObject(client.readLine())) result.push_back(std::move(*parsed));
            }
            (void)nt::waitFor([] { return false; }, 10);
        }
        return result;
    }
};

NT_MAIN(MissingQueueRunTest)
