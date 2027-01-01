#include "test_runtime_ipc_v2_common.h"

#include "native_test/NativeRuntimeFixture.h"

#include <sqlite3.h>

#include <functional>
#include <optional>
#include <string_view>
#include <thread>

using namespace ipc_v2_test;

namespace {

std::thread::id runtimeThread;
int readsUntilFailure = 0;

// Refuses to prepare one chosen read of the playlist items, and nothing after it.
int refuseItemRead(void *, int action, const char *table, const char *column, const char *, const char *)
{
    if (readsUntilFailure == 0 || action != SQLITE_READ || std::this_thread::get_id() != runtimeThread
        || std::string_view(table) != "playlist_items" || std::string_view(column) != "source_text") return SQLITE_OK;
    return --readsUntilFailure == 0 ? SQLITE_DENY : SQLITE_OK;
}

int watchReads(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_set_authorizer(db, refuseItemRead, nullptr);
}

} // namespace

// The older storage cannot read a playlist for a moment while the queue is saved over it.
class PlaylistReadFailureTest final {
public:
    NT_SUITE(PlaylistReadFailureTest)
        NT_CASE(aLinkedSaveLosesNoSong)
        NT_CASE(aSaveOfAnotherQueueLosesNoSong)
        NT_CASE(aReviewLosesNoSong)
    NT_END_SUITE()

private:
    struct Session {
        ipc_v2_test::RuntimeFixture seed;
        std::optional<nt::ScopedEnv> root, generation;
        std::unique_ptr<nt::RuntimeFixture> runtime;
        JsonIpcClient client;
        Json playlist;

        Session()
        {
            runtimeThread = std::this_thread::get_id();
            NT_VERIFY(seed.seedSlice2Legacy());
            root.emplace("MUZAITEN_STATE_ROOT", seed.stateRoot);
            seed.selectEndpoint();
            generation.emplace("MUZAITEN_STORE_GENERATION", "legacy");
            runtime = std::make_unique<nt::RuntimeFixture>();
            NT_VERIFY2(runtime->start(), runtime->startupError().c_str());
            NT_VERIFY(client.connectTo(seed.socketPath));
            playlist = jVal(ask("playlist-create", {{"name", "Evening"},
                {"paths", Json::array({seed.track1Path, seed.track2Path})}}), "id");
            NT_COMPARE(songs(), "Prelude, Nocturne");
        }
        ~Session() { client.close(); }

        Json ask(const std::string &command, const Json &args = Json::object())
        {
            const Json reply = client.request(command, args);
            NT_VERIFY2(jBool(reply, "ok"), (command + ": " + jDump(reply)).c_str());
            return reply;
        }
        std::string songs()
        {
            std::vector<std::string> out;
            for (const auto &item : jArr(ask("playlist-tracks", {{"id", playlist}}), "items"))
                out.push_back(jStr(jObj(item, "track"), "title"));
            return joinVec(out, ", ");
        }
        void playSwapped()
        {
            ask("playlist-play", {{"id", playlist}, {"index", 0}});
            ask("pause");
            ask("queue-move", {{"rows", Json::array({1})}, {"before_start", true}});
        }
    };

    // Fails the first read of a save, then the second and so on, until a save needs no further read.
    static void everyRead(const std::function<void(Session &)> &prepare, const std::function<Json(Session &)> &save,
                          const std::string &after)
    {
        NT_VERIFY(sqlite3_auto_extension(reinterpret_cast<void (*)()>(watchReads)) == SQLITE_OK);
        const auto forget = nt::makeScopeGuard([] {
            sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(watchReads));
        });
        for (int read = 1;; ++read) {
            NT_VERIFY(read < 10);
            Session session;
            prepare(session);
            readsUntilFailure = read;
            const Json saved = save(session);
            const bool failed = std::exchange(readsUntilFailure, 0) == 0;
            const std::string where = "read " + std::to_string(read) + ": " + jStr(saved, "error") + " ";
            NT_VERIFY2(session.songs() == (jBool(saved, "ok") ? after : "Prelude, Nocturne"), (where + session.songs()).c_str());
            if (!failed) {
                NT_VERIFY2(jBool(saved, "ok"), where.c_str());
                NT_VERIFY(read > 1);
            }
            // A step back brings back the former songs or is refused. It takes none away.
            const bool undone = jBool(session.client.request("playlist-undo", {{"id", session.playlist}}), "ok");
            NT_VERIFY2(session.songs() == (undone || !jBool(saved, "ok") ? "Prelude, Nocturne" : after),
                       (where + " then " + session.songs()).c_str());
            if (!failed) {
                NT_VERIFY(undone);
                return;
            }
        }
    }

    static Json saveDirectly(Session &session)
    {
        return session.client.request("queue-playlist-sync",
            {{"direction", "queue_to_playlist"}, {"playlist_id", session.playlist}});
    }

    void aLinkedSaveLosesNoSong()
    {
        everyRead([](Session &session) { session.playSwapped(); }, saveDirectly, "Nocturne, Prelude");
    }

    void aSaveOfAnotherQueueLosesNoSong()
    {
        everyRead([](Session &session) {
            session.ask("queue-append", {{"paths", Json::array({session.seed.track1Path})}});
        }, saveDirectly, "Prelude");
    }

    void aReviewLosesNoSong()
    {
        everyRead([](Session &session) { session.playSwapped(); }, [](Session &session) {
            const Json diff = session.client.request("queue-playlist-diff");
            if (!jBool(diff, "ok")) return diff;
            NT_COMPARE(jInt(diff, "added_count"), 0);
            return session.client.request("queue-playlist-edit-diff",
                {{"action", "apply"}, {"diff_token", jVal(diff, "diff_token")}, {"hunk_ids", Json::array({1})}});
        }, "Nocturne, Prelude");
    }
};

NT_MAIN(PlaylistReadFailureTest)
