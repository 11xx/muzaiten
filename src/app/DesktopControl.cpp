#include "app/DesktopControl.h"
#include "app/TimingControl.h"
#include "runtime/JsonQt.h"
#include "core/RuntimeIdentity.h"
#include "core/TimingHistory.h"
#include "core/Version.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "native/EventLoop.h"
#include "playback/SilentOutput.h"
#include <memory>
#include <optional>
#include <unistd.h>

using namespace Qt::StringLiterals;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

namespace {
Json error(const QString &message) { return Json{{"error", jsonqt::jstr(message)}}; }
}

DesktopControl::DesktopControl(QString stateDir, QString generation)
    : m_stateDir(std::move(stateDir)), m_generation(std::move(generation))
{
    m_server.setHandler([this](const std::string &cmd, const Json &args) {
        return handle(QString::fromStdString(cmd), args);
    });
}

bool DesktopControl::listen()
{
    if (!m_server.listenForDesktop(m_stateDir.toStdString())) return false;
    m_remoteRuntime = false;
    m_runtimeSocket.clear();
    return true;
}

bool DesktopControl::listenRemote(QString runtimeSocket)
{
    if (!m_server.listenForDesktopRemote(m_stateDir.toStdString())) return false;
    m_remoteRuntime = true;
    m_runtimeSocket = std::move(runtimeSocket);
    return true;
}

Json DesktopControl::handle(const QString &command, const Json &args)
{
    const auto *req = m_server.currentRequest();
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();

    if (command == u"hello"_s) {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = jsonqt::hasField(args, "access_tier") || jsonqt::hasField(args, "tier");
        if (hasTier) {
            const QString tierText = jsonqt::hasField(args, "access_tier")
                ? jsonqt::qstr(args, "access_tier")
                : jsonqt::qstr(args, "tier");
            const auto parsed = muzaiten::parseAccessTier(tierText.toStdString());
            if (!parsed.has_value()) {
                return Json{{"code", "invalid-tier"}, {"error", "Unknown access tier"}};
            }
            std::optional<bool> interactiveOpt;
            if (jsonqt::hasField(args, "interactive")) interactiveOpt = jsonqt::boolField(args, "interactive");
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        std::string errCode, errMsg;
        if (!m_server.configureCurrentClient(jsonqt::qstr(args, "client_id").trimmed().toStdString(),
                                             jsonqt::qstr(args, "actor_id").trimmed().toStdString(),
                                             requestedCaps, std::nullopt, &errCode, &errMsg)) {
            return Json{{"code", errCode}, {"error", errMsg}};
        }
        const auto *updated = m_server.currentRequest();
        const auto effective = updated ? updated->capabilities : caps;
        return Json{
            {"client_id", updated ? updated->clientId : std::string{}},
            {"tier", std::string(muzaiten::accessTierName(effective.tier))},
            {"capabilities", effective.toJson()},
            {"pid", static_cast<int64_t>(::getpid())},
            {"profile", IpcSocket::profileId(m_stateDir.toStdString())},
            {"generation", jsonqt::jstr(m_generation)},
        };
    }

    std::string denial;
    if (!muzaiten::ipc::isDesktopCommandAllowed(caps, command.toStdString(), args, &denial)) {
        return Json{{"code", "unauthorized-tier"}, {"error", denial}};
    }

    if (jsonqt::hasField(args, "store_generation") && jsonqt::qstr(args, "store_generation") != m_generation)
        return Json{{"code", "wrong-generation"},
                    {"error", "The running instance has a different store generation"}};
    if (command == u"raise"_s) {
        raiseRequested();
        return Json{{"status", Json{{"generation", jsonqt::jstr(m_generation)}}}};
    }
    auto &history = TimingHistory::instance();
    if (command == u"instance") {
        Json out{
            {"pid", static_cast<int64_t>(::getpid())},
            {"profile", IpcSocket::profileId(m_stateDir.toStdString())},
            {"version", std::string(muzaiten::buildVersion)},
            {"startup_complete", TimingControl::reached(history.timeline(), "phase", u"runtime_ready"_s).value_or(false)},
            {"null_sink", clockedNullOutput()},
            {"tray_icon", false},
            {"remote_runtime", m_remoteRuntime},
        };
        if (m_remoteRuntime && !m_runtimeSocket.isEmpty()) {
            out["runtime_socket"] = jsonqt::jstr(m_runtimeSocket);
        }
        return out;
    }

    if (command == u"ui-state") return uiState ? uiState() : Json{{"error", "Desktop view is unavailable"}};
    if (command == u"navigate") {
        const QString target = jsonqt::qstr(args, "target");
        const bool wait = jsonqt::boolField(args, "wait");
        const int timeout = jsonqt::intField(args, "timeout_ms", 5000);
        if (target.isEmpty() || timeout < 0 || timeout > 3600000)
            return error(u"Invalid navigation target or timeout"_s);
        auto viewState = [this, target]() -> std::optional<bool> {
            const auto state = uiState ? uiState() : Json::object();
            const auto section = jsonqt::qstr(state, "section");
            const auto dialog = jsonqt::qstr(state, "dialog");
            const bool selected = target == u"extensions-dialog" ? dialog == u"extensions"
                : target == u"history" ? dialog == u"history"
                : dialog.isEmpty() && (target.startsWith(u"extension:") ? section == u"extensions" : section == target);
            if (!selected) return {};
            for (const auto &view : jsonqt::fieldArray(state, "views")) {
                if (jsonqt::qstr(view, "target") != target) continue;
                if (jsonqt::boolField(view, "failed")) return false;
                if (jsonqt::boolField(view, "ready")) return true;
            }
            return {};
        };
        if (!wait) {
            if (!navigate || !navigate(target)) return error(u"Navigation target is unavailable"_s);
            return Json{{"target", jsonqt::jstr(target)}, {"ready", viewState().value_or(false)}};
        }
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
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
        const auto selfAlive = m_alive.token();
        const auto attempt = [this, selfAlive, target, viewState, state] {
            if (!selfAlive || state->finished) {
                state->stop();
                return;
            }
            if (!state->sent) state->sent = navigate && navigate(target);
            if (!state->sent) return;
            if (const auto outcome = viewState()) {
                auto send = std::move(state->reply);
                state->stop();
                if (*outcome) send(Json{{"target", jsonqt::jstr(target)}, {"ready", true}});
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
        return Json::object();
    }

    if (command == u"quit") {
        if (jsonqt::boolField(args, "wait")) {
            auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
            const auto reply = m_server.deferReply([conn] { conn->disconnect(); });
            if (!reply) return error(u"Deferred IPC reply is unavailable"_s);
            *conn = finished.connectScoped(m_alive.token(), [conn, reply](int code) {
                conn->disconnect();
                reply(Json{{"exit_code", code}, {"pid", static_cast<int64_t>(::getpid())}});
            });
        }
        shutdownRequested();
        return Json{{"requested", true}, {"pid", static_cast<int64_t>(::getpid())}};
    }
    if (command != u"startup" && command != u"playback-timing") return error(u"Unknown desktop control command"_s);

    return TimingControl::handle(m_server, command, args);
}
