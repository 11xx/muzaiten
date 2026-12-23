#pragma once

#include "core/TimingHistory.h"
#include "ipc/IpcServer.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace TimingControl {

inline bool hostStage(const std::string &name)
{
    static const std::unordered_set<std::string> names{"play-request", "resolve-link", "resolve-dispatch", "resolve-reply",
        "lease-link", "handle-accepted", "durable-start-submitted", "durable-start-committed",
        "store-observation-done", "track-presented", "pipeline-ready",
        "backend-open", "source-headers", "source-first-buffer",
        "resume-request", "preroll", "first-audio-rendered",
        "previous-source-retired", "playback-error", "prepared-hit", "opening-cache-hit",
        "gapless-armed", "gapless-disarmed", "gapless-handoff",
        "fetcher-open", "fetcher-first-byte", "fetcher-low-watermark", "fetcher-continuation-stalled"};
    return names.contains(name);
}

inline std::optional<bool> reached(const muzaiten::native::Json &rows, std::string_view field, const std::string &name, bool hostOnly = false)
{
    namespace nj = muzaiten::native;
    if (!rows.is_array()) return {};
    for (auto it = rows.end(); it != rows.begin();) {
        const auto &row = *--it;
        if (!row.is_object()) continue;
        if (hostOnly && nj::getString(row, "process") != "host") continue;
        if (nj::getString(row, field) == name) return nj::getBool(row, "ok", false);
    }
    return {};
}

inline muzaiten::native::Json handle(IpcServer &server, const std::string &command, const muzaiten::native::Json &args)
{
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    auto &history = TimingHistory::instance();
    const auto error = [](std::string_view message) { return Json{{"error", std::string(message)}}; };
    const auto stage = nj::getString(args, "wait");
    if (nj::findField(args, "wait") != nullptr && stage.empty()) return error("Invalid timing stage");
    const Json *lastVal = nj::findField(args, "last");
    const Json *corrVal = nj::findField(args, "correlation");
    if ((lastVal && !lastVal->is_boolean())
        || (corrVal && (lastVal || nj::getString(*corrVal).value_or("").empty())))
        return error("Invalid playback selection");
    const auto timeout = nj::findField(args, "timeout_ms") != nullptr ? nj::getInt(args, "timeout_ms", -1) : 5000;
    if (timeout < 0 || timeout > 3600000) return error("Invalid timeout");
    const bool startup = command == "startup";
    const bool last = nj::getBool(args, "last", false) || !stage.empty();
    // All checks, including the post-subscription check, must stay on the same attempt.
    const auto id = std::make_shared<std::string>(nj::getString(args, "correlation"));
    const auto snapshot = [&history, startup, last, stage, id, error]()
        -> std::optional<Json> {
        Json result = Json::object();
        Json rows = Json::array();
        if (startup) {
            rows = history.timeline();
            result["phases"] = rows;
        } else {
            result = history.playback(*id, last);
            const auto plays = nj::getArrayOrEmpty(result, "plays");
            if (!plays.empty()) {
                const auto &play = plays.back();
                *id = nj::getString(play, "correlation");
                rows = nj::getArrayOrEmpty(play, "rows");
            } else if (!id->empty()) {
                return std::optional<Json>(std::in_place, error("Playback correlation is unavailable"));
            }
        }
        if (!stage.empty()) {
            const auto ok = reached(rows, startup ? "phase" : "stage", stage, !startup && hostStage(stage));
            if (!ok) return std::nullopt;
            if (!*ok) result["error"] = "Timing stage failed";
        }
        return std::optional<Json>(std::in_place, std::move(result));
    };
    if (auto value = snapshot()) return *value;

    if (!timeout) return error("Timed out waiting for timing stage");
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    struct WaitState {
        muzaiten::native::NativeTimer timer;
        muzaiten::native::ScopedConnection conn;
        muzaiten::native::AliveGuard alive;
        IpcServer::Reply reply;
        bool finished = false;
        explicit WaitState(muzaiten::native::EventLoop &l) : timer(l) {}
    };
    auto state = std::make_shared<WaitState>(loop);
    state->timer.setSingleShot(true);
    const auto reply = server.deferReply([state] {
        state->finished = true;
        state->alive.invalidate();
        state->timer.stop();
        state->conn.disconnect();
    });
    if (!reply) {
        return error("Deferred IPC reply is unavailable");
    }
    state->reply = reply;
    const auto finish = [state](Json result) {
        if (state->finished) return;
        state->finished = true;
        state->alive.invalidate();
        state->timer.stop();
        state->conn.disconnect();
        state->reply(result);
    };
    const auto token = state->alive.token();
    state->conn = history.changed.connectScoped(token, [&loop, token, snapshot, finish] {
        muzaiten::native::postGuarded(loop, token, [snapshot, finish] {
            if (auto value = snapshot()) finish(*value);
        });
    });
    state->timer.onTimeout([finish, error] {
        finish(error("Timed out waiting for timing stage"));
    });
    state->timer.start(timeout);
    // Cover a worker recording a stage between the first lookup and subscribing.
    if (auto value = snapshot()) finish(*value);
    return Json::object();
}

} // namespace TimingControl
