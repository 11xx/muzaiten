#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class TestLinkRootFlags final {
public:
    NT_SUITE(TestLinkRootFlags)
        NT_CASE(aNewTargetReadsOnlyAndKeepsTheOtherSettings)
        NT_CASE(aNewLinkReadsOnly)
    NT_END_SUITE()

    void aNewTargetReadsOnlyAndKeepsTheOtherSettings()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-link-roots-apply",
            {{"old_prefix", "/old/music"}, {"new_prefix", fx.album1Dir}, {"name", "Archive"}, {"priority", 7},
             {"readable", false}, {"writable", true}, {"enabled", false}}), "ok"));

        // The desktop sends the two folders and nothing else.
        const auto moved = client.request("library-link-roots-apply",
            {{"old_prefix", "/old/music"}, {"new_prefix", fx.album2Dir}});
        NT_VERIFY2(jBool(moved, "ok"), jDump(moved));

        const auto row = onlyLink(client);
        NT_COMPARE(jStr(row, "new_prefix"), fx.album2Dir);
        NT_COMPARE(jStr(row, "name"), std::string("Archive"));
        NT_COMPARE(jInt(row, "priority"), 7);
        NT_VERIFY2(jVal(row, "writable") == Json(false), "Writing was allowed in a folder nobody allowed it for");
        NT_VERIFY2(jVal(row, "enabled") == Json(false), "The disabled link was turned on");
        NT_VERIFY2(jVal(row, "readable") == Json(false), "Reading through the link was turned on");

        // The same target keeps the permission, and a new one takes it when asked to.
        for (const auto &[target, writable] : {std::pair{fx.album2Dir, true}, std::pair{fx.album1Dir, true}}) {
            NT_VERIFY(jBool(client.request("library-link-roots-apply",
                {{"old_prefix", "/old/music"}, {"new_prefix", target}, {"writable", writable}}), "ok"));
            NT_VERIFY(jBool(client.request("library-link-roots-apply",
                {{"old_prefix", "/old/music"}, {"new_prefix", target}}), "ok"));
            NT_VERIFY(jVal(onlyLink(client), "writable") == Json(writable));
        }
    }

    void aNewLinkReadsOnly()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-link-roots-apply",
            {{"old_prefix", "/old/music"}, {"new_prefix", fx.album1Dir}}), "ok"));

        const auto row = onlyLink(client);
        NT_VERIFY(jBool(row, "readable") && jBool(row, "enabled"));
        NT_COMPARE(jVal(row, "writable"), Json(false));
    }

private:
    static Json onlyLink(JsonIpcClient &client)
    {
        const auto links = jArr(client.request("library-link-roots-list"), "link_roots");
        return links.size() == 1 ? asObj(links.at(0)) : Json::object();
    }
};

NT_MAIN(TestLinkRootFlags)
