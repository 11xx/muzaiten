#pragma once

#include "runtime/JsonQt.h"
#include "core/TimingHistory.h"
#include "ipc/IpcServer.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <QSet>
#include <memory>
#include <optional>
#include <string_view>

namespace TimingControl {
using namespace Qt::StringLiterals;

inline bool hostStage(const QString &name)
{
    static const QSet<QString> names{u"play-request"_s, u"resolve-link"_s, u"resolve-dispatch"_s, u"resolve-reply"_s,
        u"lease-link"_s, u"handle-accepted"_s, u"durable-start-submitted"_s, u"durable-start-committed"_s,
        u"store-observation-done"_s, u"track-presented"_s, u"pipeline-ready"_s,
        u"backend-open"_s, u"source-headers"_s, u"source-first-buffer"_s,
        u"resume-request"_s, u"preroll"_s, u"first-audio-rendered"_s,
        u"previous-source-retired"_s, u"playback-error"_s, u"prepared-hit"_s, u"opening-cache-hit"_s,
        u"gapless-armed"_s, u"gapless-disarmed"_s, u"gapless-handoff"_s,
        u"fetcher-open"_s, u"fetcher-first-byte"_s, u"fetcher-low-watermark"_s, u"fetcher-continuation-stalled"_s};
    return names.contains(name);
}

inline std::optional<bool> reached(const muzaiten::native::Json &rows, std::string_view field, const QString &name, bool hostOnly = false)
{
    namespace jsonqt = muzaiten::jsonqt;
    if (!rows.is_array()) return {};
    for (auto it = rows.end(); it != rows.begin();) {
        const auto &row = *--it;
        if (!row.is_object()) continue;
        if (hostOnly && jsonqt::qstr(row, "process") != u"host"_s) continue;
        if (jsonqt::qstr(row, field) == name) return jsonqt::boolField(row, "ok");
    }
    return {};
}

inline muzaiten::native::Json handle(IpcServer &server, const QString &command, const muzaiten::native::Json &args)
{
    using muzaiten::native::Json;
    namespace jsonqt = muzaiten::jsonqt;
    auto &history = TimingHistory::instance();
    const auto error = [](const QString &message) { return Json{{"error", jsonqt::jstr(message)}}; };
    const auto stage = jsonqt::qstr(args, "wait");
    if (jsonqt::hasField(args, "wait") && stage.isEmpty()) return error(u"Invalid timing stage"_s);
    const Json *lastVal = jsonqt::findField(args, "last");
    const Json *corrVal = jsonqt::findField(args, "correlation");
    if ((lastVal && !lastVal->is_boolean())
        || (corrVal && (lastVal || jsonqt::qstrVal(*corrVal).isEmpty())))
        return error(u"Invalid playback selection"_s);
    const auto timeout = jsonqt::hasField(args, "timeout_ms") ? jsonqt::intField(args, "timeout_ms", -1) : 5000;
    if (timeout < 0 || timeout > 3600000) return error(u"Invalid timeout"_s);
    const bool startup = command == u"startup";
    const bool last = jsonqt::boolField(args, "last") || !stage.isEmpty();
    // All checks, including the post-subscription check, must stay on the same attempt.
    const auto id = std::make_shared<QString>(jsonqt::qstr(args, "correlation"));
    const auto snapshot = [&history, startup, last, stage, id, error]()
        -> std::optional<Json> {
        Json result = Json::object();
        Json rows = Json::array();
        if (startup) {
            rows = history.timeline();
            result["phases"] = rows;
        } else {
            result = history.playback(id->toStdString(), last);
            const auto plays = jsonqt::fieldArray(result, "plays");
            if (!plays.empty()) {
                const auto &play = plays.back();
                *id = jsonqt::qstr(play, "correlation");
                rows = jsonqt::fieldArray(play, "rows");
            } else if (!id->isEmpty()) {
                return std::optional<Json>(std::in_place, error(u"Playback correlation is unavailable"_s));
            }
        }
        if (!stage.isEmpty()) {
            const auto ok = reached(rows, startup ? "phase" : "stage", stage, !startup && hostStage(stage));
            if (!ok) return std::nullopt;
            if (!*ok) result["error"] = "Timing stage failed";
        }
        return std::optional<Json>(std::in_place, std::move(result));
    };
    if (auto value = snapshot()) return *value;

    if (!timeout) return error(u"Timed out waiting for timing stage"_s);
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
        return error(u"Deferred IPC reply is unavailable"_s);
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
        finish(error(u"Timed out waiting for timing stage"_s));
    });
    state->timer.start(timeout);
    // Cover a worker recording a stage between the first lookup and subscribing.
    if (auto value = snapshot()) finish(*value);
    return Json::object();
}

} // namespace TimingControl
