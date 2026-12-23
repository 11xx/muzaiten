#include "app/DesktopControl.h"

#include "app/TimingControl.h"
#include "core/RuntimeIdentity.h"
#include "core/TimingHistory.h"
#include "core/Version.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "playback/SilentOutput.h"

#include <memory>
#include <optional>
#include <unistd.h>

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {
Json error(std::string_view message) { return Json{{"error", std::string(message)}}; }
} // namespace

DesktopControl::DesktopControl(std::string stateDir, std::string generation)
    : m_stateDir(std::move(stateDir)), m_generation(std::move(generation))
{
    m_server.setHandler([this](const std::string &cmd, const Json &args) {
        return handle(cmd, args);
    });
}

bool DesktopControl::listen()
{
    if (!m_server.listenForDesktop(m_stateDir)) return false;
    m_remoteRuntime = false;
    m_runtimeSocket.clear();
    return true;
}

bool DesktopControl::listenRemote(std::string runtimeSocket)
{
    if (!m_server.listenForDesktopRemote(m_stateDir)) return false;
    m_remoteRuntime = true;
    m_runtimeSocket = std::move(runtimeSocket);
    return true;
}

Json DesktopControl::handle(const std::string &command, const Json &args)
{
    const auto *req = m_server.currentRequest();
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();

    if (command == "hello") {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = nj::findField(args, "access_tier") != nullptr || nj::findField(args, "tier") != nullptr;
        if (hasTier) {
            const std::string tierText = nj::findField(args, "access_tier") != nullptr
                ? nj::getString(args, "access_tier")
                : nj::getString(args, "tier");
            const auto parsed = muzaiten::parseAccessTier(tierText);
            if (!parsed.has_value()) {
                return Json{{"code", "invalid-tier"}, {"error", "Unknown access tier"}};
            }
            std::optional<bool> interactiveOpt;
            if (nj::findField(args, "interactive") != nullptr) interactiveOpt = nj::getBool(args, "interactive");
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        std::string errCode, errMsg;
        if (!m_server.configureCurrentClient(nj::trimUnicode(nj::getString(args, "client_id")),
                                             nj::trimUnicode(nj::getString(args, "actor_id")),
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
            {"profile", IpcSocket::profileId(m_stateDir)},
            {"generation", m_generation},
        };
    }

    std::string denial;
    if (!muzaiten::ipc::isDesktopCommandAllowed(caps, command, args, &denial)) {
        return Json{{"code", "unauthorized-tier"}, {"error", denial}};
    }

    if (nj::findField(args, "store_generation") != nullptr && nj::getString(args, "store_generation") != m_generation)
        return Json{{"code", "wrong-generation"},
                    {"error", "The running instance has a different store generation"}};
    if (command == "raise") {
        raiseRequested();
        return Json{{"status", Json{{"generation", m_generation}}}};
    }
    auto &history = TimingHistory::instance();
    if (command == "instance") {
        Json out{
            {"pid", static_cast<int64_t>(::getpid())},
            {"profile", IpcSocket::profileId(m_stateDir)},
            {"version", std::string(muzaiten::buildVersion)},
            {"startup_complete", TimingControl::reached(history.timeline(), "phase", "runtime_ready").value_or(false)},
            {"null_sink", clockedNullOutput()},
            {"tray_icon", false},
            {"remote_runtime", m_remoteRuntime},
        };
        if (m_remoteRuntime && !m_runtimeSocket.empty()) {
            out["runtime_socket"] = m_runtimeSocket;
        }
        return out;
    }

    if (command == "ui-state") return uiState ? uiState() : Json{{"error", "Desktop view is unavailable"}};
    if (command == "navigate") {
        const std::string target = nj::getString(args, "target");
        const bool wait = nj::getBool(args, "wait", false);
        const int timeout = nj::getInt(args, "timeout_ms", 5000);
        if (target.empty() || timeout < 0 || timeout > 3600000)
            return error("Invalid navigation target or timeout");
        auto viewState = [this, target]() -> std::optional<bool> {
            const auto state = uiState ? uiState() : Json::object();
            const auto section = nj::getString(state, "section");
            const auto dialog = nj::getString(state, "dialog");
            const bool selected = target == "extensions-dialog" ? dialog == "extensions"
                : target == "history" ? dialog == "history"
                : dialog.empty() && (target.starts_with("extension:") ? section == "extensions" : section == target);
            if (!selected) return {};
            for (const auto &view : nj::getArrayOrEmpty(state, "views")) {
                if (nj::getString(view, "target") != target) continue;
                if (nj::getBool(view, "failed", false)) return false;
                if (nj::getBool(view, "ready", false)) return true;
            }
            return {};
        };
        if (!wait) {
            if (!navigate || !navigate(target)) return error("Navigation target is unavailable");
            return Json{{"target", target}, {"ready", viewState().value_or(false)}};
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
            return error("Deferred IPC reply is unavailable");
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
                if (*outcome) send(Json{{"target", target}, {"ready", true}});
                else send(error("Navigation target failed to load"));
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
            send(error("Timed out waiting for navigation target"));
        });
        state->pollTimer.start();
        state->deadlineTimer.start(timeout);
        loop.post([alive = state->alive.token(), attempt] {
            if (alive) attempt();
        });
        return Json::object();
    }

    if (command == "quit") {
        if (nj::getBool(args, "wait", false)) {
            auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
            const auto reply = m_server.deferReply([conn] { conn->disconnect(); });
            if (!reply) return error("Deferred IPC reply is unavailable");
            *conn = finished.connectScoped(m_alive.token(), [conn, reply](int code) {
                conn->disconnect();
                reply(Json{{"exit_code", code}, {"pid", static_cast<int64_t>(::getpid())}});
            });
        }
        shutdownRequested();
        return Json{{"requested", true}, {"pid", static_cast<int64_t>(::getpid())}};
    }
    if (command != "startup" && command != "playback-timing") return error("Unknown desktop control command");

    return TimingControl::handle(m_server, command, args);
}
