#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Saving the queue over a playlist with an entry whose song is missing, on both storages.
class PlaylistSaveKeepsSongsTest final {
public:
    NT_SUITE(PlaylistSaveKeepsSongsTest)
        NT_CASE(reviewKeepsAMissingSong)
        NT_CASE(directSaveKeepsAMissingSong)
        NT_CASE(aSongFoundAfterLoadingStays)
        NT_CASE(aResetQueueKeepsAMissingSong)
        NT_CASE(anotherQueueKeepsAMissingSong)
        NT_CASE(aSongTakenOutOfTheQueueGoes)
        NT_CASE(aMissingSongRemovedInThePlaylistGoes)
        NT_CASE(anOutdatedReviewIsRefused)
        NT_CASE(aSaveIsOneUndoStep)
        NT_CASE(undoKeepsASongThatAnotherWindowNoted)
    NT_END_SUITE()

private:
    struct Session {
        RuntimeFixture fx;
        JsonIpcClient client;
        // How playlist commands and queue commands name the playlist.
        std::string editKey, queueKey;
        Json playlist;

        // The playlist holds Prelude, Nocturne, Finale and Solstice. Nocturne lost its song and has a note.
        explicit Session(bool core)
        {
            NT_VERIFY(core ? fx.seedSlice2Core() : fx.seedSlice2Legacy());
            NT_VERIFY(fx.start());
            connect();
            if (core) {
                NT_VERIFY(jBool(client.request("library-scan-start"), "started"));
                NT_VERIFY(nt::waitFor([&] { return jBool(client.request("library-scan-status"), "idle"); }, 20000));
            }
            const Json created = client.request("playlist-create", {{"name", "Evening"},
                {"paths", Json::array({fx.track1Path, fx.track2Path, fx.track3Path, fx.track4Path})}});
            NT_VERIFY2(jBool(created, "ok"), jDump(created).c_str());
            editKey = core ? "core_id" : "id";
            queueKey = core ? "core_id" : "playlist_id";
            playlist = jVal(created, editKey);
            edit("playlist-edit-comment", {{"index", 1}, {"comment", "from the radio"}});
            edit("playlist-edit-match", {{"index", 1}, {"clear", true}});
            NT_COMPARE(songs(), "Prelude, Nocturne (from the radio), Finale, Solstice");
        }

        void connect() { NT_VERIFY(client.connectTo(fx.socketPath)); }

        Json ask(const std::string &command, Json args = Json::object())
        {
            const Json reply = client.request(command, args);
            NT_VERIFY2(jBool(reply, "ok"), (command + ": " + jDump(reply)).c_str());
            return reply;
        }
        Json edit(const std::string &command, Json args = Json::object())
        {
            args[editKey] = playlist;
            // The queue is stored a moment after it changed. Core refuses an edit that meets
            // this, without a change, so the edit is asked for again.
            Json reply;
            NT_VERIFY2(nt::waitFor([&] {
                reply = client.request(command, args);
                return jStr(reply, "error").find("frontier") == std::string::npos;
            }, 5000), jDump(reply).c_str());
            NT_VERIFY2(jBool(reply, "ok"), (command + ": " + jDump(reply)).c_str());
            return reply;
        }
        Json items() { return jArr(edit("playlist-tracks"), "items"); }
        std::string songs()
        {
            std::vector<std::string> out;
            for (const auto &item : items()) {
                const std::string note = jStr(item, "comment");
                out.push_back(jStr(jObj(item, "track"), "title") + (note.empty() ? "" : " (" + note + ")"));
            }
            return joinVec(out, ", ");
        }
        Json queue() { return jArr(ask("sync"), "tracks"); }
        void play()
        {
            edit("playlist-play", {{"index", 0}});
            ask("pause");
            NT_COMPARE(queue().size(), std::size_t{3});
        }
        // The queue holds Finale, Prelude and Solstice.
        void swap() { ask("queue-move", {{"rows", Json::array({1})}, {"before_start", true}}); }

        // Review Diff, then Update Playlist from Queue with nothing ticked.
        Json update()
        {
            const Json diff = ask("queue-playlist-diff");
            Json hunks = Json::array();
            for (const auto &entry : jArr(diff, "entries"))
                if (jInt(entry, "hunk_id") > 0) hunks.push_back(jVal(entry, "hunk_id"));
            return client.request("queue-playlist-edit-diff",
                {{"action", "apply"}, {"diff_token", jVal(diff, "diff_token")}, {"hunk_ids", std::move(hunks)}});
        }
        Json save()
        {
            return client.request("queue-playlist-sync", {{"direction", "queue_to_playlist"}, {queueKey, playlist}});
        }
    };

    void reviewKeepsAMissingSong()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.play();
            NT_COMPARE(jBool(session.ask("queue-playlist-diff"), "has_diff"), false);
            session.swap();
            const Json diff = session.ask("queue-playlist-diff");
            NT_COMPARE(jInt(diff, "removed_count"), 0);
            const Json saved = session.update();
            NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
            NT_COMPARE(session.songs(), "Finale, Prelude, Nocturne (from the radio), Solstice");
            NT_COMPARE(jBool(session.ask("queue-playlist-diff"), "has_diff"), false);
            // The next save keeps it too, and so does one after a restart.
            session.ask("queue-remove", {{"rows", Json::array({2})}});
            NT_VERIFY(jBool(session.update(), "ok"));
            NT_COMPARE(session.songs(), "Finale, Prelude, Nocturne (from the radio)");
            session.ask("queue-append", {{"paths", Json::array({session.fx.track4Path})}});
            session.client.close();
            session.fx.stop();
            NT_VERIFY(session.fx.start());
            session.connect();
            NT_VERIFY(jBool(session.update(), "ok"));
            NT_COMPARE(session.songs(), "Finale, Prelude, Nocturne (from the radio), Solstice");
        }
    }

    void directSaveKeepsAMissingSong()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.play();
            session.swap();
            for (int again = 0; again < 2; ++again) {
                const Json saved = session.save();
                NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
                NT_COMPARE(session.songs(), "Finale, Prelude, Nocturne (from the radio), Solstice");
                NT_COMPARE(jBool(session.ask("queue-playlist-diff"), "has_diff"), false);
            }
        }
    }

    // The queue never held the song, also when its file is back before the save.
    void aSongFoundAfterLoadingStays()
    {
        for (const bool core : {false, true}) {
            for (const bool restart : {false, true}) {
                Session session(core);
                session.play();
                session.swap();
                session.edit("playlist-edit-match", {{"index", 1}, {"path", session.fx.track2Path}});
                if (restart) {
                    session.client.close();
                    session.fx.stop();
                    NT_VERIFY(session.fx.start());
                    session.connect();
                }
                NT_COMPARE(jInt(session.ask("queue-playlist-diff"), "removed_count"), 0);
                const Json saved = session.update();
                NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
                NT_COMPARE(session.songs(), "Finale, Prelude, Nocturne (from the radio), Solstice");
                // Loaded into the queue, it is a song like the others.
                session.ask("queue-playlist-sync", {{"direction", "playlist_to_queue"}});
                NT_COMPARE(session.queue().size(), std::size_t{4});
                session.ask("queue-remove", {{"rows", Json::array({2})}});
                NT_VERIFY(jBool(session.update(), "ok"));
                NT_COMPARE(session.songs(), "Finale, Prelude, Solstice");
            }
        }
    }

    void aResetQueueKeepsAMissingSong()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.play();
            session.swap();
            const Json diff = session.ask("queue-playlist-diff");
            session.ask("queue-playlist-edit-diff",
                {{"action", "reset"}, {"diff_token", jVal(diff, "diff_token")}, {"hunk_ids", Json::array()}});
            NT_COMPARE(session.queue().size(), std::size_t{3});
            session.swap();
            NT_VERIFY(jBool(session.update(), "ok"));
            NT_COMPARE(session.songs(), "Finale, Prelude, Nocturne (from the radio), Solstice");
        }
    }

    void anotherQueueKeepsAMissingSong()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.ask("queue-append", {{"paths", Json::array({session.fx.track4Path, session.fx.track1Path})}});
            const Json saved = session.save();
            NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
            NT_COMPARE(session.songs(), "Solstice, Prelude, Nocturne (from the radio)");
        }
    }

    void aSongTakenOutOfTheQueueGoes()
    {
        for (const bool core : {false, true}) {
            for (const bool direct : {false, true}) {
                Session session(core);
                session.play();
                // Finale leaves the queue, and its file is gone as well by the time of the save.
                session.ask("queue-remove", {{"rows", Json::array({0, 1})}});
                session.edit("playlist-edit-match", {{"index", 2}, {"clear", true}});
                const Json saved = direct ? session.save() : session.update();
                NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
                NT_COMPARE(session.songs(), "Nocturne (from the radio), Solstice");
            }
        }
    }

    void aMissingSongRemovedInThePlaylistGoes()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.play();
            session.swap();
            const Json row = session.items().at(1);
            session.edit("playlist-remove-items", core
                ? Json{{"occurrence_ids", Json::array({jVal(row, "occurrence_id")})}}
                : Json{{"item_ids", Json::array({jVal(row, "item_id")})}});
            NT_VERIFY(jBool(session.update(), "ok"));
            NT_COMPARE(session.songs(), "Finale, Prelude, Solstice");
        }
    }

    void anOutdatedReviewIsRefused()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.play();
            session.ask("queue-remove", {{"rows", Json::array({1})}});
            const Json diff = session.ask("queue-playlist-diff");
            const auto apply = [&](const Json &token) {
                return session.client.request("queue-playlist-edit-diff",
                    {{"action", "apply"}, {"diff_token", token}, {"hunk_ids", Json::array({1})}});
            };
            JsonIpcClient other;
            NT_VERIFY(other.connectTo(session.fx.socketPath));
            const Json noted = other.request("playlist-edit-comment",
                {{session.editKey, session.playlist}, {"index", 2}, {"comment", "play this last"}});
            NT_VERIFY2(jBool(noted, "ok"), jDump(noted).c_str());
            NT_COMPARE(jStr(apply(jVal(diff, "diff_token")), "code"), "stale-precondition");
            NT_COMPARE(session.songs(), "Prelude, Nocturne (from the radio), Finale (play this last), Solstice");
            // A new review shows the present playlist, and its removal is accepted.
            NT_VERIFY(jBool(apply(jVal(session.ask("queue-playlist-diff"), "diff_token")), "ok"));
            NT_COMPARE(session.songs(), "Prelude, Nocturne (from the radio), Solstice");
        }
    }

    void aSaveIsOneUndoStep()
    {
        for (const bool core : {false, true}) {
            for (const bool direct : {false, true}) {
                Session session(core);
                session.edit("playlist-edit-comment", {{"index", 2}, {"comment", "play this last"}});
                const std::string before = session.songs();
                if (!direct) session.play();
                // The queue drops Finale, which has a note, and gains a second Prelude.
                session.ask(direct ? "queue-append" : "queue-remove", direct
                    ? Json{{"paths", Json::array({session.fx.track4Path, session.fx.track1Path})}}
                    : Json{{"rows", Json::array({1})}});
                session.ask("queue-append", {{"paths", Json::array({session.fx.track1Path})}});
                const Json saved = direct ? session.save() : session.update();
                NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
                const std::string after = session.songs();
                NT_COMPARE(after, direct ? "Solstice, Prelude, Nocturne (from the radio), Prelude"
                                         : "Prelude, Nocturne (from the radio), Solstice, Prelude");
                for (int again = 0; again < 2; ++again) {
                    session.edit("playlist-undo");
                    NT_COMPARE(session.songs(), before);
                    session.edit("playlist-redo");
                    NT_COMPARE(session.songs(), after);
                }
                // A save without changes leaves the last step as it is.
                NT_VERIFY(jBool(session.save(), "ok"));
                session.edit("playlist-undo");
                NT_COMPARE(session.songs(), before);
                // The step before the save is the note.
                session.edit("playlist-undo");
                NT_COMPARE(session.songs(), "Prelude, Nocturne (from the radio), Finale, Solstice");
            }
        }
    }

    void undoKeepsASongThatAnotherWindowNoted()
    {
        for (const bool core : {false, true}) {
            Session session(core);
            session.play();
            session.ask("queue-append", {{"paths", Json::array({session.fx.track1Path})}});
            NT_VERIFY(jBool(session.update(), "ok"));
            JsonIpcClient other;
            NT_VERIFY(other.connectTo(session.fx.socketPath));
            NT_VERIFY(jBool(other.request("hello", {{"client_id", "other-window"}}), "ok"));
            const auto note = [&](const std::string &command, Json args) {
                args[session.editKey] = session.playlist;
                return other.request(command, args);
            };
            const Json noted = note("playlist-edit-comment", {{"index", 4}, {"comment", "play this last"}});
            NT_VERIFY2(jBool(noted, "ok"), jDump(noted).c_str());
            const std::string songs = "Prelude, Nocturne (from the radio), Finale, Solstice, Prelude (play this last)";
            NT_COMPARE(session.songs(), songs);
            const Json undone = session.client.request("playlist-undo", {{session.editKey, session.playlist}});
            NT_COMPARE(jStr(undone, "code"), "stale-playlist");
            NT_COMPARE(session.songs(), songs);
            // Without the note the save can be taken back.
            NT_VERIFY(jBool(note("playlist-undo", Json::object()), "ok"));
            session.edit("playlist-undo");
            NT_COMPARE(session.songs(), "Prelude, Nocturne (from the radio), Finale, Solstice");
        }
    }
};

NT_MAIN(PlaylistSaveKeepsSongsTest)
