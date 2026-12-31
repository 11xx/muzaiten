#include "test_runtime_ipc_v2_common.h"

#include <ctime>

using namespace ipc_v2_test;

class TestSourceScanTime final {
public:
    NT_SUITE(TestSourceScanTime)
        NT_CASE(scanTimeIsANumberOfSeconds)
        NT_CASE(coreRecordsTheLastScanOfEveryFolder)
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

    void coreRecordsTheLastScanOfEveryFolder()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        const std::string drive = joinPath(fx.tempDir.pathString(), "drive");
        {
            ScanRoot root;
            root.name = "Drive";
            root.path = drive;
            Database db("add-core-root");
            NT_VERIFY(mkpath(drive) && db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY2(db.saveScanRoot(root), db.lastError());
        }
        NT_VERIFY(std::filesystem::remove(drive));
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const auto folder = [&](std::string_view name) {
            for (const auto &root : jArr(client.request("library-roots-list"), "roots"))
                if (jStr(root, "name") == name) return root;
            return Json::object();
        };
        const auto scan = [&] {
            return jBool(client.request("library-scan-start"), "started")
                && nt::waitFor([&] { return jBool(client.request("library-scan-status"), "idle"); }, 20000);
        };
        NT_COMPARE(jVal(folder("Slice2Core"), "last_scanned_at"), Json(0));

        const auto before = static_cast<std::int64_t>(std::time(nullptr));
        NT_VERIFY(scan());
        const Json good = folder("Slice2Core");
        NT_VERIFY2(jVal(good, "last_scanned_at").is_number_integer()
            && jVal(good, "last_scanned_at").get<std::int64_t>() >= before, jDump(good));
        NT_COMPARE(jStr(good, "last_error"), std::string());
        const Json missing = folder("Drive");
        NT_VERIFY2(!jStr(missing, "last_error").empty(), jDump(missing));

        // A later good scan takes the error away.
        NT_VERIFY(mkpath(drive));
        NT_VERIFY(scan());
        NT_COMPARE(jStr(folder("Drive"), "last_error"), std::string());
    }
};

NT_MAIN(TestSourceScanTime)
