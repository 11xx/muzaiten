#include "extensions/ExtensionProcess.h"
#include "extensions/ExtensionSecrets.h"
#include "core/PlaybackTiming.h"
#include "core/Version.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QPointer>
#include <QStringDecoder>
#include <QRegularExpression>
#include <sodium.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <utility>
#ifdef Q_OS_UNIX
#include <csignal>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

namespace {
constexpr qsizetype defaultLineLimit = 1024 * 1024;
constexpr qsizetype bulkLineLimit = 16 * 1024 * 1024;
constexpr int pendingLimit = 16;
constexpr qint64 lateReplyMs = 120000;
constexpr int maxLogFramesPerSecond = 256;
qint64 now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void remember(QHash<qint64, qint64> &retired, qint64 id)
{
    if (retired.size() >= 256) {
        auto oldest = std::min_element(retired.begin(), retired.end());
        retired.erase(oldest);
    }
    retired.insert(id, now() + lateReplyMs);
}
void forgetExpired(QHash<qint64, qint64> &retired)
{
    for (auto it = retired.begin(); it != retired.end();) {
        if (it.value() <= now()) it = retired.erase(it); else ++it;
    }
}
bool isSystemicOrUpstreamReason(const QString &reason)
{
    using namespace Qt::StringLiterals;
    return reason == "upstream_request_failed"_L1
        || reason == "player_js_missing"_L1
        || reason == "player_js_unsupported"_L1
        || reason == "challenge_solver_unavailable"_L1
        || reason == "sig_solve_failed"_L1
        || reason == "n_solve_failed"_L1
        || reason == "unexpected_response"_L1
        || reason == "local_storage"_L1;
}
}

QString ExtensionProcess::publicReason(const QString &value)
{
    static constexpr std::array kPublicReasons = {
        QLatin1StringView("below_floor"),
        QLatin1StringView("player_declined"),
        QLatin1StringView("upstream_request_failed"),
        QLatin1StringView("player_js_missing"),
        QLatin1StringView("player_js_unsupported"),
        QLatin1StringView("challenge_solver_unavailable"),
        QLatin1StringView("sig_solve_failed"),
        QLatin1StringView("n_solve_failed"),
        QLatin1StringView("bad_signature_cipher"),
        QLatin1StringView("unexpected_response"),
        QLatin1StringView("local_storage"),
    };
    for (const auto allowed : kPublicReasons) {
        if (value == allowed) return value;
    }
    return {};
}

QString ExtensionProcess::requestError(const QString &method, const QJsonObject &error,
                                       const std::optional<ExtensionConnectionRef> &scope)
{
    using namespace Qt::StringLiterals;
    const bool resource = method == "resource.fetch"_L1 || method == "resource.consumed"_L1;
    const bool mediaOrLease = method == "media.resolve"_L1 || method == "lease.check"_L1 || method == "lease.release"_L1;
    const bool playlistWrite = method == "playlists.list"_L1 || method == "playlists.read"_L1
        || method == "playlists.apply_diff"_L1 || method == "track.feedback"_L1;
    const bool radio = method == "radio.start"_L1 || method == "radio.next"_L1 || method == "radio.tune"_L1;
    const bool accounts = method == "accounts.list"_L1 || method == "accounts.switch"_L1;
    const bool actions = method == "actions.invoke"_L1;
    const bool catalogue = method == "catalogue.page"_L1 || method == "catalogue.search"_L1 || method == "catalogue.detail"_L1;
    if ((error.contains(QStringLiteral("connection")) || error.contains(QStringLiteral("generation")))
        && ExtensionConnectionRef::read(error) != scope) return QStringLiteral("stale_connection");
    const auto code = error.value(QStringLiteral("code")).toString();
    if (code == "needs_sign_in"_L1 || code == "auth_expired"_L1) return code;
    if (resource || mediaOrLease || playlistWrite || radio || accounts || actions || catalogue) {
        if (catalogue && code == "degraded"_L1) return code;
        if (resource && (code == "resource_unavailable"_L1 || code == "stale_ticket"_L1)) return code;
        if (mediaOrLease && (code == "rendition_unavailable"_L1 || code == "lease_unavailable"_L1
                             || code == "source_unavailable"_L1 || code == "capacity_exhausted"_L1
                             || code == "prefetch_declined"_L1 || code == "po_token_unavailable"_L1
                             || code == "sabr_error"_L1 || code == "sabr_protection_blocked"_L1)) return code;
        if (playlistWrite && (code == "revision_conflict"_L1 || code == "playlist_not_found"_L1
                              || code == "read_only_playlist"_L1 || code == "invalid_diff"_L1)) return code;
        if (radio && (code == "radio_unavailable"_L1 || code == "unknown_session"_L1
                      || code == "invalid_chip"_L1)) return code;
        for (const auto &known : {QStringLiteral("unknown_item"), QStringLiteral("stale_cursor"),
                 QStringLiteral("stale_connection"),
                 QStringLiteral("upstream_unavailable"),
                 QStringLiteral("storage_unavailable"), QStringLiteral("unavailable"), QStringLiteral("canceled"),
                 QStringLiteral("capability_denied"), QStringLiteral("busy"), QStringLiteral("unknown_destination")})
            if (code == known) return known;
    }
    return QStringLiteral("extension_request_failed");
}
ExtensionProcess::Incoming::Incoming(qint64 deadlineMs) : deadline(now() + deadlineMs) {}
qint64 ExtensionProcess::Incoming::remainingMs() const { return std::max<qint64>(0, deadline - now()); }
bool ExtensionProcess::Incoming::active() const { return !canceled && remainingMs() > 0; }
void ExtensionProcess::Incoming::retire()
{
    canceled = true;
    if (auto retired = std::exchange(onRetired, {})) retired();
}

ExtensionProcess::ExtensionProcess(ExtensionManifest manifest, QString data, QString state,
                                   QString cache, QObject *parent, std::shared_ptr<ExtensionDiagnostics> diagnostics,
                                   QJsonObject effectiveSettings)
    : QObject(parent), m_manifest(std::move(manifest)), m_data(std::move(data)),
      m_state(std::move(state)), m_cache(std::move(cache)), m_diagnostics(std::move(diagnostics))
{
    if (!m_manifest.status.settings.isEmpty()) {
        m_effectiveSettings = ExtensionSettings::effectiveValues(m_manifest.status.settings, effectiveSettings);
    }
    m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &ExtensionProcess::tick);
}
ExtensionProcess::~ExtensionProcess()
{
    clearIncoming();
    killProcessGroup();
    if (m_process && m_process->state() != QProcess::NotRunning) {
        auto *process = m_process;
        process->setParent(nullptr);
        process->disconnect(this);
        connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), process, &QObject::deleteLater);
        process->kill();
    }
    ExtensionSecrets::wipe(m_input);
}

void ExtensionProcess::killProcessGroup()
{
#ifdef Q_OS_UNIX
    qint64 pgid = m_processGroupId;
    if (pgid <= 0 && m_process) pgid = m_process->processId();
    if (pgid > 0 && pgid != static_cast<qint64>(::getpid()) && pgid != static_cast<qint64>(::getpgrp())) {
        ::kill(-static_cast<pid_t>(pgid), SIGTERM);
        ::kill(-static_cast<pid_t>(pgid), SIGKILL);
    }
#endif
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->kill();
    }
}
bool ExtensionProcess::running() const { return m_process && m_process->state() != QProcess::NotRunning; }
bool ExtensionProcess::idle() const { return m_pending.isEmpty() && m_cancelOutstanding.isEmpty() && m_incoming.isEmpty(); }
bool ExtensionProcess::start()
{
    if (running()) return true;
    for (const auto &cap : m_manifest.status.granted) {
        if (!m_manifest.status.capabilities.contains(cap)
            && !m_manifest.status.availableOptional.contains(cap)) {
            fail(QStringLiteral("undeclared_capability_grant"));
            return false;
        }
    }
    for (const auto &directory : {m_data, m_state, m_cache}) {
        if (!QDir().mkpath(directory)) { fail(QStringLiteral("extension_directory_failed")); return false; }
    }
    if (m_process) m_process->deleteLater();
    m_process = new QProcess(this);
    m_input.clear();
    m_inputOffset = 0;
    m_tombstones.clear();
    m_cancelOutstanding.clear();
    m_speculativeWire.clear();
    m_abandonedMedia.clear();
    clearIncoming();
    m_incomingRetired.clear();
    m_lastIncoming = m_nextId = 0;
    m_processGroupId = 0;
    m_logWindowStart = 0;
    m_logFrameCount = 0;
    m_stderrLine.clear();
    m_dropStderrLine = false;
    m_ready = m_stopping = m_failureReported = false;
    QProcessEnvironment environment;
    const auto inherited = QProcessEnvironment::systemEnvironment();
    for (const auto &key : inherited.keys()) {
        if (key == QStringLiteral("HOME") || key == QStringLiteral("PATH") || key == QStringLiteral("LANG")
            || key.startsWith(QStringLiteral("LC_")) || key.startsWith(QStringLiteral("XDG_"))) {
            environment.insert(key, inherited.value(key));
        }
    }
    environment.insert(QStringLiteral("MUZAITEN_EXTENSION_DATA_DIR"), m_data);
    environment.insert(QStringLiteral("MUZAITEN_EXTENSION_STATE_DIR"), m_state);
    environment.insert(QStringLiteral("MUZAITEN_EXTENSION_CACHE_DIR"), m_cache);
    static std::atomic<quint64> nextRun{0};
    m_timingRun = ++nextRun;
    if (PlaybackTiming::collecting || PlaybackTiming::enabled()) environment.insert(QStringLiteral("MUZAITEN_PLAYBACK_TIMING"), QStringLiteral("1"));
    m_process->setProcessEnvironment(environment);
    m_process->setWorkingDirectory(m_data);
    m_process->setProgram(m_manifest.status.executable);
    m_process->setArguments(m_manifest.arguments);
#ifdef Q_OS_UNIX
    const pid_t parentPid = ::getpid();
    m_process->setChildProcessModifier([parentPid] {
        ::setpgid(0, 0);
#ifdef __linux__
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parentPid) ::_exit(127);
#endif
    });
#endif
    connect(m_process, &QProcess::started, this, [this] {
#ifdef Q_OS_UNIX
        if (m_process && m_process->processId() > 0) m_processGroupId = m_process->processId();
#endif
        QJsonObject hello{{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("hello")},
                          {QStringLiteral("protocol_versions"), ExtensionProtocol::versions},
                          {QStringLiteral("host_features"), QJsonArray::fromStringList(ExtensionProtocol::features)},
                          {QStringLiteral("features"), QJsonArray::fromStringList(m_manifest.negotiatedFeatures)},
                          {QStringLiteral("host"), QJsonObject{{QStringLiteral("name"), QStringLiteral("muzaiten")},
                                                              {QStringLiteral("version"), QString::fromLatin1(muzaiten::buildVersion)}}},
                          {QStringLiteral("granted"), QJsonArray::fromStringList(m_manifest.status.granted)}};
        if (!m_manifest.status.settings.isEmpty()) {
            hello.insert(QStringLiteral("settings"), m_effectiveSettings);
        }
        send(hello);
    });
    connect(m_process, &QProcess::readyReadStandardOutput, this, &ExtensionProcess::readOutput);
    connect(m_process, &QProcess::readyReadStandardError, this, &ExtensionProcess::readTimingOutput);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail(QStringLiteral("extension_failed_to_start"));
    });
    connect(m_process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this](int, QProcess::ExitStatus) {
        m_ready = false;
        m_timer.stop();
        killProcessGroup();
        m_processGroupId = 0;
        clearIncoming();
        const auto ids = m_pending.keys();
        for (const auto id : ids) finish(id, Async::Status::Failed, {}, QStringLiteral("extension_exited"));
        if (!m_failureReported) {
            m_failureReported = true;
            if (stopped) stopped(m_stopping ? QString() : QStringLiteral("extension_exited"), !m_stopping);
        }
    });
    m_helloDeadline = now() + 5000;
    m_timer.start();
    m_process->start();
#ifdef Q_OS_UNIX
    if (m_process && m_process->processId() > 0) m_processGroupId = m_process->processId();
#endif
    return true;
}
void ExtensionProcess::readTimingOutput()
{
    // Keep partial lines bounded and preserve record boundaries across pipe reads.
    static const QRegularExpression record(QStringLiteral(
        R"(^playback [0-9]{1,16}\.[0-9]{3} ext:([a-zA-Z0-9._-]+) (?:[0-9]{1,16}|lease-[a-f0-9]{16}) (?:resolve\.received|resolve\.reply|first-audio-rendered|gateway\.request|gateway\.first-byte) [01]$)"));
    const auto bytes = m_process->readAllStandardError();
    for (char c : bytes) {
        if (c == '\n') {
            bool timingRecord = false;
            if (!m_dropStderrLine && m_stderrLine.startsWith("playback ")) {
                const auto match = record.match(QString::fromLatin1(m_stderrLine));
                if (match.hasMatch() && match.captured(1) == m_manifest.status.id) {
                    timingRecord = true;
                    if (PlaybackTiming::collecting) {
                        const auto fields = m_stderrLine.split(' ');
                        TimingHistory::instance().helper(m_timingRun, {
                            {QStringLiteral("ms"), fields[1].toDouble()},
                            {QStringLiteral("process"), QString::fromLatin1(fields[2])},
                            {QStringLiteral("correlation"), QString::fromLatin1(fields[3])},
                            {QStringLiteral("stage"), QString::fromLatin1(fields[4])},
                            {QStringLiteral("ok"), fields[5] == "1"}});
                    }
                    if (PlaybackTiming::enabled()) ::dprintf(PlaybackTiming::descriptor, "%s\n", m_stderrLine.constData());
                }
            }
            if (!timingRecord && !m_dropStderrLine && !m_stderrLine.isEmpty()) {
                QString summary = QStringLiteral("helper_stderr");
                for (const auto &field : m_stderrLine.split(' ')) {
                    if (!field.startsWith("reason=")) continue;
                    const auto reason = publicReason(QString::fromLatin1(field.sliced(7)));
                    if (!reason.isEmpty()) summary += QStringLiteral(" reason=") + reason;
                    break;
                }
                m_diagnostics->append(std::move(summary));
            }
            m_stderrLine.clear();
            m_dropStderrLine = false;
        } else if (m_stderrLine.size() >= 512) {
            m_dropStderrLine = true;
        } else if (!m_dropStderrLine) {
            m_stderrLine.append(c);
        }
    }
}

bool ExtensionProcess::send(const QJsonObject &message, quint64 timingAttempt, bool sensitive)
{
    const auto dispatched = [timingAttempt, &message](bool ok) {
        if (timingAttempt) PlaybackTiming::record(timingAttempt, QByteArray::number(message.value(QStringLiteral("id")).toInteger()),
                                                 "resolve-dispatch", ok);
        return ok;
    };
    if (!running()) return dispatched(false);
    QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact);
    line.append('\n');
    const qsizetype size = line.size();
    if (size > defaultLineLimit || m_process->bytesToWrite() + size > 4 * defaultLineLimit) {
        if (sensitive) ExtensionSecrets::wipe(line);
        dispatched(false);
        fail(QStringLiteral("extension_output_limit"));
        return false;
    }
    const qint64 written = m_process->write(line);
    if (sensitive) ExtensionSecrets::wipe(line);
    if (!dispatched(written == size)) {
        fail(QStringLiteral("extension_write_failed"));
        return false;
    }
    return true;
}
void ExtensionProcess::request(Async::RequestId id, QString method, QJsonObject params, int timeoutMs, Reply done, quint64 timingAttempt, bool speculativeCleanup)
{
    if (m_stopping || m_failureReported) {
        done({id, 0, Async::Status::Failed, {}, {QStringLiteral("extension_unavailable"), QStringLiteral("Extension is stopping or restarting")}});
        return;
    }
    const auto purpose = params.value(QStringLiteral("purpose")).toString();
    const bool media = method == QStringLiteral("media.resolve");
    const bool speculative = speculativeCleanup || (media && (purpose == QStringLiteral("prefetch")
        || purpose == QStringLiteral("prepare-next")));
    const bool foreground = media && !speculative;
    const auto leaseSlots = speculativeLeaseCount ? speculativeLeaseCount() : 0;
    // Each speculative lease can exchange its credit for a release. One further
    // wire ID is available for playback while those releases or cancels settle.
    const bool protectPlay = speculative || !m_speculativeWire.isEmpty() || leaseSlots > 0;
    const auto occupied = m_pending.size() + m_cancelOutstanding.size();
    if (occupied + leaseSlots + (protectPlay && !foreground && !speculativeCleanup ? 1 : 0) >= pendingLimit
        || m_nextId == extensionSafeInteger) {
        const auto code = speculative && !speculativeCleanup
            ? QStringLiteral("capacity_exhausted") : QStringLiteral("extension_busy");
        done({id, 0, Async::Status::Failed, {}, {code, QStringLiteral("Extension request limit reached")}});
        return;
    }
    const qint64 wireId = ++m_nextId;
    if (speculative) m_speculativeWire.insert(wireId);
    if (timingAttempt) {
        if (PlaybackTiming::collecting)
            TimingHistory::instance().bind(timingAttempt, m_timingRun, QByteArray::number(wireId));
        PlaybackTiming::record(timingAttempt, PlaybackTiming::attemptToken(timingAttempt) + "/ext:" + m_manifest.status.id.toUtf8()
                               + "/" + QByteArray::number(wireId), "resolve-link", true);
    }
    m_pending.insert(wireId, Pending{id, std::move(method), std::move(params), now() + timeoutMs, false, std::move(done), timingAttempt});
    dispatch();
}
void ExtensionProcess::dispatch()
{
    if (!m_ready) return;
    auto ids = m_pending.keys();
    std::sort(ids.begin(), ids.end());
    for (const auto id : ids) {
        auto it = m_pending.find(id);
        if (it == m_pending.end() || it->sent) continue;
        if (now() >= it->deadline) {
            finish(id, Async::Status::Failed, {}, QStringLiteral("timeout"));
            continue;
        }
        const QJsonObject message{{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("request")},
                                  {QStringLiteral("id"), id}, {QStringLiteral("method"), it->method},
                                  {QStringLiteral("params"), it->params},
                                  {QStringLiteral("deadline_ms"), std::max<qint64>(1, it->deadline - now())}};
        it->sent = true;
        const bool isAuthAnswer = it->method == QStringLiteral("auth.answer");
        if (isAuthAnswer) it->params.remove(QStringLiteral("answer"));
        if (!send(message, it->timingAttempt, isAuthAnswer)) return;
    }
}
void ExtensionProcess::finish(qint64 id, Async::Status status, QJsonObject value, QString code, QString reason,
                              std::optional<qint64> retryAfterMs)
{
    auto it = m_pending.find(id);
    if (it == m_pending.end()) return;
    auto pending = std::move(it.value());
    m_pending.erase(it);
    if (pending.method == QStringLiteral("auth.answer")) pending.params.remove(QStringLiteral("answer"));
    if (!m_cancelOutstanding.contains(id)) m_speculativeWire.remove(id);
    if (pending.sent) remember(m_tombstones, id);
    if (pending.timingAttempt && PlaybackTiming::collecting && status == Async::Status::Ok) {
        const auto lease = extensionLeaseToken(value);
        if (!lease.isEmpty()) {
            const auto hash = QCryptographicHash::hash(lease.toUtf8(), QCryptographicHash::Sha256);
            TimingHistory::instance().bind(pending.timingAttempt, m_timingRun, "lease-" + hash.toHex().left(16));
        }
    }
    if (pending.timingAttempt)
        PlaybackTiming::record(pending.timingAttempt, QByteArray::number(id), pending.sent ? "resolve-reply" : "resolve-dispatch",
                               status == Async::Status::Ok);
    Async::Result<QJsonObject> result;
    result.request = pending.caller;
    result.status = status;
    if (status == Async::Status::Ok) result.value = std::move(value);
    else {
        // Cleanup replaces the retired wire request before the callback can
        // claim its slot for another resolve.
        if ((code == QStringLiteral("timeout") || code == QStringLiteral("stale_connection"))
            && pending.method == QStringLiteral("media.resolve")
            && m_manifest.status.granted.contains(QStringLiteral("lease")))
            releaseAbandonedMedia(pending.params, value);
        QString message;
        if (code == QStringLiteral("needs_sign_in") || code == QStringLiteral("auth_expired"))
            message = QStringLiteral("Sign-in required. Open Accounts and activity to connect or sign in.");
        else if (pending.method == QStringLiteral("media.resolve")
                 && (code != QStringLiteral("extension_request_failed") || !reason.isEmpty())) {
            if (code == QStringLiteral("rendition_unavailable")) {
                message = QStringLiteral("Audio at the requested quality is unavailable");
                if (!reason.isEmpty()) message += QStringLiteral(" (%1: %2)").arg(code, reason);
                else message += QStringLiteral(" (%1)").arg(code);
            } else if (code == QStringLiteral("unavailable") && isSystemicOrUpstreamReason(reason)) {
                message = QStringLiteral("Extension playback is unavailable (%1)").arg(reason);
            } else if (code == QStringLiteral("unavailable")) {
                message = QStringLiteral("This item is unavailable");
                if (!reason.isEmpty()) message += QStringLiteral(" (%1: %2)").arg(code, reason);
                else message += QStringLiteral(" (%1)").arg(code);
            } else {
                message = QStringLiteral("Extension playback is unavailable");
                if (!reason.isEmpty()) message += QStringLiteral(" (%1: %2)").arg(code, reason);
                else message += QStringLiteral(" (%1)").arg(code);
            }
        } else message = QStringLiteral("Extension request did not complete");
        result.error = {std::move(code), message};
        result.error.reason = std::move(reason);
        result.error.retryAfterMs = retryAfterMs;
    }
    if (pending.done) pending.done(std::move(result));
}
void ExtensionProcess::terminate(qint64 id, Async::Status status, const QString &code)
{
    const auto it = m_pending.constFind(id);
    if (it == m_pending.cend()) return;
    const bool sent = it->sent;
    if (sent) {
        m_cancelOutstanding.insert(id, now() + 2000);
        if (it->method == QStringLiteral("media.resolve")
            && m_manifest.status.granted.contains(QStringLiteral("lease")))
            m_abandonedMedia.insert(id, it->params);
    }
    finish(id, status, {}, code);
    if (sent && m_ready) send({{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("cancel")}, {QStringLiteral("id"), id}});
}
void ExtensionProcess::releaseAbandonedMedia(const QJsonObject &params, const QJsonObject &value)
{
    if (params.isEmpty() || value.isEmpty()) return;
    const auto scope = ExtensionConnectionRef::read(params);
    const auto echoedScope = ExtensionConnectionRef::read(value);
    const auto occurrence = params.value(QStringLiteral("occurrence")).toString();
    if (occurrence.isEmpty()) return;
    if (scope ? (echoedScope.has_value() && echoedScope != scope) : echoedScope.has_value()) return;
    const auto token = extensionLeaseToken(value);
    if (token.isEmpty()) return;
    const auto purpose = params.value(QStringLiteral("purpose")).toString();
    const bool speculative = purpose == QStringLiteral("prefetch") || purpose == QStringLiteral("prepare-next");
    if (releaseAbandonedLease) {
        releaseAbandonedLease(token, occurrence, scope, speculative);
        return;
    }
    auto release = scope ? scope->toJson() : QJsonObject{};
    release.insert(QStringLiteral("lease"), token);
    release.insert(QStringLiteral("occurrence"), occurrence);
    request(0, QStringLiteral("lease.release"), std::move(release), 2000, [](auto) {}, 0, speculative);
}
void ExtensionProcess::cancel(Async::RequestId request)
{
    for (const auto id : m_pending.keys()) {
        if (m_pending.value(id).caller != request) continue;
        terminate(id, Async::Status::Canceled, QStringLiteral("canceled"));
        return;
    }
}
void ExtensionProcess::retireConnection(const ExtensionConnectionRef &connection)
{
    if (!m_ready) return;
    send({{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("notify")},
          {QStringLiteral("name"), QStringLiteral("connection.retired")}, {QStringLiteral("data"), connection.toJson()}});
    for (const auto id : m_pending.keys()) {
        if (ExtensionConnectionRef::read(m_pending.value(id).params) == connection)
            terminate(id, Async::Status::Failed, QStringLiteral("stale_connection"));
    }
}
void ExtensionProcess::tick()
{
    if (!m_ready && now() >= m_helloDeadline) { fail(QStringLiteral("extension_hello_timeout")); return; }
    for (const auto id : m_pending.keys()) {
        const auto it = m_pending.constFind(id);
        if (it != m_pending.cend() && now() >= it->deadline)
            terminate(id, Async::Status::Failed, QStringLiteral("timeout"));
    }
    for (const auto id : m_incoming.keys()) {
        const auto incoming = m_incoming.value(id);
        if (incoming && !incoming->active()) finishIncoming(id, {}, QStringLiteral("timeout"));
    }
    forgetExpired(m_tombstones);
    forgetExpired(m_incomingRetired);
    for (const auto deadline : std::as_const(m_cancelOutstanding)) {
        if (deadline <= now()) { fail(QStringLiteral("extension_cancel_timeout")); return; }
    }
}
void ExtensionProcess::clearIncoming()
{
    for (const auto &incoming : std::as_const(m_incoming)) incoming->retire();
    m_incoming.clear();
    m_sensitiveIncoming.clear();
}
void ExtensionProcess::finishIncoming(qint64 id, QJsonObject value, QString code)
{
    const bool sensitive = m_sensitiveIncoming.remove(id);
    const auto incoming = m_incoming.take(id);
    if (!incoming) return;
    if (!incoming->active() && code != QStringLiteral("canceled")) code = QStringLiteral("timeout");
    incoming->retire();
    remember(m_incomingRetired, id);
    QJsonObject reply{{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("reply")}, {QStringLiteral("id"), id}};
    if (code.isEmpty()) reply.insert(QStringLiteral("result"), value);
    else reply.insert(QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code}});
    send(reply, 0, sensitive);
}
void ExtensionProcess::receiveRequest(const QJsonObject &message)
{
    qint64 id = 0, deadline = 0;
    const auto method = message.value(QStringLiteral("method")).toString();
    const auto params = message.value(QStringLiteral("params"));
    if (!extensionPositiveInteger(message.value(QStringLiteral("id")), id) || id <= m_lastIncoming
        || !extensionPositiveInteger(message.value(QStringLiteral("deadline_ms")), deadline)
        || method.isEmpty() || method.size() > 128 || !params.isObject() || m_incoming.size() >= pendingLimit) {
        fail(QStringLiteral("extension_protocol_error"));
        return;
    }
    m_lastIncoming = id;
    auto incoming = std::make_shared<Incoming>(std::min<qint64>(deadline, 8000));
    m_incoming.insert(id, incoming);
    if (method == QStringLiteral("secrets.get") || method == QStringLiteral("secrets.put"))
        m_sensitiveIncoming.insert(id);
    if (!requested) { finishIncoming(id, {}, QStringLiteral("unknown_method")); return; }
    requested(method, params.toObject(), incoming, [self = QPointer(this), id, weak = std::weak_ptr(incoming)](QJsonObject data, QString code) {
        if (self && self->m_incoming.value(id) == weak.lock()) self->finishIncoming(id, std::move(data), std::move(code));
    });
}
void ExtensionProcess::readOutput()
{
    if (m_stopping || m_failureReported) {
        ExtensionSecrets::wipe(m_input);
        m_inputOffset = 0;
        m_process->readAllStandardOutput();
        return;
    }
    const auto activeLineLimit = [&] {
        for (const auto &p : m_pending) {
            if (p.sent && (p.method == QStringLiteral("actions.invoke")
                           || p.method == QStringLiteral("playlists.read"))) {
                return bulkLineLimit;
            }
        }
        return defaultLineLimit;
    };
    const auto compactInput = [&] {
        if (m_inputOffset <= 0) return;
        if (m_inputOffset >= m_input.size()) {
            m_input.clear();
            m_inputOffset = 0;
        } else if (m_inputOffset >= 65536) {
            m_input.remove(0, m_inputOffset);
            m_inputOffset = 0;
        }
    };
    const qsizetype currentLimit = activeLineLimit();
    const qsizetype buffered = m_input.size() - m_inputOffset;
    if (m_process->bytesAvailable() + buffered > 2 * currentLimit) {
        ExtensionSecrets::wipe(m_input);
        m_inputOffset = 0;
        fail(QStringLiteral("extension_protocol_error"));
        return;
    }
    qsizetype consumed = 0;
    while (m_process->bytesAvailable() > 0) {
        const QByteArray chunk = m_process->read(std::min<qint64>(65536, m_process->bytesAvailable()));
        m_input += chunk;
        consumed += chunk.size();
        qsizetype newline = -1;
        while ((newline = m_input.indexOf('\n', m_inputOffset)) >= 0) {
            const qsizetype lineStart = m_inputOffset;
            const qsizetype lineLen = newline - lineStart;
            if (lineLen + 1 > activeLineLimit()) {
                ExtensionSecrets::wipe(m_input);
                m_inputOffset = 0;
                fail(QStringLiteral("extension_protocol_error"));
                return;
            }
            const QByteArrayView lineView(m_input.constData() + lineStart, lineLen);
            QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
            [[maybe_unused]] const QString decoded = decoder.decode(lineView);
            QJsonParseError error;
            const auto document = QJsonDocument::fromJson(
                QByteArray::fromRawData(lineView.data(), lineView.size()), &error);
            // Advance cursor before receive() so re-entrant reads never re-parse this frame.
            m_inputOffset = newline + 1;
            if (decoder.hasError() || error.error != QJsonParseError::NoError || !document.isObject()) {
                ExtensionSecrets::wipe(m_input);
                m_inputOffset = 0;
                fail(QStringLiteral("extension_protocol_error"));
                return;
            }
            const QJsonObject obj = document.object();
            if (obj.value(QStringLiteral("type")) == QStringLiteral("request")
                && obj.value(QStringLiteral("method")) == QStringLiteral("secrets.put")
                && m_input.isDetached() && lineStart + lineLen <= m_input.size()) {
                sodium_memzero(m_input.data() + lineStart, static_cast<size_t>(lineLen));
            }
            receive(obj, lineLen + 1);
            if (m_failureReported || m_stopping) {
                ExtensionSecrets::wipe(m_input);
                m_inputOffset = 0;
                return;
            }
        }
        compactInput();
        if (m_input.size() - m_inputOffset >= activeLineLimit()) {
            ExtensionSecrets::wipe(m_input);
            m_inputOffset = 0;
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
        if (consumed >= 256 * 1024) {
            if (!m_readScheduled) {
                m_readScheduled = true;
                QTimer::singleShot(0, this, [this] {
                    m_readScheduled = false;
                    readOutput();
                });
            }
            return;
        }
    }
}
void ExtensionProcess::receive(const QJsonObject &message, qsizetype lineBytes)
{
    if (message.value(QStringLiteral("v")) != QJsonValue(1)) { fail(QStringLiteral("extension_protocol_error")); return; }
    const QString type = message.value(QStringLiteral("type")).toString();
    if (!m_ready) {
        if (lineBytes > defaultLineLimit) { fail(QStringLiteral("extension_protocol_error")); return; }
        const auto identity = message.value(QStringLiteral("extension")).toObject();
        const auto selected = message.value(QStringLiteral("protocol_version"));
        if (type != QStringLiteral("hello") || !ExtensionProtocol::versions.contains(selected)
            || !m_manifest.protocolVersions.contains(selected)
            || identity.value(QStringLiteral("id")).toString() != m_manifest.status.id
            || identity.value(QStringLiteral("version")).toString() != m_manifest.status.version) {
            fail(QStringLiteral("protocol_mismatch")); return;
        }
        QStringList capabilities;
        if (!message.value(QStringLiteral("capabilities")).isArray()) { fail(QStringLiteral("protocol_mismatch")); return; }
        for (const auto &v : message.value(QStringLiteral("capabilities")).toArray()) capabilities.append(v.toString());
        auto expected = m_manifest.status.granted;
        capabilities.sort(); expected.sort();
        if (capabilities != expected) { fail(QStringLiteral("protocol_mismatch")); return; }
        m_ready = true;
        dispatch();
        if (m_ready && becameReady) becameReady();
        return;
    }
    if (type == QStringLiteral("reply")) {
        qint64 id = 0;
        if (!extensionPositiveInteger(message.value(QStringLiteral("id")), id)) { fail(QStringLiteral("extension_protocol_error")); return; }
        if (message.contains(QStringLiteral("result")) == message.contains(QStringLiteral("error"))
            || (message.contains(QStringLiteral("result")) && !message.value(QStringLiteral("result")).isObject())
            || (message.contains(QStringLiteral("error"))
                && (!message.value(QStringLiteral("error")).isObject()
                    || message.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toString().isEmpty()))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        const auto value = message.value(QStringLiteral("result")).toObject();
        if (m_tombstones.contains(id) || m_cancelOutstanding.contains(id)) {
            m_cancelOutstanding.remove(id);
            m_speculativeWire.remove(id);
            releaseAbandonedMedia(m_abandonedMedia.take(id), value);
            return;
        }
        const auto pending = m_pending.value(id);
        if (!pending.sent) { fail(QStringLiteral("extension_protocol_error")); return; }
        const bool isBulkMethod = pending.method == QStringLiteral("actions.invoke")
            || pending.method == QStringLiteral("playlists.read");
        if (lineBytes > defaultLineLimit && !isBulkMethod) {
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
        if (now() >= pending.deadline) {
            finish(id, Async::Status::Failed, value, QStringLiteral("timeout"));
            return;
        }
        const bool success = message.contains(QStringLiteral("result"));
        const auto scope = ExtensionConnectionRef::read(pending.params);
        if (success && scope && ExtensionConnectionRef::read(value) != scope) {
            finish(id, Async::Status::Failed, value, QStringLiteral("stale_connection"));
            return;
        }
        const auto wireError = message.value(QStringLiteral("error")).toObject();
        const auto code = success ? QString() : requestError(pending.method, wireError, scope);
        std::optional<qint64> retryAfter;
        if (!success && wireError.contains(QStringLiteral("retry_after_ms"))) {
            qint64 delay = 0;
            if (code == QStringLiteral("capacity_exhausted")) {
                if (!extensionPositiveInteger(wireError.value(QStringLiteral("retry_after_ms")), delay)
                    || delay > 60000) {
                    fail(QStringLiteral("extension_protocol_error"));
                    return;
                }
                retryAfter = delay;
            } else if (extensionPositiveInteger(wireError.value(QStringLiteral("retry_after_ms")), delay)) {
                constexpr qint64 kMaxNonCapacityRetryAfterMs = 300000;
                retryAfter = std::min(delay, kMaxNonCapacityRetryAfterMs);
            }
        }
        if (accountReply && (success || code == QStringLiteral("needs_sign_in") || code == QStringLiteral("auth_expired")))
            accountReply(pending.method, scope, code);
        finish(id, success ? Async::Status::Ok : Async::Status::Failed, value, code,
               success ? QString() : publicReason(wireError.value(QStringLiteral("reason")).toString()), retryAfter);
    } else if (lineBytes > defaultLineLimit) {
        fail(QStringLiteral("extension_protocol_error"));
    } else if (type == QStringLiteral("ack")) {
        qint64 sequence = 0;
        if (!extensionPositiveInteger(message.value(QStringLiteral("seq")), sequence)) { fail(QStringLiteral("extension_protocol_error")); return; }
        if (acknowledged) acknowledged(sequence);
    } else if (type == QStringLiteral("request")) {
        receiveRequest(message);
    } else if (type == QStringLiteral("cancel")) {
        qint64 id = 0;
        if (!extensionPositiveInteger(message.value(QStringLiteral("id")), id)
            || (!m_incoming.contains(id) && !m_incomingRetired.contains(id))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        finishIncoming(id, {}, QStringLiteral("canceled"));
    } else if (type == QStringLiteral("notify")) {
        const auto name = message.value(QStringLiteral("name")).toString();
        const auto data = message.value(QStringLiteral("data"));
        if (!data.isObject()
            || (name != QStringLiteral("status") && name != QStringLiteral("work.status")
                && name != QStringLiteral("lease.invalidated"))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        if (name == QStringLiteral("status") && !data.toObject().contains(QStringLiteral("capability"))) {
            const auto state = data.toObject().value(QStringLiteral("state")).toString();
            if (state != QStringLiteral("ready") && state != QStringLiteral("needs-attention") && state != QStringLiteral("unavailable")) {
                fail(QStringLiteral("extension_protocol_error")); return;
            }
        }
        if (notified) notified(name, data.toObject());
    } else if (type == QStringLiteral("log")) {
        const qint64 t = now();
        if (m_logWindowStart == 0 || t - m_logWindowStart >= 1000) {
            m_logWindowStart = t;
            m_logFrameCount = 0;
        }
        if (++m_logFrameCount > maxLogFramesPerSecond) {
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
    } else {
        fail(QStringLiteral("extension_protocol_error"));
    }
}
bool ExtensionProcess::sendEvent(qint64 sequence, const QJsonObject &data)
{
    return m_ready && send({{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("event")},
                            {QStringLiteral("seq"), sequence}, {QStringLiteral("name"), QStringLiteral("playback.session")},
                            {QStringLiteral("data"), data}});
}
void ExtensionProcess::fail(const QString &code)
{
    if (m_failureReported) return;
    diagnostic(code);
    m_failureReported = true;
    m_ready = false;
    m_timer.stop();
    clearIncoming();
    if (running()) killProcessGroup();
    const auto ids = m_pending.keys();
    for (const auto id : ids) finish(id, Async::Status::Failed, {}, code);
    if (stopped) stopped(code, true);
}
void ExtensionProcess::diagnostic(const QString &code)
{
    QFile file(QDir(m_cache).filePath(QStringLiteral("host.log")));
    QByteArray bytes;
    if (file.open(QIODevice::ReadOnly)) {
        if (file.size() > 64 * 1024) file.seek(file.size() - 64 * 1024);
        bytes = file.read(64 * 1024);
        file.close();
    }
    bytes += QByteArray::number(QDateTime::currentMSecsSinceEpoch()) + ' ' + code.toUtf8() + '\n';
    if (bytes.size() > 64 * 1024) bytes = bytes.right(64 * 1024);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
        file.write(bytes);
    }
}
void ExtensionProcess::stop()
{
    m_stopping = true;
    m_ready = false;
    m_timer.stop();
    clearIncoming();
    const auto ids = m_pending.keys();
    for (const auto id : ids) finish(id, Async::Status::Canceled, {}, QStringLiteral("canceled"));
    if (running()) killProcessGroup();
}
