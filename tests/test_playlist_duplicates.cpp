#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Remove duplicates in a playlist takes away a song only when it is certain that
// the same one is already there, and undo brings every row back.
class PlaylistDuplicatesTest final {
public:
    NT_SUITE(PlaylistDuplicatesTest)
        NT_DATA_CASE_WITH(songsWithTheSameNameStay, storages)
        NT_DATA_CASE_WITH(unmatchedFileNamesStay, storages)
        NT_DATA_CASE_WITH(unmatchedTitlesStay, storages)
        NT_DATA_CASE_WITH(anotherFormatStays, storages)
        NT_DATA_CASE_WITH(streamingSongsCompareByTheirSource, storages)
        NT_DATA_CASE_WITH(approximateMatchesStay, storages)
    NT_END_SUITE()

private:
    void storages()
    {
        nt::addRow("older storage", false);
        nt::addRow("Core", true);
    }

    static void bigEndian(std::string &out, std::uint32_t value, int bytes)
    {
        for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8) out.push_back(static_cast<char>(value >> shift));
    }

    static bool tag(const std::string &path, const std::string &title, const std::string &album,
                    const std::string &recording = {})
    {
        TagLib::FileRef ref(path.c_str(), false);
        if (ref.isNull()) return false;
        TagLib::PropertyMap tags;
        const auto set = [&](const char *key, const std::string &value) {
            tags.insert(key, TagLib::String(value, TagLib::String::UTF8));
        };
        set("TITLE", title);
        set("ARTIST", "Vera Lund");
        set("ALBUMARTIST", "Vera Lund");
        set("ALBUM", album);
        set("TRACKNUMBER", "1");
        if (!recording.empty()) set("MUSICBRAINZ_TRACKID", recording);
        ref.file()->setProperties(tags);
        return ref.file()->save();
    }

    static bool wav(const std::string &path)
    {
        return mkpath(std::filesystem::path(path).parent_path().string()) && writeSilentWav(path);
    }

    // The same second of silence in another format.
    static bool aiff(const std::string &path)
    {
        constexpr std::uint32_t frames = 8000;
        std::string file = "FORM";
        bigEndian(file, 4 + 8 + 18 + 8 + 8 + frames * 2, 4);
        file += "AIFFCOMM";
        bigEndian(file, 18, 4);
        bigEndian(file, 1, 2);
        bigEndian(file, frames, 4);
        bigEndian(file, 16, 2);
        file += std::string("\x40\x0b\xfa\x00\x00\x00\x00\x00\x00\x00", 10);
        file += "SSND";
        bigEndian(file, 8 + frames * 2, 4);
        file.append(8 + frames * 2, '\0');
        return mkpath(std::filesystem::path(path).parent_path().string()) && nt::writeFile(path, file);
    }

    struct Session {
        RuntimeFixture fx;
        JsonIpcClient client;
        bool core = false;
        Json target;

        explicit Session(bool onCore) : core(onCore) {}
        bool seed() { return core ? fx.seedSlice2Core() : fx.seed(); }
        std::string music(std::string_view relative) const { return joinPath(fx.mediaDir, relative); }
        bool start()
        {
            if (!fx.start() || !client.connectTo(fx.socketPath)) return false;
            if (!jBool(client.request("hello", {{"client_id", "duplicates"}, {"access_tier", "admin"}}), "ok")) return false;
            if (!jBool(client.request("library-scan-start"), "started")) return false;
            return nt::waitFor([&] {
                const Json status = client.request("library-scan-status");
                return jBool(status, "idle") && jInt(status, "scan_pending_fill_count") == 0;
            }, 20000);
        }
        Json keep(const Json &reply)
        {
            target = core ? Json{{"core_id", jStr(reply, "core_id")}}
                          : Json{{"id", jInt64(reply, jHas(reply, "playlist_id") ? "playlist_id" : "id")}};
            return reply;
        }
        Json create(Json paths, Json items = Json::array())
        {
            Json args{{"name", "Mixed"}, {"paths", std::move(paths)}};
            if (!items.empty()) args["items"] = std::move(items);
            return keep(client.request("playlist-create", args));
        }
        Json import(const std::string &text, const std::string &name)
        {
            const std::string file = joinPath(fx.tempDir.pathString(), name);
            if (!nt::writeFile(file, text)) return {};
            return keep(client.request("playlist-import-file", {{"path", file}, {"name", "Imported"}}));
        }
        Json rows() { return jArr(client.request("playlist-tracks", target), "items"); }
        std::vector<std::string> ids()
        {
            std::vector<std::string> out;
            for (const auto &row : rows()) out.push_back(core ? jStr(row, "occurrence_id") : std::to_string(jInt64(row, "item_id")));
            return out;
        }
        // The rows that stay, by their place in the list. "undo failed" when undo
        // does not restore the same rows in the same order.
        std::string removeAndRestore()
        {
            const auto before = ids();
            const Json removed = client.request("playlist-remove-duplicates", target);
            if (!jBool(removed, "ok")) return jDump(removed);
            const auto after = ids();
            if (before.size() - after.size() != static_cast<std::size_t>(jInt(removed, "removed"))) return "wrong count";
            std::vector<std::string> kept;
            for (std::size_t row = 0; row < before.size(); ++row)
                if (std::ranges::contains(after, before[row])) kept.push_back(std::to_string(row));
            if (after != before && (!jBool(client.request("playlist-undo", target), "ok") || ids() != before))
                return "undo failed";
            return joinVec(kept, " ");
        }
    };

    void songsWithTheSameNameStay()
    {
        const bool core = nt::fetch<bool>();
        Session session(core);
        NT_VERIFY(session.seed());
        const auto first = session.music("First Album/01 Intro.wav");
        const auto second = session.music("Second Album/01 Intro.wav");
        NT_VERIFY(wav(first) && tag(first, "Intro", "First Album"));
        NT_VERIFY(wav(second) && tag(second, "Intro", "Second Album"));
        NT_VERIFY(session.start());
        const Json created = session.create(Json::array({first, second, first}));
        NT_VERIFY2(jBool(created, "ok"), jDump(created).c_str());
        NT_COMPARE(session.removeAndRestore(), "0 1");
    }

    void unmatchedFileNamesStay()
    {
        const bool core = nt::fetch<bool>();
        Session session(core);
        NT_VERIFY(session.seed() && session.start());
        const Json files = session.import("#EXTM3U\n/elsewhere/First Album/01 Intro.flac\n"
                                          "/elsewhere/Second Album/01 Intro.flac\n", "files.m3u8");
        NT_VERIFY2(jBool(files, "ok"), jDump(files).c_str());
        NT_COMPARE(session.rows().size(), std::size_t{2});
        NT_COMPARE(session.removeAndRestore(), "0 1");
    }

    void unmatchedTitlesStay()
    {
        const bool core = nt::fetch<bool>();
        Session session(core);
        NT_VERIFY(session.seed() && session.start());
        const Json songs = session.import("{\"title\":\"Harbor\",\"artist\":\"Nobody Known\",\"album\":\"Studio\"}\n"
                                          "{\"title\":\"Harbor\",\"artist\":\"Nobody Known\",\"album\":\"Live\"}\n", "songs.jsonl");
        NT_VERIFY2(jBool(songs, "ok"), jDump(songs).c_str());
        NT_COMPARE(session.rows().size(), std::size_t{2});
        NT_COMPARE(session.removeAndRestore(), "0 1");
    }

    void anotherFormatStays()
    {
        const bool core = nt::fetch<bool>();
        Session session(core);
        NT_VERIFY(session.seed());
        const std::string recording = "0f0e0d0c-0b0a-4908-8706-050403020100";
        const auto plainWav = session.music("Plain/01 Lantern.wav"), plainAiff = session.music("Plain/01 Lantern.aiff");
        const auto knownWav = session.music("Known/01 Ember.wav"), knownAiff = session.music("Known/01 Ember.aiff");
        NT_VERIFY(wav(plainWav) && tag(plainWav, "Lantern", "Plain") && aiff(plainAiff) && tag(plainAiff, "Lantern", "Plain"));
        NT_VERIFY(wav(knownWav) && tag(knownWav, "Ember", "Known", recording));
        NT_VERIFY(aiff(knownAiff) && tag(knownAiff, "Ember", "Known", recording));
        NT_VERIFY(session.start());
        const Json created = session.create(Json::array({plainWav, plainAiff, knownWav, knownAiff}));
        NT_VERIFY2(jBool(created, "ok"), jDump(created).c_str());
        NT_COMPARE(session.rows().size(), std::size_t{4});
        NT_COMPARE(session.removeAndRestore(), "0 1 2 3");
    }

    void streamingSongsCompareByTheirSource()
    {
        const bool core = nt::fetch<bool>();
        Session session(core);
        NT_VERIFY(session.seed() && session.start());
        const auto song = [](const std::string &key, const std::string &album) {
            return Json{{"path", "muzaiten-ext:fixture.music/" + key}, {"title", "Intro"}, {"artist", "Vera Lund"}, {"album", album}, {"duration_ms", 60000}};
        };
        const Json items = Json::array({song("one", "First Album"), song("two", "Second Album"), song("one", "First Album")});
        Json paths = Json::array();
        for (const auto &item : items) paths.push_back(jStr(item, "path"));
        const Json created = session.create(paths, items);
        NT_VERIFY2(jBool(created, "ok"), jDump(created).c_str());
        NT_COMPARE(session.removeAndRestore(), "0 1");
    }

    void approximateMatchesStay()
    {
        const bool core = nt::fetch<bool>();
        Session session(core);
        NT_VERIFY(session.seed());
        const auto file = session.music("First Album/01 Paper Lantern.wav");
        NT_VERIFY(wav(file) && tag(file, "Paper Lantern", "First Album"));
        NT_VERIFY(session.start());
        // Two different descriptions that both resemble the only close file.
        const Json imported = session.import("{\"title\":\"Vera Lund Paper Lantern\"}\n"
                                             "{\"title\":\"Paper Lantern Vera Lund\",\"album\":\"Live\"}\n", "near.jsonl");
        NT_VERIFY2(jBool(imported, "ok"), jDump(imported).c_str());
        const Json rows = session.rows();
        NT_COMPARE(rows.size(), std::size_t{2});
        for (const auto &row : rows) {
            NT_COMPARE(jStr(row, "status"), "approximate");
            NT_COMPARE(jStr(jObj(row, "track"), "path"), file);
        }
        NT_COMPARE(session.removeAndRestore(), "0 1");
    }
};

NT_MAIN(PlaylistDuplicatesTest)
