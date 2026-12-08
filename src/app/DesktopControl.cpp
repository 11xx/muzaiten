#include "app/DesktopControl.h"
#include "core/RuntimeIdentity.h"
#include "core/TimingHistory.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "playback/SilentOutput.h"
#include <QCoreApplication>
#include <QJsonArray>
#include <QSet>
#include <QTimer>
#include <memory>
#include <optional>

using namespace Qt::StringLiterals;

namespace {
QJsonObject error(const QString &message) { return {{u"error"_s, message}}; }

bool hostStage(const QString &name)
{
    static const QSet<QString> names{u"play-request"_s, u"resolve-link"_s, u"resolve-dispatch"_s, u"resolve-reply"_s,
        u"lease-link"_s, u"handle-accepted"_s, u"durable-start-submitted"_s, u"durable-start-committed"_s,
        u"store-observation-done"_s, u"track-presented"_s, u"pipeline-ready"_s,
        u"backend-open"_s, u"source-headers"_s, u"source-first-buffer"_s,
        u"resume-request"_s, u"preroll"_s, u"first-audio-rendered"_s,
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
            {u"startup_complete"_s, reached(history.timeline(), u"phase"_s, u"runtime_ready"_s).value_or(false)},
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
        auto *timer = new QTimer(m_server.requester());
        timer->setInterval(25);
        const auto reply = m_server.deferReply([timer] { timer->deleteLater(); });
        if (!reply) {
            timer->deleteLater();
            return error(u"Deferred IPC reply is unavailable"_s);
        }
        auto *deadline = new QTimer(timer);
        deadline->setSingleShot(true);
        auto sent = std::make_shared<bool>(false);
        auto finished = std::make_shared<bool>(false);
        const auto attempt = [this, target, timer, deadline, reply, viewState, sent, finished] {
            if (*finished) return;
            if (!*sent) *sent = navigate && navigate(target);
            if (!*sent) return;
            if (const auto outcome = viewState()) {
                *finished = true;
                timer->stop();
                deadline->stop();
                timer->deleteLater();
                if (*outcome) reply({{u"target"_s, target}, {u"ready"_s, true}});
                else reply(error(u"Navigation target failed to load"_s));
            }
        };
        connect(timer, &QTimer::timeout, timer, attempt);
        connect(deadline, &QTimer::timeout, timer, [timer, reply, finished] {
            if (*finished) return;
            *finished = true;
            timer->stop();
            timer->deleteLater();
            reply(error(u"Timed out waiting for navigation target"_s));
        });
        timer->start();
        deadline->start(timeout);
        QTimer::singleShot(0, timer, attempt);
        return {};
    }

    if (command == u"quit") {
        if (args.value(u"wait"_s).toBool()) {
            auto *client = m_server.requester();
            const auto reply = m_server.deferReply();
            if (!reply) return error(u"Deferred IPC reply is unavailable"_s);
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
    timer->setTimerType(Qt::PreciseTimer);
    timer->setSingleShot(true);
    const auto reply = m_server.deferReply([timer] { timer->deleteLater(); });
    if (!reply) {
        timer->deleteLater();
        return error(u"Deferred IPC reply is unavailable"_s);
    }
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
