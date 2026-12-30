#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

namespace {

bool writeSong(const std::string &path, const char *title)
{
    return writeTaggedWav(path, title, "Invented Artist", "Invented Artist", "Invented Album", "2020", "1", 500, 0x21);
}

struct Session {
    RuntimeFixture fx;
    JsonIpcClient client;

    bool start(bool core)
    {
        return fx.start(core) && client.connectTo(fx.socketPath);
    }
    bool idle()
    {
        return nt::waitFor([&] {
            const auto status = client.request("library-scan-status");
            return !jBool(status, "running", true) && jBool(status, "idle");
        }, 30000);
    }
    int songs(const char *title)
    {
        return jInt(client.request("library-tracks", {{"filter", title}}), "total_count");
    }
};

void importOutsideTheSources(Session &s, bool core)
{
    const std::string inside = joinPath(s.fx.mediaDir, "Added");
    const std::string outside = joinPath(s.fx.tempDir.pathString(), "outside");
    NT_VERIFY(writeSong(joinPath(inside, "inside.wav"), "Inside Song"));
    NT_VERIFY(writeSong(joinPath(outside, "outside.wav"), "Outside Song"));
    NT_VERIFY(s.start(core));

    const auto added = s.client.request("files-import-directory", {{"directory", inside}});
    NT_VERIFY2(jBool(added, "ok") && jBool(added, "started"), jDump(added));
    NT_VERIFY(s.idle());
    NT_COMPARE(s.songs("Inside Song"), 1);

    const auto refused = s.client.request("files-import-directory", {{"directory", outside}});
    NT_VERIFY2(jBool(refused, "ok"), jDump(refused));
    NT_VERIFY(s.idle());
    NT_COMPARE(s.songs("Outside Song"), 0);
    NT_VERIFY2(!jBool(refused, "started", true), "Reported a scan whose songs the library never shows");
    NT_VERIFY2(jStr(refused, "message").contains("Source directories"), jDump(refused));

    const auto root = s.client.request("library-roots-add", {{"path", outside}});
    NT_VERIFY2(jBool(root, "ok"), jDump(root));
    const auto accepted = s.client.request("files-import-directory", {{"directory", outside}});
    NT_VERIFY2(jBool(accepted, "started"), jDump(accepted));
    NT_VERIFY(s.idle());
    NT_COMPARE(s.songs("Outside Song"), 1);
}

} // namespace

class TestFilesImportReply final {
public:
    NT_SUITE(TestFilesImportReply)
        NT_CASE(importDuringAScan)
        NT_CASE(importOutsideTheSourcesOlderStorage)
        NT_CASE(importOutsideTheSourcesSelectedGeneration)
    NT_END_SUITE()

    void importDuringAScan()
    {
        Session s;
        NT_VERIFY(s.fx.seed());
        const std::string many = joinPath(s.fx.mediaDir, "Many");
        const std::string wanted = joinPath(s.fx.mediaDir, "Wanted");
        for (int i = 0; i < 400; ++i) {
            const auto path = joinPath(many, std::to_string(i) + ".wav");
            NT_VERIFY(i > 0 || mkpath(many));
            NT_VERIFY(writeSilentWav(path, 20));
        }
        NT_VERIFY(writeSong(joinPath(wanted, "wanted.wav"), "Wanted Song"));
        NT_VERIFY(s.start(false));

        // Both requests travel in one write, so the first scan is still active
        // when the runtime reads the second.
        s.client.sendAsync("files-import-directory", {{"directory", many}});
        s.client.sendAsync("files-import-directory", {{"directory", wanted}});
        s.client.flush();
        const auto replies = s.client.readReplies(2);
        NT_COMPARE(replies.size(), std::size_t{2});
        NT_VERIFY2(jBool(replies.at(0), "ok") && jBool(replies.at(0), "started"), jDump(replies.at(0)));
        NT_VERIFY2(jBool(replies.at(1), "ok"), jDump(replies.at(1)));
        NT_VERIFY(s.idle());
        NT_COMPARE(s.songs("Wanted Song"), 0);
        NT_VERIFY2(!jBool(replies.at(1), "started", true), "The second folder was never scanned");
        NT_COMPARE(jStr(replies.at(1), "message"), std::string("A scan is already running."));

        const auto retry = s.client.request("files-import-directory", {{"directory", wanted}});
        NT_VERIFY2(jBool(retry, "started"), jDump(retry));
        NT_VERIFY(s.idle());
        NT_COMPARE(s.songs("Wanted Song"), 1);
    }

    void importOutsideTheSourcesOlderStorage()
    {
        Session s;
        NT_VERIFY(s.fx.seed());
        importOutsideTheSources(s, false);
    }

    void importOutsideTheSourcesSelectedGeneration()
    {
        Session s;
        NT_VERIFY(s.fx.seedCore(true));
        importOutsideTheSources(s, true);
    }
};

NT_MAIN(TestFilesImportReply)
