#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

namespace {

// One write holds a page request and a change to the library behind it, so the
// change lands while the page is still being read.
void pageKeepsTheRevisionItWasAskedAt(RuntimeFixture &fx, const char *command)
{
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto revision = [&] {
        return jInt64(client.request("library-albums", {{"limit", 1}}), "revision");
    };
    int moved = 0;
    for (int round = 0; round < 6; ++round) {
        const auto before = revision();
        NT_VERIFY(before > 0);
        client.sendAsyncWithId(command, "page", {{"limit", 1}});
        client.sendAsyncWithId("rate", "rate", {{"path", fx.track1Path}, {"rating", round % 2 == 0 ? 80 : 60}});
        client.flush();
        Json page;
        Json rated;
        for (const auto &reply : client.readReplies(2)) {
            (jStr(reply, "request_id") == "page" ? page : rated) = reply;
        }
        NT_VERIFY2(jBool(rated, "ok"), jDump(rated));
        NT_VERIFY2(jBool(page, "ok"), jDump(page));
        NT_COMPARE(jInt64(page, "revision"), before);
        if (revision() > before) ++moved;
    }
    NT_COMPARE(moved, 6);
}

} // namespace

class TestLibraryPageRevision final {
public:
    NT_SUITE(TestLibraryPageRevision)
        NT_CASE(olderStorage)
        NT_CASE(selectedGeneration)
    NT_END_SUITE()

    void olderStorage()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        NT_VERIFY(fx.start());
        pageKeepsTheRevisionItWasAskedAt(fx, "library-tracks");
        pageKeepsTheRevisionItWasAskedAt(fx, "library-artists");
    }

    void selectedGeneration()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedCore(true));
        NT_VERIFY(fx.start(true));
        {
            JsonIpcClient client;
            NT_VERIFY(client.connectTo(fx.socketPath));
            NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
            NT_VERIFY(nt::waitFor([&] {
                const auto status = client.request("library-scan-status");
                return !jBool(status, "running") && jVal(status, "last_outcome").is_object();
            }, 15000));
        }
        pageKeepsTheRevisionItWasAskedAt(fx, "library-tracks");
        pageKeepsTheRevisionItWasAskedAt(fx, "library-artists");
    }
};

NT_MAIN(TestLibraryPageRevision)
