#include "cli/PortableCli.h"

#include "app/StoreGeneration.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableMatch.h"
#include "ipc/IpcSocket.h"
#include "ipc/PortableReply.h"
#include "musicdata/PortableInput.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Sockets.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>

namespace {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using muzaiten::native::Json;
namespace nj = muzaiten::native;

std::filesystem::path toPath(const std::string &value) { return std::filesystem::path(value); }

std::string takeFirst(std::vector<std::string> &v)
{
    std::string out = std::move(v.front());
    v.erase(v.begin());
    return out;
}

std::string absoluteNormalized(const std::string &value)
{
    if (value.empty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(value), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

int printResult(Json result, bool json)
{
    const bool ok = nj::findField(result, "error") == nullptr;
    result["ok"] = ok;
    if (json || ok) {
        const auto encoded = nj::dumpJsonSafe(result);
        std::printf("%s\n", encoded.c_str());
    } else {
        std::fprintf(stderr, "muzaiten: %s\n", nj::getString(result, "error").c_str());
    }
    return ok ? 0 : 1;
}

Json request(muzaiten::native::UnixClientSocket &socket, const char *verb, const Json &args)
{
    constexpr size_t kMaxPortableReplyBytes = 4 * 1024 * 1024;
    const Json payload{{"command", verb}, {"args", args}};
    const std::string encoded = nj::dumpJsonSafe(payload) + '\n';
    if (!socket.writeAll(encoded, 300000)) {
        return IpcSocket::portableError({CoreErrorCode::Storage, "No portable transfer reply from muzaiten"});
    }
    const auto line = socket.readLine(kMaxPortableReplyBytes, 300000);
    if (!line.has_value()) {
        if (socket.lastError() == muzaiten::native::SocketError::LineTooLong) {
            return IpcSocket::portableError({CoreErrorCode::Storage, "Portable transfer reply exceeded size limit"});
        }
        return IpcSocket::portableError({CoreErrorCode::Storage, "No portable transfer reply from muzaiten"});
    }
    const auto parsed = nj::parseJson(*line);
    if (!parsed || !parsed->is_object() || parsed->empty()) {
        return IpcSocket::portableError({CoreErrorCode::Storage, "Invalid portable transfer reply"});
    }
    return *parsed;
}

Json offline(const HistoryPath &selected, ImportPortable input)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    Json reply = Json::object();
    const auto finish = [&](const CoreResult<PortableImportOutcome> &result) {
        reply = result ? IpcSocket::portableReceipt(*result) : IpcSocket::portableError(result.error());
    };
    DomainCoordinator owner(selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        if (!opened) {
            finish(std::unexpected(opened.error()));
            owner.close([&] { loop.quit(); });
            return;
        }
        const auto submitted = owner.submit({}, std::move(input), [&](CoreResult<PortableImportOutcome> result) {
            finish(result);
            owner.close([&] { loop.quit(); });
        });
        if (!submitted) {
            finish(std::unexpected(submitted.error()));
            owner.close([&] { loop.quit(); });
        }
    });
    loop.run();
    return reply;
}

Json live(muzaiten::native::UnixClientSocket &socket, const HistoryPath &selected, const ImportPortable &input)
{
    Json args{
        {"store_generation", selected.corePath().generationId().text()},
        {"ancestors", static_cast<int64_t>(input.ancestors.size())},
    };
    const auto reply = request(socket, "portable-prepare", args);
    if (nj::findField(reply, "error") != nullptr) return reply;
    const std::string stage = nj::getString(reply, "stage");
    const std::string op = nj::getString(reply, "operation");
    if (!nj::getBool(reply, "ok", false) || !stage.starts_with('/') || op.empty())
        return IpcSocket::portableError({CoreErrorCode::Storage, "Invalid portable transfer reservation"});
    const std::filesystem::path directory(stage);
    const auto target = [&](std::size_t index) { return directory / std::to_string(index); };
    std::uint64_t remaining = PortableInputLimits{}.chainBytes;
    try {
        for (std::size_t i = 0; i < input.ancestors.size(); ++i)
            copyPortableInput(input.ancestors[i], target(i), remaining);
        copyPortableInput(input.file, target(input.ancestors.size()), remaining);
    } catch (const CodecError &error) {
        const std::string_view rule = error.what();
        const auto code = rule == "RESOURCE-REFUSED" ? CoreErrorCode::ResourceRefused
            : rule == "FRAME-IO" || rule == "TRANSFORM-IO" ? CoreErrorCode::Storage : CoreErrorCode::Rejected;
        return IpcSocket::portableError({code, error.what()});
    }
    args.erase("ancestors");
    args["operation"] = op;
    return request(socket, "portable-import", args);
}

} // namespace

int runPortableImport(std::vector<std::string> arguments, bool json)
{
    ImportPortable input;
    if (!arguments.empty()) input.file = toPath(takeFirst(arguments));
    while (!arguments.empty() && arguments.front() == "--base" && arguments.size() >= 2) {
        arguments.erase(arguments.begin());
        input.ancestors.push_back(toPath(takeFirst(arguments)));
    }
    if (input.file.empty() || !arguments.empty())
        return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
            "Usage: muzaiten import FILE [--base ROOT --base PREDECESSOR ...]"}), json);
    if (input.ancestors.size() > PortableInputLimits{}.ancestors)
        return printResult(IpcSocket::portableError({CoreErrorCode::ResourceRefused, "Too many bundle ancestors"}), json);

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected)
        return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
            "Select an isolated library to import portable data"}), json);

    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true));
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, 2000))
        return printResult(live(socket, *selected, input), json);
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return printResult(IpcSocket::portableError({CoreErrorCode::Storage, socket.lastErrorString()}), json);
    return printResult(offline(*selected, std::move(input)), json);
}

int runPortableExport(std::vector<std::string> arguments, bool json)
{
    const auto usage = [&] {
        return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
            "Usage: muzaiten export playlist ID FILE [--sharing [--include personal|unclassified ...]], export history LISTENER FILE [--history ID ...] [--sharing [--include personal|unclassified ...]], or export library FILE [--sharing [--include personal|unclassified ...]]"}), json);
    };
    const bool sharing = std::erase(arguments, "--sharing") != 0;
    bool includePersonal = false;
    bool includeUnclassified = false;
    std::vector<std::string> remaining;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == "--include") {
            if (!sharing || i + 1 >= arguments.size()) return usage();
            const auto &cls = arguments[++i];
            if (cls == "personal") includePersonal = true;
            else if (cls == "unclassified") includeUnclassified = true;
            else return usage();
        } else {
            remaining.push_back(std::move(arguments[i]));
        }
    }
    arguments = std::move(remaining);
    if (arguments.empty()) return usage();
    const auto kind = takeFirst(arguments);
    const bool playlist = kind == "playlist", history = kind == "history";
    if ((!playlist && !history && kind != "library") || arguments.size() < (playlist || history ? 2u : 1u))
        return usage();
    const auto selection = playlist || history ? takeFirst(arguments) : std::string{};
    const auto file = absoluteNormalized(takeFirst(arguments));
    ExportPortable output{playlist ? Carrier::Mzt : history ? Carrier::Mhm : Carrier::Mlb,
        toPath(file), selection, {}, sharing, {}, includePersonal, includeUnclassified};
    Json histories = Json::array();
    while (history && !arguments.empty() && arguments.front() == "--history" && arguments.size() >= 2) {
        arguments.erase(arguments.begin());
        const auto id = takeFirst(arguments);
        histories.push_back(id);
        output.histories.push_back(id);
    }
    if (!arguments.empty() || histories.size() > 128) return usage();

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
        "Select an isolated library to export portable data"}), json);
    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true));
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, 2000)) {
        const Json args{
            {"store_generation", selected->corePath().generationId().text()},
            {"format", playlist ? "mzt" : history ? "mhm" : "mlb"},
            {"file", file},
            {"selection", selection},
            {"histories", histories},
            {"sharing", sharing},
            {"include_personal", includePersonal},
            {"include_unclassified", includeUnclassified},
        };
        return printResult(request(socket, "portable-export", args), json);
    }
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return printResult(IpcSocket::portableError({CoreErrorCode::Storage, socket.lastErrorString()}), json);

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    Json reply = Json::object();
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        const auto finish = [&](const CoreResult<PairedCut> &result) {
            reply = result ? Json{{"written", true}} : IpcSocket::portableError(result.error());
            owner.close([&] { loop.quit(); });
        };
        if (!opened) return finish(std::unexpected(opened.error()));
        const auto submitted = owner.submit({}, std::move(output), finish);
        if (!submitted) finish(std::unexpected(submitted.error()));
    });
    loop.run();
    return printResult(reply, json);
}

int runPortableMatches(std::vector<std::string> arguments, bool json, bool decision)
{
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
        "Select an isolated library to inspect recording matches"}), json);
    if (!decision && arguments.size() == 1) {
        const auto result = portableMatches(selected->corePath(), arguments.front());
        if (!result) return printResult(IpcSocket::portableError(result.error()), json);
        Json offers = Json::array();
        for (const auto &item : *result) {
            offers.push_back(Json{
                {"recording", item.recording},
                {"other", item.other},
                {"basis", item.basis},
                {"label", item.label.empty() ? item.basis : item.label},
                {"withdraw", item.withdraw},
            });
        }
        return printResult(Json{{"matches", std::move(offers)}}, json);
    }
    if (!decision || arguments.size() != 4 || (arguments.front() != "accept"
            && arguments.front() != "withdraw"))
        return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
            "Usage: muzaiten matches RECORDING or muzaiten match accept|withdraw RECORDING OTHER BASIS"}), json);

    const bool withdraw = arguments.front() == "withdraw";
    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true));
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, 2000)) {
        const Json args{
            {"store_generation", selected->corePath().generationId().text()},
            {"recording", arguments[1]},
            {"other", arguments[2]},
            {"basis", arguments[3]},
            {"withdraw", withdraw},
        };
        return printResult(request(socket, "portable-match", args), json);
    }
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return printResult(IpcSocket::portableError({CoreErrorCode::Storage, socket.lastErrorString()}), json);

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    Json reply = Json::object();
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        const auto close = [&](Json result) {
            reply = std::move(result);
            owner.close([&] { loop.quit(); });
        };
        if (!opened) return close(IpcSocket::portableError(opened.error()));
        const PortableMatch choice{arguments[1], arguments[2], arguments[3], withdraw, {}};
        auto command = portableMatchCommand(selected->corePath(), choice);
        if (!command) return close(IpcSocket::portableError(command.error()));
        const auto revision = command->id;
        const auto sent = owner.submit({}, std::move(*command), [close, revision](CoreResult<CoreCommandOutcome> result) {
            close(result ? Json{{"revision", revision}} : IpcSocket::portableError(result.error()));
        });
        if (!sent) close(IpcSocket::portableError(sent.error()));
    });
    loop.run();
    return printResult(reply, json);
}

int runPortableProposals(std::vector<std::string> arguments, bool json)
{
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    if (!selected) return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
        "Select an isolated library to inspect imported orders"}), json);
    if (arguments.size() == 1) {
        const auto result = portableOrderProposals(*selected, arguments.front());
        if (!result) return printResult(IpcSocket::portableError(result.error()), json);
        Json entries = Json::array();
        for (const auto &item : *result) {
            entries.push_back(Json{
                {"digest", item.digest},
                {"revision", item.revision},
                {"occurrences", static_cast<int64_t>(item.occurrences)},
                {"retired", item.retired},
            });
        }
        return printResult(Json{{"orders", std::move(entries)}}, json);
    }
    if (arguments.size() == 2 || arguments.size() == 3) {
        std::uint64_t first = 0;
        bool valid = true;
        if (arguments.size() == 3) {
            const auto &raw = arguments[2];
            const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), first, 10);
            valid = (ec == std::errc{} && ptr == raw.data() + raw.size());
        }
        if (valid) {
            const auto result = portableProposalOrder(*selected, arguments[0], arguments[1], first);
            if (!result) return printResult(IpcSocket::portableError(result.error()), json);
            Json entries = Json::array();
            for (const auto &item : *result) {
                entries.push_back(Json{
                    {"place", static_cast<int64_t>(item.place)},
                    {"occurrence", std::string(textMember(item.body, "id"))},
                    {"recording", std::string(textMember(item.body, "recording"))},
                });
            }
            return printResult(Json{{"occurrences", std::move(entries)}}, json);
        }
    }
    return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
        "Usage: muzaiten proposals PLAYLIST [DIGEST [FIRST]]"}), json);
}
