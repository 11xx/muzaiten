#include "cli/PortableCli.h"

#include "app/StoreGeneration.h"
#include "core/JsonQt.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableMatch.h"
#include "ipc/IpcSocket.h"
#include "ipc/PortableReply.h"
#include "musicdata/PortableInput.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Sockets.h"

#include <cstdio>
#include <filesystem>

namespace {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

std::filesystem::path path(const QString &value) { return std::filesystem::path(value.toStdString()); }

QString absoluteNormalized(const QString &value)
{
    if (value.isEmpty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(value.toStdString()), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
}

int printResult(Json result, bool json)
{
    const bool ok = !jsonqt::hasField(result, "error");
    result["ok"] = ok;
    if (json || ok) {
        const auto encoded = muzaiten::native::dumpJsonSafe(result);
        std::printf("%s\n", encoded.c_str());
    } else {
        std::fprintf(stderr, "muzaiten: %s\n", qPrintable(jsonqt::qstr(result, "error")));
    }
    return ok ? 0 : 1;
}

Json request(muzaiten::native::UnixClientSocket &socket, const char *verb, const Json &args)
{
    constexpr size_t kMaxPortableReplyBytes = 4 * 1024 * 1024;
    const Json payload{{"command", verb}, {"args", args}};
    const std::string encoded = muzaiten::native::dumpJsonSafe(payload) + '\n';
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
    const auto parsed = muzaiten::native::parseJson(*line);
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
    if (jsonqt::hasField(reply, "error")) return reply;
    const QString stage = jsonqt::qstr(reply, "stage");
    const QString op = jsonqt::qstr(reply, "operation");
    if (!jsonqt::boolField(reply, "ok") || !stage.startsWith(QLatin1Char('/')) || op.isEmpty())
        return IpcSocket::portableError({CoreErrorCode::Storage, "Invalid portable transfer reservation"});
    const std::filesystem::path directory(stage.toStdString());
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
    args["operation"] = jsonqt::jstr(op);
    return request(socket, "portable-import", args);
}

}

int runPortableImport(QStringList arguments, bool json)
{
    ImportPortable input;
    if (!arguments.isEmpty()) input.file = path(arguments.takeFirst());
    while (!arguments.isEmpty() && arguments.front() == QLatin1String("--base") && arguments.size() >= 2) {
        arguments.removeFirst();
        input.ancestors.push_back(path(arguments.takeFirst()));
    }
    if (input.file.empty() || !arguments.isEmpty())
        return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
            "Usage: muzaiten import FILE [--base ROOT --base PREDECESSOR ...]"}), json);
    if (input.ancestors.size() > PortableInputLimits{}.ancestors)
        return printResult(IpcSocket::portableError({CoreErrorCode::ResourceRefused, "Too many bundle ancestors"}), json);

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected)
        return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
            "Select an isolated library to import portable data"}), json);

    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true)).toStdString();
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, 2000))
        return printResult(live(socket, *selected, input), json);
    if (socket.lastError() != muzaiten::native::SocketError::NotFound
        && socket.lastError() != muzaiten::native::SocketError::Refused)
        return printResult(IpcSocket::portableError({CoreErrorCode::Storage, socket.lastErrorString()}), json);
    return printResult(offline(*selected, std::move(input)), json);
}

int runPortableExport(QStringList arguments, bool json)
{
    const auto usage = [&] {
        return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
            "Usage: muzaiten export playlist ID FILE [--sharing [--include personal|unclassified ...]], export history LISTENER FILE [--history ID ...] [--sharing [--include personal|unclassified ...]], or export library FILE [--sharing [--include personal|unclassified ...]]"}), json);
    };
    const bool sharing = arguments.removeAll(QStringLiteral("--sharing")) != 0;
    bool includePersonal = false;
    bool includeUnclassified = false;
    QStringList remaining;
    for (int i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == QLatin1String("--include")) {
            if (!sharing || i + 1 >= arguments.size()) return usage();
            const auto cls = arguments[++i];
            if (cls == QLatin1String("personal")) includePersonal = true;
            else if (cls == QLatin1String("unclassified")) includeUnclassified = true;
            else return usage();
        } else {
            remaining.push_back(arguments[i]);
        }
    }
    arguments = std::move(remaining);
    if (arguments.isEmpty()) return usage();
    const auto kind = arguments.takeFirst();
    const bool playlist = kind == QLatin1String("playlist"), history = kind == QLatin1String("history");
    if ((!playlist && !history && kind != QLatin1String("library")) || arguments.size() < (playlist || history ? 2 : 1))
        return usage();
    const auto selection = playlist || history ? arguments.takeFirst() : QString{};
    const auto file = absoluteNormalized(arguments.takeFirst());
    ExportPortable output{playlist ? Carrier::Mzt : history ? Carrier::Mhm : Carrier::Mlb,
        path(file), selection.toStdString(), {}, sharing, {}, includePersonal, includeUnclassified};
    Json histories = Json::array();
    while (history && !arguments.isEmpty() && arguments.front() == QLatin1String("--history") && arguments.size() >= 2) {
        arguments.removeFirst();
        const auto id = arguments.takeFirst();
        const std::string idStr = id.toStdString();
        histories.push_back(idStr);
        output.histories.push_back(idStr);
    }
    if (!arguments.isEmpty() || histories.size() > 128) return usage();

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
        "Select an isolated library to export portable data"}), json);
    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true)).toStdString();
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, 2000)) {
        const Json args{
            {"store_generation", selected->corePath().generationId().text()},
            {"format", playlist ? "mzt" : history ? "mhm" : "mlb"},
            {"file", jsonqt::jstr(file)},
            {"selection", jsonqt::jstr(selection)},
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

int runPortableMatches(QStringList arguments, bool json, bool decision)
{
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
        "Select an isolated library to inspect recording matches"}), json);
    if (!decision && arguments.size() == 1) {
        const auto result = portableMatches(selected->corePath(), arguments.front().toStdString());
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
    if (!decision || arguments.size() != 4 || (arguments.front() != QLatin1String("accept")
            && arguments.front() != QLatin1String("withdraw")))
        return printResult(IpcSocket::portableError({CoreErrorCode::Rejected,
            "Usage: muzaiten matches RECORDING or muzaiten match accept|withdraw RECORDING OTHER BASIS"}), json);

    const bool withdraw = arguments.front() == QLatin1String("withdraw");
    const std::string encodedSock = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true)).toStdString();
    muzaiten::native::UnixClientSocket socket;
    if (socket.connect(encodedSock, 2000)) {
        const Json args{
            {"store_generation", selected->corePath().generationId().text()},
            {"recording", jsonqt::jstr(arguments[1])},
            {"other", jsonqt::jstr(arguments[2])},
            {"basis", jsonqt::jstr(arguments[3])},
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
        const PortableMatch choice{arguments[1].toStdString(), arguments[2].toStdString(), arguments[3].toStdString(), withdraw, {}};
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

int runPortableProposals(QStringList arguments, bool json)
{
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedCore();
    if (!selected) return printResult(IpcSocket::portableError({CoreErrorCode::Unopened,
        "Select an isolated library to inspect imported orders"}), json);
    if (arguments.size() == 1) {
        const auto result = portableOrderProposals(*selected, arguments.front().toStdString());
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
        bool valid = true;
        const auto first = arguments.size() == 3 ? arguments[2].toULongLong(&valid) : 0;
        if (valid) {
            const auto result = portableProposalOrder(*selected, arguments[0].toStdString(), arguments[1].toStdString(), first);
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
