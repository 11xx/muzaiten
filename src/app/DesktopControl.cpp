#include "app/DesktopControl.h"
#include "core/TimingHistory.h"
#include "ipc/IpcSocket.h"
#include "playback/SilentOutput.h"
#include <QCoreApplication>
#include <QSet>
#include <QTimer>
#include <optional>

using namespace Qt::StringLiterals;

namespace {
QJsonObject error(const QString &message) { return {{u"error"_s, message}}; }

bool hostStage(const QString &name)
{
    static const QSet<QString> names{u"play-request"_s, u"resolve-link"_s, u"resolve-dispatch"_s, u"resolve-reply"_s,
        u"lease-link"_s, u"handle-accepted"_s, u"durable-start-submitted"_s, u"durable-start-committed"_s,
        u"backend-open"_s, u"source-headers"_s, u"source-first-buffer"_s,
        u"network-continuation-progress"_s, u"preroll"_s, u"first-audio-rendered"_s,
        u"previous-source-retired"_s};
    return names.contains(name);
}

std::optional<bool> reached(const QJsonArray &rows, const QString &field, const QString &name, bool hostOnly = false)
{
    for (auto it = rows.end(); it != rows.begin();) {
        const auto row = (*--it).toObject();
        if (hostOnly && row.value(u"process"_s) != u"host"_s) continue;
        if (row.value(field).toString() == name) return row.value(u"ok"_s).toBool();
    }
    return {};
}
}

DesktopControl::DesktopControl(QString stateDir, QString generation)
    : m_stateDir(std::move(stateDir)), m_generation(std::move(generation))
{
    m_server.setHandler([this](const QString &cmd, const QJsonObject &args) { return handle(cmd, args); });
}

bool DesktopControl::listen()
{
    return m_server.listenForDesktop(m_stateDir);
}

QJsonObject DesktopControl::handle(const QString &command, const QJsonObject &args)
{
    if (args.contains(u"store_generation"_s) && args.value(u"store_generation"_s).toString() != m_generation)
        return error(u"The running instance has a different store generation"_s);
    if (command == u"raise") {
        emit raiseRequested();
        return {{u"status"_s, QJsonObject{{u"generation"_s, m_generation}}}};
    }
    auto &history = TimingHistory::instance();
    if (command == u"instance")
        return {{u"pid"_s, QCoreApplication::applicationPid()}, {u"profile"_s, IpcSocket::profileId(m_stateDir)},
            {u"version"_s, QCoreApplication::applicationVersion()},
            {u"startup_complete"_s, reached(history.timeline(), u"phase"_s, u"runtime_ready"_s).value_or(false)},
            {u"null_sink"_s, clockedNullOutput()}};

    if (command == u"quit") {
        if (args.value(u"wait"_s).toBool()) {
            auto *client = m_server.requester();
            const auto reply = m_server.deferReply();
            connect(this, &DesktopControl::finished, client, [reply](int code) {
                reply({{u"exit_code"_s, code}, {u"pid"_s, QCoreApplication::applicationPid()}});
            });
        }
        emit shutdownRequested();
        return {{u"requested"_s, true}, {u"pid"_s, QCoreApplication::applicationPid()}};
    }
    if (command != u"startup" && command != u"playback-timing") return error(u"Unknown desktop control command"_s);

    const auto stage = args.value(u"wait"_s).toString();
    const auto timeout = args.value(u"timeout_ms"_s).toInt(5000);
    if (timeout < 0 || timeout > 3600000) return error(u"Invalid timeout"_s);
    auto snapshot = [&history, command, stage, args, id = args.value(u"correlation"_s).toString()]() mutable
        -> std::optional<QJsonObject> {
        QJsonObject result;
        QJsonArray rows;
        const bool startup = command == u"startup";
        if (startup) {
            rows = history.timeline();
            result.insert(u"phases"_s, rows);
        } else {
            result = history.playback(id, args.value(u"last"_s).toBool() || !stage.isEmpty());
            const auto plays = result.value(u"plays"_s).toArray();
            if (!plays.isEmpty()) {
                const auto play = plays.last().toObject();
                id = play.value(u"correlation"_s).toString();
                rows = play.value(u"rows"_s).toArray();
            } else if (!id.isEmpty()) {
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

    auto *timer = new QTimer(m_server.requester());
    timer->setSingleShot(true);
    const auto reply = m_server.deferReply([timer] { timer->deleteLater(); });
    const auto finish = [timer, reply](QJsonObject result) {
        if (!timer->isActive()) return;
        timer->stop();
        timer->deleteLater();
        reply(result);
    };
    connect(&history, &TimingHistory::changed, timer, [snapshot, finish]() mutable {
        if (auto value = snapshot()) finish(*value);
    }, Qt::QueuedConnection);
    connect(timer, &QTimer::timeout, timer, [timer, reply] {
        timer->deleteLater();
        reply(error(u"Timed out waiting for timing stage"_s));
    });
    timer->start(timeout);
    // Cover a worker recording a stage between the first lookup and subscribing.
    if (auto value = snapshot()) finish(*value);
    return {};
}
