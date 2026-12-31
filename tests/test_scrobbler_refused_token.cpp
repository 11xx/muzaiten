#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class ScrobblerRefusedTokenTest final {
public:
    NT_SUITE(ScrobblerRefusedTokenTest)
        NT_CASE(aRefusedTokenAddsNothing)
        NT_CASE(refusedCredentialsChangeNothing)
    NT_END_SUITE()

    struct Runtime {
        RuntimeFixture fx;
        JsonIpcClient client;

        Runtime()
        {
            NT_VERIFY(fx.seed());
            NT_VERIFY(fx.start());
            NT_VERIFY(client.connectTo(fx.socketPath));
            const Json hello = client.request("hello", {{"access_tier", "admin"}});
            NT_VERIFY2(jBool(hello, "ok"), jDump(hello).c_str());
        }

        Json destinations() { return jArr(client.request("scrobblers-status"), "destinations"); }

        Json destination(const std::string &id)
        {
            for (const Json &row : destinations()) {
                if (jStr(row, "id") == id) return row;
            }
            return Json::object();
        }
    };

    void aRefusedTokenAddsNothing()
    {
        Runtime rt;
        const auto before = rt.destinations().size();
        const Json refused = rt.client.request("scrobbler-add", {
            {"kind", "custom"}, {"name", "Home server"}, {"endpoint", "http://127.0.0.1:9/"},
            {"username", "listener"}, {"token", "first line\nsecond line"}, {"backend", "memory"},
        });
        NT_VERIFY2(!jBool(refused, "ok", true), jDump(refused).c_str());
        NT_COMPARE(jStr(refused, "code"), std::string("invalid-request"));
        NT_COMPARE(rt.destinations().size(), before);
    }

    void refusedCredentialsChangeNothing()
    {
        Runtime rt;
        const Json added = rt.client.request("scrobbler-add", {
            {"kind", "custom"}, {"name", "Home server"}, {"endpoint", "http://127.0.0.1:9/"}, {"username", "listener"},
        });
        NT_VERIFY2(jBool(added, "ok"), jDump(added).c_str());
        const std::string id = jStr(added, "id");
        const Json before = rt.destination(id);
        NT_VERIFY(!before.empty());

        for (const auto &[token, backend] : {std::pair{"first line\nsecond line", "memory"},
                                             std::pair{"single-line", "paper"}}) {
            const Json refused = rt.client.request("scrobbler-credentials-set", {
                {"id", id}, {"name", "Renamed"}, {"endpoint", "http://127.0.0.1:10/"}, {"username", "other"},
                {"token", token}, {"backend", backend},
            });
            NT_VERIFY2(!jBool(refused, "ok", true), jDump(refused).c_str());
            const Json after = rt.destination(id);
            for (const char *key : {"name", "endpoint", "api_root", "username"}) {
                NT_COMPARE(jDump(jVal(after, key)), jDump(jVal(before, key)));
            }
        }
    }
};

NT_MAIN(ScrobblerRefusedTokenTest)
