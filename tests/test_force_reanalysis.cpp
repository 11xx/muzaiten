#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Claim: the request that Force Re-analyze sends measures known songs again,
// and the one that Start Analysis sends leaves them alone.
class TestForceReanalysis final {
public:
    NT_SUITE(TestForceReanalysis)
        NT_CASE(requestMeasuresKnownSongsAgain)
    NT_END_SUITE()

    void requestMeasuresKnownSongsAgain()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        // The seeded songs are too short to measure.
        int frequency = 330;
        for (const std::string &song : {fx.track1Path, fx.track2Path, fx.track3Path}) {
            nt::ProcessSpec tone;
            tone.executable = "ffmpeg";
            tone.args = {"-v", "error", "-y", "-f", "lavfi", "-i",
                         "sine=frequency=" + std::to_string(frequency += 110) + ":duration=12", song};
            const auto made = nt::runProcess(tone);
            NT_VERIFY2(made.exitCode == 0, made.stderrData);
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const Json scan = client.request("library-scan-status");
            return !jBool(scan, "running", true) && jVal(scan, "last_outcome").is_object();
        }, 15000));
        const std::string store = joinPath(fx.dataDir, "features.sqlite");
        const auto analyze = [&](bool force) {
            const Json reply = client.request("analysis-start", {{"force", force}, {"power", 0}});
            NT_VERIFY2(jBool(reply, "started"), jDump(reply));
            NT_COMPARE(jBool(reply, "force"), force);
            NT_VERIFY(nt::waitFor([&] { return !jBool(client.request("analysis-status"), "running", true); }, 60000));
        };
        // Every song's stored energy.
        const auto energies = [&] {
            std::vector<std::string> rows;
            auto db = muzaiten::native::SqliteDb::open(store);
            NT_VERIFY(db.has_value());
            auto query = db->prepare("SELECT path || ' ' || energy FROM file_features ORDER BY path");
            NT_VERIFY(query.has_value());
            while (query->step().value_or(false)) rows.emplace_back(query->columnText(0));
            return rows;
        };

        analyze(false);
        const auto measured = energies();
        NT_COMPARE(measured.size(), std::size_t{3});
        {
            auto db = muzaiten::native::SqliteDb::open(store);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec("UPDATE file_features SET energy = 9").has_value());
        }
        const auto altered = energies();
        NT_VERIFY(altered != measured);

        analyze(false);
        NT_COMPARE(energies(), altered);
        analyze(true);
        NT_COMPARE(energies(), measured);
    }
};

NT_MAIN(TestForceReanalysis)
