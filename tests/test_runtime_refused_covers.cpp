#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// A cover the signer turns down is settled once, not on every look at the album.
class RuntimeRefusedCoversTest final {
public:
    NT_SUITE(RuntimeRefusedCoversTest)
        NT_CASE(refusedCoverIsSignedOnce)
    NT_END_SUITE()

    void refusedCoverIsSignedOnce();
};

namespace {

// An uncompressed 24-bit BMP. The store shows it and the signer accepts only JPEG and PNG.
std::vector<std::uint8_t> makeBmp(std::uint32_t side)
{
    std::vector<std::uint8_t> out{'B', 'M'};
    const auto put = [&](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    const std::uint32_t pixels = side * side * 3;
    put(54 + pixels, 4);
    put(0, 4);
    put(54, 4);
    put(40, 4);
    put(side, 4);
    put(side, 4);
    put(1, 2);
    put(24, 2);
    put(0, 4);
    put(pixels, 4);
    for (int i = 0; i < 4; ++i) put(0, 4);
    for (std::uint32_t i = 0; i < pixels; ++i) out.push_back(static_cast<std::uint8_t>(i * 7));
    return out;
}

int countLines(const std::string &path)
{
    std::ifstream in(path);
    int lines = 0;
    for (std::string line; std::getline(in, line);) ++lines;
    return lines;
}

} // namespace

void RuntimeRefusedCoversTest::refusedCoverIsSignedOnce()
{
    using namespace muzaiten::domain;
    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    const auto bmp = makeBmp(160);
    NT_VERIFY(nt::writeFile(joinPath(fx.album1Dir, "cover.bmp"), std::span<const std::uint8_t>(bmp)));

    // Count helper processes without changing what they do.
    const std::string signer = envStr("MUZAITEN_ARTWORK_SIGNER_BIN");
    NT_VERIFY(!signer.empty());
    const std::string log = joinPath(fx.tempDir.pathString(), "signer.log");
    const std::string wrapper = joinPath(fx.tempDir.pathString(), "signer.sh");
    NT_VERIFY(nt::writeFile(wrapper, "#!/bin/sh\necho started >> '" + log + "'\nexec '" + signer + "'\n"));
    NT_VERIFY(::chmod(wrapper.c_str(), 0700) == 0);
    ::setenv("MUZAITEN_ARTWORK_SIGNER_BIN", wrapper.c_str(), 1);

    fx.selectEndpoint();
    ::setenv("MUZAITEN_STATE_ROOT", fx.stateRoot.c_str(), 1);
    ::setenv("MUZAITEN_STORE_GENERATION", "selected", 1);
    const auto generation = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(generation.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *generation);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request("hello", {{"client_id", "refused-covers"}}), "ok"));
    NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request("library-scan-status");
        return jBool(st, "ok") && !jBool(st, "running") && jVal(st, "last_outcome").is_object()
            && jInt(st, "pending_fill_count") == 0;
    }, 15000));

    const auto sync = [&] {
        return client.request("artwork-sync", {
            {"idle_ms", 250},
            {"items", Json::array({Json{
                {"key", "refused-cover"},
                {"source", "local"},
                {"priority", "critical"},
                {"tier", 256},
                {"file_path", fx.track1Path},
            }})},
        });
    };
    // Each look at the album offers its cover for signing.
    NT_VERIFY(nt::waitFor([&] {
        return jStr(findSyncResultByKey(sync(), "refused-cover"), "status") == "ready" && countLines(log) > 0;
    }, 10000));
    const auto looks = [&] {
        for (int i = 0; i < 4; ++i) {
            NT_WAIT(1100);
            NT_VERIFY(jBool(sync(), "ok"));
        }
        NT_WAIT(300);
    };
    looks();
    NT_COMPARE(countLines(log), 1);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

NT_MAIN(RuntimeRefusedCoversTest)
