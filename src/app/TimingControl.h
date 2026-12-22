#pragma once

#include "core/QtEventLoopBridge.h"
#include "core/TimingHistory.h"
#include "ipc/IpcServer.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <QSet>
#include <memory>
#include <optional>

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

inline std::optional<bool> reached(const QJsonArray &rows, const QString &field, const QString &name, bool hostOnly = false)
{
    for (auto it = rows.end(); it != rows.begin();) {
        const auto row = (*--it).toObject();
        if (hostOnly && row.value(u"process"_s) != u"host"_s) continue;
        if (row.value(field).toString() == name) return row.value(u"ok"_s).toBool();
    }
    return {};
}

inline QJsonObject handle(IpcServer &server, const QString &command, const QJsonObject &args)
{
    auto &history = TimingHistory::instance();
    const auto error = [](const QString &message) { return QJsonObject{{u"error"_s, message}}; };
    const auto stage = args.value(u"wait"_s).toString();
    if (args.contains(u"wait"_s) && stage.isEmpty()) return error(u"Invalid timing stage"_s);
    if ((args.contains(u"last"_s) && !args.value(u"last"_s).isBool())
        || (args.contains(u"correlation"_s) && (args.contains(u"last"_s)
            || args.value(u"correlation"_s).toString().isEmpty())))
        return error(u"Invalid playback selection"_s);
    const auto timeout = args.contains(u"timeout_ms"_s) ? args.value(u"timeout_ms"_s).toInt(-1) : 5000;
    if (timeout < 0 || timeout > 3600000) return error(u"Invalid timeout"_s);
    const bool startup = command == u"startup";
    const bool last = args.value(u"last"_s).toBool() || !stage.isEmpty();
    // All checks, including the post-subscription check, must stay on the same attempt.
    const auto id = std::make_shared<QString>(args.value(u"correlation"_s).toString());
    const auto snapshot = [&history, startup, last, stage, id, error]()
        -> std::optional<QJsonObject> {
        QJsonObject result;
        QJsonArray rows;
        if (startup) {
            rows = history.timeline();
            result.insert(u"phases"_s, rows);
        } else {
            result = history.playback(*id, last);
            const auto plays = result.value(u"plays"_s).toArray();
            if (!plays.isEmpty()) {
                const auto play = plays.last().toObject();
                *id = play.value(u"correlation"_s).toString();
                rows = play.value(u"rows"_s).toArray();
            } else if (!id->isEmpty()) {
                return error(u"Playback correlation is unavailable"_s);
            }
        }
        if (!stage.isEmpty()) {
            const auto ok = reached(rows, startup ? u"phase"_s : u"stage"_s, stage, !startup && hostStage(stage));
            if (!ok) return {};
            if (!*ok) result.insert(u"error"_s, u"Timing stage failed"_s);
        }
        return result;
    };
    if (auto value = snapshot()) return *value;

    if (!timeout) return error(u"Timed out waiting for timing stage"_s);
    auto &loop = muzaiten::core::currentOrQtBridgedEventLoop();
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
    const auto finish = [state](QJsonObject result) {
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
    return {};
}

} // namespace TimingControl
