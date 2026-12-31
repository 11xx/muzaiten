#include "test_runtime_ipc_v2_common.h"

#include "domain/DomainCoordinator.h"
#include "musicdata/Cbor.h"
#include "musicdata/TypeId.h"

using namespace ipc_v2_test;

namespace {

namespace md = muzaiten::musicdata;

md::Value text(std::string value) { return md::Value{std::move(value)}; }

// Values are move-only, so a map cannot come from an initializer list.
template <class... Values>
md::Bytes record(std::pair<const char *, Values>... fields)
{
    md::Value::Map map;
    (map.emplace_back(text(fields.first), std::move(fields.second)), ...);
    return md::encodeRecord(md::Value{std::move(map)});
}

} // namespace

class TestHistoryPaths final {
public:
    NT_SUITE(TestHistoryPaths)
        NT_CASE(listensWithoutASnapshotNameTheirFile)
        NT_CASE(listensOfARestoredLibraryNameTheirFile)
    NT_END_SUITE()

    // An imported or a restored listen has no display snapshot, only its record.
    void listensWithoutASnapshotNameTheirFile()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedCore(true));
        scan(fx);

        const auto held = heldFiles(fx);
        NT_COMPARE(held.size(), std::size_t{4});
        const auto [file, recording] = held.at(fx.track1Path);
        const auto otherRecording = held.at(fx.track3Path).second;
        NT_VERIFY(!recording.empty() && !otherRecording.empty());

        write(fx, {{"Named by its file", recording, file, 1700000003000ULL},
            {"Named by its recording", otherRecording, {}, 1700000002000ULL},
            {"Unknown here", {}, {}, 1700000001000ULL}});

        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_COMPARE(paths(client, {{"limit", 50}}), (std::vector<std::string>{fx.track1Path, fx.track3Path, ""}));
        NT_COMPARE(paths(client, {{"limit", 50}, {"filter", "named by"}}),
            (std::vector<std::string>{fx.track1Path, fx.track3Path}));

        // A file that is gone cannot be played, so its listen names none.
        NT_VERIFY(std::filesystem::remove(fx.track3Path));
        NT_COMPARE(paths(client, {{"limit", 50}}), (std::vector<std::string>{fx.track1Path, "", ""}));
    }

    void listensOfARestoredLibraryNameTheirFile()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedCore(true));
        scan(fx);
        const auto held = heldFiles(fx);
        const auto &kept = held.at(fx.track1Path);
        const auto &replaced = held.at(fx.track3Path);
        write(fx, {{"Aurora", kept.second, kept.first, 1700000002000ULL},
            {"Cobalt", replaced.second, replaced.first, 1700000001000ULL}});

        const auto recovery = joinPath(fx.tempDir.pathString(), "recovery");
        const auto restored = joinPath(fx.tempDir.pathString(), "restored");
        NT_VERIFY(mkpath(recovery) && ::chmod(recovery.c_str(), 0700) == 0);
        {
            NT_VERIFY(fx.start());
            JsonIpcClient client;
            NT_VERIFY(client.connectTo(fx.socketPath));
            NT_VERIFY(jBool(client.request("recovery-folder-set", {{"path", recovery}}), "ok"));
            Json outcome;
            NT_VERIFY2(nt::waitFor([&] {
                outcome = client.request("checkpoint-restore", {{"id", "latest"}, {"destination", restored}}, 15000);
                return jBool(outcome, "restored");
            }, 20000), jDump(outcome));
            client.close();
            fx.stop();
        }

        // Another song took the place of one file since the copy was made.
        NT_VERIFY(writeTaggedWav(fx.track3Path, "Another Song", "Artist Beta", "Artist Beta", "Album Two", "2022", "1/2",
            2000, 0x55));
        fx.stateRoot = restored;
        fx.stateDir = joinPath(restored, "state");
        fx.socketPath.clear();
        NT_VERIFY(fx.start(true));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_COMPARE(paths(client, {{"limit", 50}}), (std::vector<std::string>{"", ""}));
        NT_VERIFY(jBool(client.request("library-roots-add",
            {{"path", fx.mediaDir}, {"scan_enabled", true}, {"library_enabled", true}}), "ok"));
        finishScan(client);
        NT_COMPARE(paths(client, {{"limit", 50}}), (std::vector<std::string>{fx.track1Path, ""}));
    }

private:
    struct Listen {
        std::string title, recording, file;
        std::uint64_t atMs;
    };

    // File and recording by path.
    static std::map<std::string, std::pair<std::string, std::string>> heldFiles(const RuntimeFixture &fx)
    {
        std::map<std::string, std::pair<std::string, std::string>> held;
        if (const auto core = muzaiten::domain::CoreStore::open(*fx.corePath)) {
            if (const auto files = core->localFilesForFingerprinting(std::nullopt, std::nullopt))
                for (const auto &file : *files) held[file.nativePath] = {file.fileId, file.recording};
        }
        return held;
    }

    static std::vector<std::string> paths(JsonIpcClient &client, Json args)
    {
        std::vector<std::string> found;
        for (const auto &row : jArr(client.request("history-list", std::move(args)), "rows"))
            found.push_back(jStr(jObj(asObj(row), "track"), "path"));
        return found;
    }

    static void finishScan(JsonIpcClient &client)
    {
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request("library-scan-status");
            return !jBool(status, "running", true) && jVal(status, "last_outcome").is_object();
        }, 15000));
    }

    static void write(const RuntimeFixture &fx, const std::vector<Listen> &listens)
    {
        using namespace muzaiten::domain;
        const nt::ScopedEnv envStateRoot("MUZAITEN_STATE_ROOT", fx.stateRoot);
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *GenerationId::parse(fx.coreGeneration));
        NT_VERIFY(pair.has_value());
        bool ready = false;
        DomainCoordinator writer(*pair, DomainOpen::ExistingPair, [&](CoreResult<void> res) { ready = res.has_value(); });
        NT_VERIFY(nt::waitFor([&] { return ready; }, 10000));
        for (const auto &each : listens) listen(writer, each.title, each.recording, each.file, each.atMs);
        bool closed = false;
        writer.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 10000));
    }

    static void scan(RuntimeFixture &fx)
    {
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        finishScan(client);
        client.close();
        fx.stop();
    }

    static void listen(muzaiten::domain::DomainCoordinator &writer, const std::string &title,
        const std::string &recording, const std::string &file, std::uint64_t atMs)
    {
        using namespace muzaiten::domain;
        ListenCommand command;
        command.id = md::TypeId::mint("listen").format();
        command.recording = recording;
        command.at = record(std::pair{"anchor", text("start")}, std::pair{"precision", text("second")},
            std::pair{"utc", md::Value{atMs}});
        command.display = record(std::pair{"title", text(title)});
        if (!file.empty()) command.source = record(std::pair{"file", text(file)});
        bool done = false;
        std::string error;
        NT_VERIFY(writer.submit(writer.aliveToken(), std::move(command), [&](CoreResult<NativeListenOutcome> result) {
            done = true;
            if (!result) error = result.error().detail + " (refused)";
        }).has_value());
        NT_VERIFY(nt::waitFor([&] { return done; }, 10000));
        NT_VERIFY2(error.empty(), error);
    }
};

NT_MAIN(TestHistoryPaths)
