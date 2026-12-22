#include "app/AppCore.h"

#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/PortableMatch.h"
#include "ipc/IpcServer.h"
#include "ipc/PortableReply.h"
#include "musicdata/PortableInput.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/ThreadPool.h"

#include <QJsonArray>

#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace muzaiten::domain;
constexpr std::string_view prefix = "portable-transfer-";
std::filesystem::path path(const QString &value) { return std::filesystem::path(value.toStdString()); }
}

void AppCore::importPortable(muzaiten::native::AliveToken requester, ImportPortable command, DomainCoordinator::PortableReply reply)
{
    if (!m_catalogueOwner || !m_selectedHistory || m_shutdownStarted) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "Select an isolated library to import portable data"}));
        return;
    }
    const auto submitted = m_catalogueOwner->submit(std::move(requester), std::move(command), reply);
    if (!submitted) reply(std::unexpected(submitted.error()));
}

void AppCore::exportPortable(muzaiten::native::AliveToken requester, ExportPortable command, std::function<void(QJsonObject)> reply)
{
    if (!m_catalogueOwner || !m_selectedHistory || m_shutdownStarted) {
        reply(IpcSocket::portableError({CoreErrorCode::Unopened, "Select an isolated library to export portable data"}));
        return;
    }
    const auto sent = m_catalogueOwner->submit(std::move(requester), std::move(command), [reply](CoreResult<PairedCut> result) {
        reply(result ? QJsonObject{{QStringLiteral("written"), true}} : IpcSocket::portableError(result.error()));
    });
    if (!sent) reply(IpcSocket::portableError(sent.error()));
}

void AppCore::matchPortable(muzaiten::native::AliveToken requester, PortableMatch match, std::function<void(QJsonObject)> reply)
{
    if (!m_catalogueOwner || !m_selectedHistory || m_shutdownStarted) {
        reply(IpcSocket::portableError({CoreErrorCode::Unopened, "Select an isolated library to match recordings"}));
        return;
    }
    auto command = portableMatchCommand(m_selectedHistory->corePath(), match);
    if (!command) {
        reply(IpcSocket::portableError(command.error()));
        return;
    }
    const auto revision = QString::fromStdString(command->id);
    const auto sent = m_catalogueOwner->submit(std::move(requester), std::move(*command), [reply, revision](CoreResult<CoreCommandOutcome> result) {
        reply(result ? QJsonObject{{QStringLiteral("revision"), revision}} : IpcSocket::portableError(result.error()));
    });
    if (!sent) reply(IpcSocket::portableError(sent.error()));
}

QJsonObject AppCore::handlePortableIpc(const QString &command, const QJsonObject &args)
{
    const auto error = [](CoreErrorCode code, const char *message) {
        return IpcSocket::portableError({code, message});
    };
    if (!m_catalogueOwner || !m_selectedHistory || !args.contains(QStringLiteral("store_generation")))
        return error(CoreErrorCode::Unopened, "Select the same isolated library as the running application");
    const quint64 requester = m_ipc->requester();
    if (requester == 0) return error(CoreErrorCode::Unopened, "Portable transfer requires a live connection");

    if (command == QLatin1String("portable-matches")) {
        const auto recording = args.value(QStringLiteral("recording")).toString();
        if (recording.isEmpty() || recording.size() > 128)
            return error(CoreErrorCode::Rejected, "Invalid recording selection");
        auto reply = m_ipc->deferReply();
        if (!reply) return error(CoreErrorCode::Busy, "Deferred IPC reply is unavailable");
        using Matches = CoreResult<std::vector<PortableMatch>>;
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        muzaiten::native::ThreadPool::global().submitTo(
            loop,
            m_alive.token(),
            [selected = m_selectedHistory, recording = recording.toStdString()]() -> Matches {
                return portableMatches(selected->corePath(), recording);
            },
            [reply = std::move(reply)](Matches options) mutable {
                if (!options) {
                    reply(IpcSocket::portableError(options.error()));
                    return;
                }
                QJsonArray matches;
                for (const auto &option : *options) {
                    matches.append(QJsonObject{
                        {QStringLiteral("other"), QString::fromStdString(option.other)},
                        {QStringLiteral("basis"), QString::fromStdString(option.basis)},
                        {QStringLiteral("label"), QString::fromStdString(option.label)},
                        {QStringLiteral("withdraw"), option.withdraw},
                    });
                }
                reply({{QStringLiteral("matches"), matches}});
            });
        return {};
    }

    if (command == QLatin1String("portable-match")) {
        const auto recording = args.value(QStringLiteral("recording")).toString();
        const auto other = args.value(QStringLiteral("other")).toString();
        const auto basis = args.value(QStringLiteral("basis")).toString();
        if (recording.size() > 128 || other.size() > 128 || basis.size() > 256)
            return error(CoreErrorCode::ResourceRefused, "Portable match request is too large");
        auto reply = m_ipc->deferReply();
        if (!reply) return error(CoreErrorCode::Busy, "Deferred IPC reply is unavailable");
        matchPortable(m_alive.token(), {recording.toStdString(), other.toStdString(), basis.toStdString(),
            args.value(QStringLiteral("withdraw")).toBool(), {}}, std::move(reply));
        return {};
    }

    if (command == QLatin1String("portable-export")) {
        using muzaiten::musicdata::Carrier;
        const auto kind = args.value(QStringLiteral("format")).toString();
        const auto file = args.value(QStringLiteral("file")).toString();
        auto selection = args.value(QStringLiteral("selection")).toString();
        const auto histories = args.value(QStringLiteral("histories")).toArray();
        if (!file.startsWith(QLatin1Char('/')) || file.contains(QChar::Null) || file.size() > 4096
            || selection.size() > 128 || histories.size() > 128
            || (kind != QLatin1String("mzt") && kind != QLatin1String("mhm") && kind != QLatin1String("mlb")))
            return error(CoreErrorCode::Rejected, "Invalid portable export selection");
        const bool sharing = args.value(QStringLiteral("sharing")).toBool();
        const bool includePersonal = args.value(QStringLiteral("include_personal")).toBool();
        const bool includeUnclassified = args.value(QStringLiteral("include_unclassified")).toBool();
        if (!sharing && (includePersonal || includeUnclassified))
            return error(CoreErrorCode::Rejected, "Sharing options require sharing export");
        if (kind == QLatin1String("mhm") && selection.isEmpty()) {
            const auto history = HistoryStore::open(*m_selectedHistory);
            if (!history) return IpcSocket::portableError(history.error());
            const auto installation = history->installation();
            if (!installation) return IpcSocket::portableError(installation.error());
            selection = QString::fromStdString(installation->listener);
        }
        ExportPortable output{kind == QLatin1String("mzt") ? Carrier::Mzt
            : kind == QLatin1String("mhm") ? Carrier::Mhm : Carrier::Mlb,
            path(file), selection.toStdString(), {}, sharing, {},
            includePersonal, includeUnclassified};
        for (const auto &value : histories) {
            if (value.toString().isEmpty() || value.toString().size() > 128)
                return error(CoreErrorCode::Rejected, "Invalid portable history selection");
            output.histories.push_back(value.toString().toStdString());
        }
        auto reply = m_ipc->deferReply();
        if (!reply) return error(CoreErrorCode::Busy, "Deferred IPC reply is unavailable");
        exportPortable(m_alive.token(), std::move(output), std::move(reply));
        return {};
    }

    if (command == QLatin1String("portable-prepare")) {
        if (!m_portableActive.expired())
            return error(CoreErrorCode::Busy, "A portable transfer is already active");
        const auto count = args.value(QStringLiteral("ancestors")).toInt(-1);
        if (count < 0 || std::size_t(count) > muzaiten::musicdata::PortableInputLimits{}.ancestors)
            return error(CoreErrorCode::ResourceRefused, "Too many bundle ancestors");

        const auto stateDir = std::filesystem::path(AppPaths::stateDir(m_stores.profile(), true).toStdString());
        const auto name = stateDir / "portable-transfers";
        if (::mkdir(name.c_str(), 0700) != 0 && errno != EEXIST)
            return error(CoreErrorCode::Storage, "Cannot create the portable transfer directory");
        struct stat info{};
        if (::lstat(name.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid()
            || (info.st_mode & 0077))
            return error(CoreErrorCode::UnsafePath, "Unsafe portable transfer directory");

        // The socket owner is the only allocator under this directory.
        // An interrupted transfer can leave its numbered payloads behind.
        DIR *transfersDir = ::opendir(name.c_str());
        if (!transfersDir)
            return error(CoreErrorCode::Storage, "Cannot clear the interrupted portable transfer");
        std::vector<std::string> staleDirs;
        while (const dirent *ent = ::readdir(transfersDir)) {
            const std::string_view entryName(ent->d_name);
            if (entryName.size() != prefix.size() + 6 || !entryName.starts_with(prefix)) continue;
            struct stat entrySt{};
            const auto entryPath = name / entryName;
            if (::lstat(entryPath.c_str(), &entrySt) == 0 && S_ISDIR(entrySt.st_mode)) {
                staleDirs.emplace_back(entryName);
            }
        }
        ::closedir(transfersDir);

        for (const auto &entry : staleDirs) {
            const auto interruptedPath = name / entry;
            DIR *subDir = ::opendir(interruptedPath.c_str());
            if (!subDir)
                return error(CoreErrorCode::Storage, "Cannot clear the interrupted portable transfer");
            std::vector<std::string> subFiles;
            while (const dirent *ent = ::readdir(subDir)) {
                const std::string_view subName(ent->d_name);
                if (subName == "." || subName == "..") continue;
                subFiles.emplace_back(subName);
            }
            ::closedir(subDir);
            for (const auto &subName : subFiles) {
                const QString qSub = QString::fromStdString(subName);
                bool numeric = false;
                const auto number = qSub.toInt(&numeric);
                const auto filePath = interruptedPath / subName;
                struct stat fileSt{};
                if (!numeric || number < 0 || std::size_t(number) > muzaiten::musicdata::PortableInputLimits{}.ancestors
                    || qSub != QString::number(number)
                    || ::lstat(filePath.c_str(), &fileSt) != 0 || !S_ISREG(fileSt.st_mode)
                    || ::unlink(filePath.c_str()) != 0)
                    return error(CoreErrorCode::Storage, "Cannot clear the interrupted portable transfer");
            }
            if (::rmdir(interruptedPath.c_str()) != 0)
                return error(CoreErrorCode::Storage, "Cannot clear the interrupted portable transfer");
        }
        auto created = muzaiten::native::ScopedTempDir::create(name, prefix);
        if (!created || !created->isValid())
            return error(CoreErrorCode::Storage, "Cannot create a private portable transfer");
        auto transfer = std::make_shared<muzaiten::native::ScopedTempDir>(std::move(*created));
        m_portableAncestors = count;
        m_portableRequester = requester;
        m_portableActive = m_portableTransfer = transfer;
        const auto release = [this, owned = std::weak_ptr(transfer)] {
            if (const auto current = owned.lock(); current && current == m_portableTransfer) {
                m_portableTransfer.reset();
                m_portableRequester = 0;
                m_portableDisconnectConn.disconnect();
            }
        };
        m_portableDisconnectConn = m_ipc->clientDisconnected.connectScoped(
            m_alive.token(), [requester, release](quint64 disconnectedId) {
                if (disconnectedId == requester) release();
            });
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        loop.scheduleAfter(std::chrono::minutes(5), [alive = m_alive.token(), release] {
            if (alive) release();
        });
        return {{QStringLiteral("stage"), QString::fromStdString(transfer->path().string())},
            {QStringLiteral("operation"), QString::fromStdString(transfer->path().filename().string())}};
    }

    if (!m_portableTransfer || requester != m_portableRequester
        || args.value(QStringLiteral("operation")).toString() != QString::fromStdString(m_portableTransfer->path().filename().string()))
        return error(CoreErrorCode::WrongOwner, "Portable transfer does not belong to this connection");
    if (args.value(QStringLiteral("cancel")).toBool()) {
        m_portableTransfer.reset();
        m_portableRequester = 0;
        m_portableDisconnectConn.disconnect();
        return {{QStringLiteral("cancelled"), true}};
    }
    ImportPortable input;
    try {
        const auto file = [&](int i) {
            const auto name = m_portableTransfer->path() / std::to_string(i);
            const auto info = StorePaths::privateFile(name);
            if (!info || (info->st_mode & 0077))
                throw StorePaths::Refusal(QString::fromStdString(name.string()), QStringLiteral("Portable transfer file is missing or unsafe"));
            return name;
        };
        for (int i = 0; i < m_portableAncestors; ++i) input.ancestors.push_back(file(i));
        input.file = file(m_portableAncestors);
    } catch (const StorePaths::Refusal &refusal) {
        return IpcSocket::portableError({CoreErrorCode::UnsafePath, refusal.what()});
    }
    auto reply = m_ipc->deferReply();
    if (!reply) return error(CoreErrorCode::Busy, "Deferred IPC reply is unavailable");
    m_portableRequester = 0;
    m_portableDisconnectConn.disconnect();
    importPortable(m_alive.token(), std::move(input),
        [transfer = std::exchange(m_portableTransfer, {}), reply = std::move(reply)](auto result) mutable {
            transfer.reset();
            reply(result ? IpcSocket::portableReceipt(*result) : IpcSocket::portableError(result.error()));
        });
    return {};
}
