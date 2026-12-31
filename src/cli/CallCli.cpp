#include "cli/CallCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "domain/CoreStore.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "native/Json.h"
#include "native/Sockets.h"

#include <charconv>
#include <cstdio>
#include <format>
#include <utility>

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {

constexpr int connectTimeoutMs = 2000;
constexpr int maxTimeoutMs = 60 * 60 * 1000;
constexpr std::size_t maxReplyBytes = 64 * 1024 * 1024;

int refuse(const std::string &message)
{
    std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
    return 1;
}

std::string readInput()
{
    std::string text;
    char buffer[8192];
    for (std::size_t got = 0; (got = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0;) text.append(buffer, got);
    return text;
}

} // namespace

int runCall(std::vector<std::string> arguments)
{
    bool readOnly = false;
    int timeoutMs = 30000;
    while (!arguments.empty() && arguments.front().starts_with("--")) {
        const std::string option = arguments.front();
        arguments.erase(arguments.begin());
        if (option == "--list" && arguments.empty()) {
            using enum muzaiten::ipc::CommandCategory;
            for (const auto category : {SemanticRead, SemanticWrite}) {
                for (const auto name : muzaiten::ipc::semanticCommands(category))
                    std::printf("%s\t%.*s\n", category == SemanticRead ? "read" : "change",
                                static_cast<int>(name.size()), name.data());
            }
            return 0;
        }
        if (option == "--read-only") {
            readOnly = true;
        } else if (option == "--timeout" && !arguments.empty()) {
            const std::string value = arguments.front();
            arguments.erase(arguments.begin());
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), timeoutMs);
            if (error != std::errc{} || end != value.data() + value.size() || timeoutMs < 1 || timeoutMs > maxTimeoutMs)
                return refuse("call --timeout needs 1 to 3600000 ms");
        } else {
            return refuse(std::format("unknown call option \"{}\"", option));
        }
    }
    if (arguments.empty() || arguments.size() > 2)
        return refuse("Usage: muzaiten call [--read-only] [--timeout MS] COMMAND [JSON | -], or muzaiten call --list");

    Json args = Json::object();
    if (arguments.size() == 2) {
        const auto parsed = nj::parseJson(arguments.back() == "-" ? readInput() : arguments.back());
        if (!parsed || !parsed->is_object()) return refuse("call needs its values as one JSON object");
        args = *parsed;
    }
    const auto generation = StoreGeneration::process();
    if (const auto core = generation.selectedCore(); core && !args.contains("store_generation"))
        args["store_generation"] = core->generationId().text();
    Json request{{"command", arguments.front()}, {"args", std::move(args)}};
    if (readOnly) request["tier"] = "diagnostic";

    const std::string path = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true));
    nj::UnixClientSocket socket;
    if (!socket.connect(path, connectTimeoutMs))
        return refuse(std::format("cannot connect to {} (is muzaiten running?)", path));
    if (!socket.writeAll(nj::dumpJsonSafe(request) + '\n', timeoutMs)) return refuse("no reply from muzaiten");
    const auto line = socket.readLine(maxReplyBytes, timeoutMs);
    if (!line) return refuse("no reply from muzaiten");
    const auto reply = nj::parseJson(*line);
    if (!reply || !reply->is_object()) return refuse("muzaiten sent a reply that is not JSON");
    std::puts(nj::dumpJsonSafe(*reply).c_str());
    return nj::getBool(*reply, "ok") ? 0 : 1;
}
