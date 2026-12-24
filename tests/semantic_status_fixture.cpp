#include "features/ProviderClient.h"
#include "native/Fs.h"
#include "native/Json.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using muzaiten::native::Json;

std::string selfExecutablePath()
{
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string{} : self.string();
}

Json processIdentity()
{
    return Json::object({
        {"pid", static_cast<std::int64_t>(::getpid())},
        {"ppid", static_cast<std::int64_t>(::getppid())},
        {"pgid", static_cast<std::int64_t>(::getpgrp())},
    });
}

bool record(const std::filesystem::path &root, const std::string &name, const Json &object)
{
    const auto tmpPath = root / (name + ".tmp");
    const auto finalPath = root / name;
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        const std::string bytes = muzaiten::native::dumpJsonSafe(object);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, finalPath, ec);
    return !ec;
}

void hold(const std::filesystem::path &root, const std::string &latch)
{
    const auto latchPath = root / latch;
    std::error_code ec;
    while (!std::filesystem::exists(latchPath, ec)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void emitObject(const Json &object)
{
    std::cout << muzaiten::native::dumpJsonSafe(object) << '\n';
    std::cout.flush();
}

Json modelStatus()
{
    return Json::object({
        {"model", Json::object({
            {"source", "https://example.org/model"},
            {"license", "CC0-1.0"},
            {"approximate_bytes", static_cast<std::int64_t>(790'000'000)},
            {"cache_path", "/isolated/model-cache"},
            {"present", true},
            {"valid", true},
        })},
        {"model_extra_installed", true},
    });
}

bool envIsSet(const char *name)
{
    return std::getenv(name) != nullptr;
}

} // namespace

int main(int argc, char **argv)
{
    const char *rootEnv = std::getenv("MUZAITEN_SEMANTIC_FIXTURE_ROOT");
    if (rootEnv == nullptr || rootEnv[0] == '\0') {
        return 2;
    }
    const std::filesystem::path root(rootEnv);
    if (root == ".") {
        return 2;
    }

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    if (!args.empty() && args.front() == "features") {
        args.erase(args.begin());
    }
    const std::string cmd = args.empty() ? std::string{} : args.front();
    if (cmd == "sentinel") {
        if (!record(root, "sentinel.json", processIdentity())) {
            return 2;
        }
        hold(root, "sentinel-release");
        return 0;
    }
    if (cmd == "status" || cmd == "relay") {
        Json identity = processIdentity();
        Json argArray = Json::array();
        for (const auto &a : args) {
            argArray.push_back(a);
        }
        identity["args"] = std::move(argArray);
        if (!record(root, "helper.json", identity)) {
            return 2;
        }
        if (envIsSet("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH")) {
            hold(root, "helper-release");
        }
        const auto invocation = FeatureProvider::invoke(
            selfExecutablePath(),
            "status",
            {},
            cmd == "relay",
            [] { return false; },
            0);
        if (invocation.exitCode != 0) {
            return invocation.exitCode;
        }
        emitObject(Json::object({
            {"semantic", Json::object({
                {"state", "provider-ready"},
                {"provider", invocation.result},
            })},
        }));
        return 0;
    }
    if (args.size() == 2 && args[0] == "model" && args[1] == "download") {
        (void)record(root, "download.json", processIdentity());
        return 0;
    }
    if (!args.empty()) {
        return 2;
    }

    const std::string rawInput((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    const auto parsed = muzaiten::native::parseJsonObject(rawInput);
    const Json request = parsed ? *parsed : Json::object();
    const std::string operation = muzaiten::native::getString(request, "operation");
    const Json requestId = request.contains("request_id") ? request["request_id"] : Json(nullptr);

    Json result = Json::object();
    if (operation == "capabilities") {
        result = Json::object({
            {"capability", "clap"},
            {"protocol_versions", Json::array({1})},
            {"operations", Json::array({"status"})},
        });
    } else {
        std::signal(SIGTERM, SIG_IGN);
        if (!record(root, "provider.json", processIdentity())) {
            return 2;
        }
        hold(root, "provider-release");
        result = modelStatus();
    }
    if (envIsSet("MUZAITEN_SEMANTIC_FIXTURE_JSONL")) {
        emitObject(Json::object({
            {"protocol_version", 1},
            {"request_id", requestId},
            {"event", "phase"},
            {"phase", "fixture"},
        }));
    }
    emitObject(Json::object({
        {"protocol_version", 1},
        {"request_id", requestId},
        {"event", "result"},
        {"result", std::move(result)},
    }));
    return 0;
}
