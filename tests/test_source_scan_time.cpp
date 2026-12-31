#include "test_runtime_ipc_v2_common.h"

#include <ctime>

using namespace ipc_v2_test;

class TestSourceScanTime final {
public:
    NT_SUITE(TestSourceScanTime)
        NT_CASE(scanTimeIsANumberOfSeconds)
    NT_END_SUITE()

    void scanTimeIsANumberOfSeconds()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            ScanRoot unused;
            unused.name = "Never scanned";
            unused.path = joinPath(fx.tempDir.pathString(), "unused");
            unused.scanEnabled = false;
            Database db("add-root");
            NT_VERIFY(mkpath(unused.path) && db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY2(db.saveScanRoot(unused), db.lastError());
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const auto scanned = [&](std::string_view name) {
            for (const auto &root : jArr(client.request("library-roots-list"), "roots")) {
                if (jStr(asObj(root), "name") == name) return jVal(asObj(root), "last_scanned_at");
            }
            return Json("no such source");
        };

        const auto before = static_cast<std::int64_t>(std::time(nullptr));
        NT_VERIFY(jBool(client.request("library-scan-start"), "started"));
        NT_VERIFY(nt::waitFor([&] { return !jBool(client.request("library-scan-status"), "running", true); }, 15000));
        const auto after = static_cast<std::int64_t>(std::time(nullptr));

        const auto time = scanned("Synthetic");
        // The desktop reads a number and shows "Not scanned yet" for anything else.
        NT_VERIFY2(time.is_number_integer(), jDump(time));
        NT_VERIFY2(time.get<std::int64_t>() >= before && time.get<std::int64_t>() <= after, jDump(time));
        NT_VERIFY2(scanned("Never scanned") == Json(0), jDump(scanned("Never scanned")));
    }
};

NT_MAIN(TestSourceScanTime)
