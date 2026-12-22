#include "app/DesktopControl.h"
#include "app/TimingControl.h"
#include "core/QtEventLoopBridge.h"
#include "core/RuntimeIdentity.h"
#include "core/TimingHistory.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "native/EventLoop.h"
#include "playback/SilentOutput.h"
#include <QCoreApplication>
#include <QJsonArray>
#include <QPointer>
#include <memory>
#include <optional>

using namespace Qt::StringLiterals;

namespace {
QJsonObject error(const QString &message) { return {{u"error"_s, message}}; }
}

DesktopControl::DesktopControl(QString stateDir, QString generation)
    : m_stateDir(std::move(stateDir)), m_generation(std::move(generation))
{
    m_server.setHandler([this](const QString &cmd, const QJsonObject &args) { return handle(cmd, args); });
}

bool DesktopControl::listen()
{
    if (!m_server.listenForDesktop(m_stateDir)) return false;
    m_remoteRuntime = false;
    m_runtimeSocket.clear();
    return true;
}

bool DesktopControl::listenRemote(QString runtimeSocket)
{
    if (!m_server.listenForDesktopRemote(m_stateDir)) return false;
    m_remoteRuntime = true;
    m_runtimeSocket = std::move(runtimeSocket);
    return true;
}

QJsonObject DesktopControl::handle(const QString &command, const QJsonObject &args)
{
    const auto *req = m_server.currentRequest();
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();

    if (command == u"hello"_s) {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = args.contains(u"access_tier"_s) || args.contains(u"tier"_s);
        if (hasTier) {
            const QString tierText = args.contains(u"access_tier"_s)
                ? args.value(u"access_tier"_s).toString()
                : args.value(u"tier"_s).toString();
            const auto parsed = muzaiten::parseAccessTier(tierText);
            if (!parsed.has_value()) {
                return {{u"code"_s, u"invalid-tier"_s}, {u"error"_s, u"Unknown access tier"_s}};
            }
            std::optional<bool> interactiveOpt;
            if (args.contains(u"interactive"_s)) interactiveOpt = args.value(u"interactive"_s).toBool();
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        QString errCode, errMsg;
        if (!m_server.configureCurrentClient(args.value(u"client_id"_s).toString().trimmed(),
                                             args.value(u"actor_id"_s).toString().trimmed(),
                                             requestedCaps, std::nullopt, &errCode, &errMsg)) {
            return {{u"code"_s, errCode}, {u"error"_s, errMsg}};
        }
        const auto *updated = m_server.currentRequest();
        const auto effective = updated ? updated->capabilities : caps;
        return {{u"client_id"_s, updated ? updated->clientId : QString{}},
                {u"tier"_s, muzaiten::accessTierName(effective.tier)},
                {u"capabilities"_s, effective.toJson()},
                {u"pid"_s, QCoreApplication::applicationPid()},
                {u"profile"_s, IpcSocket::profileId(m_stateDir)},
                {u"generation"_s, m_generation}};
    }

    QString denial;
    if (!muzaiten::ipc::isDesktopCommandAllowed(caps, command, args, &denial)) {
        return {{u"code"_s, u"unauthorized-tier"_s}, {u"error"_s, denial}};
    }

    if (args.contains(u"store_generation"_s) && args.value(u"store_generation"_s).toString() != m_generation)
        return {{u"code"_s, u"wrong-generation"_s},
                {u"error"_s, u"The running instance has a different store generation"_s}};
    if (command == u"raise") {
        emit raiseRequested();
        return {{u"status"_s, QJsonObject{{u"generation"_s, m_generation}}}};
    }
    auto &history = TimingHistory::instance();
    if (command == u"instance") {
        QJsonObject out{{u"pid"_s, QCoreApplication::applicationPid()}, {u"profile"_s, IpcSocket::profileId(m_stateDir)},
            {u"version"_s, QCoreApplication::applicationVersion()},
            {u"startup_complete"_s, TimingControl::reached(history.timeline(), u"phase"_s, u"runtime_ready"_s).value_or(false)},
            {u"null_sink"_s, clockedNullOutput()},
            {u"tray_icon"_s, QCoreApplication::instance()->property("muzaiten.trayEnabled").toBool()},
            {u"remote_runtime"_s, m_remoteRuntime}};
        if (m_remoteRuntime && !m_runtimeSocket.isEmpty()) {
            out.insert(u"runtime_socket"_s, m_runtimeSocket);
        }
        return out;
    }

    if (command == u"ui-state") return uiState ? uiState() : QJsonObject{{u"error"_s, u"Desktop view is unavailable"_s}};
    if (command == u"navigate") {
        const QString target = args.value(u"target"_s).toString();
        const bool wait = args.value(u"wait"_s).toBool();
        const int timeout = args.value(u"timeout_ms"_s).toInt(5000);
        if (target.isEmpty() || timeout < 0 || timeout > 3600000)
            return error(u"Invalid navigation target or timeout"_s);
        auto viewState = [this, target]() -> std::optional<bool> {
            const auto state = uiState ? uiState() : QJsonObject{};
            const auto section = state.value(u"section"_s).toString();
            const auto dialog = state.value(u"dialog"_s).toString();
            const bool selected = target == u"extensions-dialog" ? dialog == u"extensions"
                : target == u"history" ? dialog == u"history"
                : dialog.isEmpty() && (target.startsWith(u"extension:") ? section == u"extensions" : section == target);
            if (!selected) return {};
            for (const auto &item : state.value(u"views"_s).toArray()) {
                const auto view = item.toObject();
                if (view.value(u"target"_s).toString() != target) continue;
                if (view.value(u"failed"_s).toBool()) return false;
                if (view.value(u"ready"_s).toBool()) return true;
            }
            return {};
        };
        if (!wait) {
            if (!navigate || !navigate(target)) return error(u"Navigation target is unavailable"_s);
            return {{u"target"_s, target}, {u"ready"_s, viewState().value_or(false)}};
        }
        auto &loop = muzaiten::core::currentOrQtBridgedEventLoop();
        struct NavWaitState {
            explicit NavWaitState(muzaiten::native::EventLoop &l)
                : pollTimer(l), deadlineTimer(l) {}
            muzaiten::native::NativeTimer pollTimer;
            muzaiten::native::NativeTimer deadlineTimer;
            muzaiten::native::AliveGuard alive;
            bool sent = false;
            bool finished = false;
            IpcServer::Reply reply;
            void stop()
            {
                finished = true;
                alive.invalidate();
                pollTimer.stop();
                deadlineTimer.stop();
            }
        };
        auto state = std::make_shared<NavWaitState>(loop);
        const auto reply = m_server.deferReply([state] { state->stop(); });
        if (!reply) {
            return error(u"Deferred IPC reply is unavailable"_s);
        }
        state->reply = reply;
        QPointer<DesktopControl> self(this);
        const auto attempt = [this, self, target, viewState, state] {
            if (!self || state->finished) {
                state->stop();
                return;
            }
            if (!state->sent) state->sent = navigate && navigate(target);
            if (!state->sent) return;
            if (const auto outcome = viewState()) {
                auto send = std::move(state->reply);
                state->stop();
                if (*outcome) send({{u"target"_s, target}, {u"ready"_s, true}});
                else send(error(u"Navigation target failed to load"_s));
            }
        };
        state->pollTimer.setSingleShot(false);
        state->pollTimer.setInterval(25);
        state->pollTimer.onTimeout(attempt);
        state->deadlineTimer.setSingleShot(true);
        state->deadlineTimer.onTimeout([state] {
            if (state->finished) return;
            auto send = std::move(state->reply);
            state->stop();
            send(error(u"Timed out waiting for navigation target"_s));
        });
        state->pollTimer.start();
        state->deadlineTimer.start(timeout);
        loop.post([alive = state->alive.token(), attempt] {
            if (alive) attempt();
        });
        return {};
    }

    if (command == u"quit") {
        if (args.value(u"wait"_s).toBool()) {
            auto conn = std::make_shared<QMetaObject::Connection>();
            const auto reply = m_server.deferReply([conn] { QObject::disconnect(*conn); });
            if (!reply) return error(u"Deferred IPC reply is unavailable"_s);
            *conn = connect(this, &DesktopControl::finished, this, [conn, reply](int code) {
                QObject::disconnect(*conn);
                reply({{u"exit_code"_s, code}, {u"pid"_s, QCoreApplication::applicationPid()}});
            });
        }
        emit shutdownRequested();
        return {{u"requested"_s, true}, {u"pid"_s, QCoreApplication::applicationPid()}};
    }
    if (command != u"startup" && command != u"playback-timing") return error(u"Unknown desktop control command"_s);

    return TimingControl::handle(m_server, command, args);
}
