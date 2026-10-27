#include "extensions/ExtensionProcess.h"
#include "Version.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QStringDecoder>
#include <algorithm>
#include <cmath>
#include <limits>
#include <chrono>

namespace {
constexpr qsizetype lineLimit = 1024 * 1024;
constexpr qint64 safeInteger = 9007199254740991LL;
qint64 now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
bool integer(const QJsonValue &value, qint64 &out)
{
    if (!value.isDouble()) return false;
    const double number = value.toDouble();
    if (!std::isfinite(number) || number <= 0 || number > static_cast<double>(safeInteger)
        || std::floor(number) != number) return false;
    out = static_cast<qint64>(number);
    return true;
}
}
ExtensionProcess::ExtensionProcess(ExtensionManifest manifest, QString data, QString state,
                                   QString cache, QObject *parent)
    : QObject(parent), m_manifest(std::move(manifest)), m_data(std::move(data)),
      m_state(std::move(state)), m_cache(std::move(cache))
{
    m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &ExtensionProcess::tick);
}
ExtensionProcess::~ExtensionProcess()
{
    if (m_process && m_process->state() != QProcess::NotRunning) {
        auto *process = m_process;
        process->setParent(nullptr);
        process->disconnect(this);
        connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), process, &QObject::deleteLater);
        process->kill();
    }
}
bool ExtensionProcess::running() const { return m_process && m_process->state() != QProcess::NotRunning; }
bool ExtensionProcess::idle() const { return m_pending.isEmpty() && m_cancelOutstanding.isEmpty(); }
bool ExtensionProcess::start()
{
    if (running()) return true;
    for (const auto &directory : {m_data, m_state, m_cache}) {
        if (!QDir().mkpath(directory)) { fail(QStringLiteral("extension_directory_failed")); return false; }
    }
    if (m_process) m_process->deleteLater();
    m_process = new QProcess(this);
    m_input.clear();
    m_tombstones.clear();
    m_cancelOutstanding.clear();
    m_nextId = 0;
    m_ready = m_stopping = m_failureReported = false;
    QProcessEnvironment environment;
    const auto inherited = QProcessEnvironment::systemEnvironment();
    for (const auto &key : inherited.keys()) {
        if (key == QStringLiteral("HOME") || key == QStringLiteral("PATH") || key == QStringLiteral("LANG")
            || key.startsWith(QStringLiteral("LC_")) || key.startsWith(QStringLiteral("XDG_"))
            || key == QStringLiteral("DBUS_SESSION_BUS_ADDRESS") || key == QStringLiteral("WAYLAND_DISPLAY")
            || key == QStringLiteral("DISPLAY")) environment.insert(key, inherited.value(key));
    }
    environment.insert(QStringLiteral("MUZAITEN_EXTENSION_DATA_DIR"), m_data);
    environment.insert(QStringLiteral("MUZAITEN_EXTENSION_STATE_DIR"), m_state);
    environment.insert(QStringLiteral("MUZAITEN_EXTENSION_CACHE_DIR"), m_cache);
    m_process->setProcessEnvironment(environment);
    m_process->setWorkingDirectory(m_data);
    m_process->setProgram(m_manifest.status.executable);
    m_process->setArguments(m_manifest.arguments);
    connect(m_process, &QProcess::started, this, [this] {
        send({{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("hello")},
              {QStringLiteral("protocol_versions"), QJsonArray{1}},
              {QStringLiteral("host"), QJsonObject{{QStringLiteral("name"), QStringLiteral("muzaiten")},
                                                  {QStringLiteral("version"), QString::fromLatin1(MUZAITEN_VERSION)}}},
              {QStringLiteral("granted"), QJsonArray::fromStringList(m_manifest.status.capabilities)}});
    });
    connect(m_process, &QProcess::readyReadStandardOutput, this, &ExtensionProcess::readOutput);
    // Extension output is untrusted and can contain credentials. Drain stderr without logging it.
    connect(m_process, &QProcess::readyReadStandardError, this, [this] { m_process->readAllStandardError(); });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail(QStringLiteral("extension_failed_to_start"));
    });
    connect(m_process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this](int, QProcess::ExitStatus) {
        m_ready = false;
        m_timer.stop();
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
    return true;
}
bool ExtensionProcess::send(const QJsonObject &message)
{
    if (!running()) return false;
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    if (line.size() > lineLimit || m_process->bytesToWrite() + line.size() > 4 * lineLimit) {
        fail(QStringLiteral("extension_output_limit"));
        return false;
    }
    if (m_process->write(line) != line.size()) { fail(QStringLiteral("extension_write_failed")); return false; }
    return true;
}
void ExtensionProcess::request(Async::RequestId id, QString method, QJsonObject params, int timeoutMs, Reply done)
{
    if (m_pending.size() + m_cancelOutstanding.size() >= 16 || m_nextId == safeInteger || m_stopping || m_failureReported) {
        done({id, 0, Async::Status::Failed, {}, {QStringLiteral("extension_busy"), QStringLiteral("Extension request limit reached")}});
        return;
    }
    const qint64 wireId = ++m_nextId;
    m_pending.insert(wireId, Pending{id, std::move(method), std::move(params), now() + timeoutMs, false, std::move(done)});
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
        const QJsonObject message{{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("request")},
                                  {QStringLiteral("id"), id}, {QStringLiteral("method"), it->method},
                                  {QStringLiteral("params"), it->params},
                                  {QStringLiteral("deadline_ms"), std::max<qint64>(1, it->deadline - now())}};
        it->sent = true;
        if (!send(message)) return;
    }
}
void ExtensionProcess::finish(qint64 id, Async::Status status, QJsonObject value, QString code)
{
    auto it = m_pending.find(id);
    if (it == m_pending.end()) return;
    auto pending = std::move(it.value());
    m_pending.erase(it);
    if (m_tombstones.size() >= 256) {
        auto oldest = std::min_element(m_tombstones.begin(), m_tombstones.end());
        m_tombstones.erase(oldest);
    }
    m_tombstones.insert(id, now() + 120000);
    Async::Result<QJsonObject> result;
    result.request = pending.caller;
    result.status = status;
    if (status == Async::Status::Ok) result.value = std::move(value);
    else result.error = {std::move(code), QStringLiteral("Extension request did not complete")};
    if (pending.done) pending.done(std::move(result));
}
void ExtensionProcess::cancel(Async::RequestId request)
{
    const auto ids = m_pending.keys();
    for (const auto id : ids) {
        const auto it = m_pending.constFind(id);
        if (it == m_pending.cend() || it->caller != request) continue;
        const bool sent = it->sent;
        if (sent) m_cancelOutstanding.insert(id, now() + 2000);
        finish(id, Async::Status::Canceled, {}, QStringLiteral("canceled"));
        if (sent) send({{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("cancel")}, {QStringLiteral("id"), id}});
        return;
    }
}
void ExtensionProcess::tick()
{
    if (!m_ready && now() >= m_helloDeadline) { fail(QStringLiteral("extension_hello_timeout")); return; }
    const auto ids = m_pending.keys();
    for (const auto id : ids) {
        const auto it = m_pending.constFind(id);
        if (it == m_pending.cend() || now() < it->deadline) continue;
        const bool sent = it->sent;
        if (sent) m_cancelOutstanding.insert(id, now() + 2000);
        finish(id, Async::Status::Failed, {}, QStringLiteral("timeout"));
        if (sent) send({{QStringLiteral("v"), 1}, {QStringLiteral("type"), QStringLiteral("cancel")}, {QStringLiteral("id"), id}});
    }
    for (auto it = m_tombstones.begin(); it != m_tombstones.end();) {
        if (it.value() <= now()) it = m_tombstones.erase(it); else ++it;
    }
    for (auto it = m_cancelOutstanding.cbegin(); it != m_cancelOutstanding.cend(); ++it) {
        if (it.value() <= now()) { fail(QStringLiteral("extension_cancel_timeout")); return; }
    }
}
void ExtensionProcess::readOutput()
{
    if (m_stopping || m_failureReported) {
        m_input.clear();
        m_process->readAllStandardOutput();
        return;
    }
    qsizetype consumed = 0;
    while (m_process->bytesAvailable() > 0) {
        const QByteArray chunk = m_process->read(std::min<qint64>(65536, m_process->bytesAvailable()));
        m_input += chunk;
        consumed += chunk.size();
        qsizetype newline = -1;
        while ((newline = m_input.indexOf('\n')) >= 0) {
            if (newline + 1 > lineLimit) { fail(QStringLiteral("extension_protocol_error")); return; }
            const QByteArray line = m_input.left(newline);
            m_input.remove(0, newline + 1);
            QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
            [[maybe_unused]] const QString decoded = decoder.decode(line);
            QJsonParseError error;
            const auto document = QJsonDocument::fromJson(line, &error);
            if (decoder.hasError() || error.error != QJsonParseError::NoError || !document.isObject()) {
                fail(QStringLiteral("extension_protocol_error")); return;
            }
            receive(document.object());
            if (m_failureReported || m_stopping) return;
        }
        if (m_input.size() >= lineLimit) { fail(QStringLiteral("extension_protocol_error")); return; }
        if (consumed >= 256 * 1024) {
            QTimer::singleShot(0, this, &ExtensionProcess::readOutput);
            return;
        }
    }
}
void ExtensionProcess::receive(const QJsonObject &message)
{
    if (message.value(QStringLiteral("v")) != QJsonValue(1)) { fail(QStringLiteral("extension_protocol_error")); return; }
    const QString type = message.value(QStringLiteral("type")).toString();
    if (!m_ready) {
        const auto identity = message.value(QStringLiteral("extension")).toObject();
        if (type != QStringLiteral("hello") || message.value(QStringLiteral("protocol_version")) != QJsonValue(1)
            || identity.value(QStringLiteral("id")).toString() != m_manifest.status.id
            || identity.value(QStringLiteral("version")).toString() != m_manifest.status.version) {
            fail(QStringLiteral("protocol_mismatch")); return;
        }
        QStringList capabilities;
        if (!message.value(QStringLiteral("capabilities")).isArray()) { fail(QStringLiteral("protocol_mismatch")); return; }
        for (const auto &v : message.value(QStringLiteral("capabilities")).toArray()) capabilities.append(v.toString());
        auto expected = m_manifest.status.capabilities;
        capabilities.sort(); expected.sort();
        if (capabilities != expected) { fail(QStringLiteral("protocol_mismatch")); return; }
        m_ready = true;
        dispatch();
        if (m_ready && becameReady) becameReady();
        return;
    }
    if (type == QStringLiteral("reply")) {
        qint64 id = 0;
        if (!integer(message.value(QStringLiteral("id")), id)) { fail(QStringLiteral("extension_protocol_error")); return; }
        if (m_tombstones.contains(id) || m_cancelOutstanding.contains(id)) { m_cancelOutstanding.remove(id); return; }
        if (!m_pending.contains(id) || !m_pending.value(id).sent
            || message.contains(QStringLiteral("result")) == message.contains(QStringLiteral("error"))
            || (message.contains(QStringLiteral("result")) && !message.value(QStringLiteral("result")).isObject())
            || (message.contains(QStringLiteral("error"))
                && (!message.value(QStringLiteral("error")).isObject()
                    || message.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toString().isEmpty()))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        const bool success = message.contains(QStringLiteral("result"));
        finish(id, success ? Async::Status::Ok : Async::Status::Failed,
               message.value(QStringLiteral("result")).toObject(), QStringLiteral("extension_request_failed"));
    } else if (type == QStringLiteral("ack")) {
        qint64 sequence = 0;
        if (!integer(message.value(QStringLiteral("seq")), sequence)) { fail(QStringLiteral("extension_protocol_error")); return; }
        if (acknowledged) acknowledged(sequence);
    } else if (type == QStringLiteral("notify") && message.value(QStringLiteral("name")).toString() == QStringLiteral("status")) {
        const auto data = message.value(QStringLiteral("data")).toObject();
        const QString state = data.value(QStringLiteral("state")).toString();
        if (state != QStringLiteral("ready") && state != QStringLiteral("needs-attention") && state != QStringLiteral("unavailable")) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        // Only host-owned copy is exposed. Arbitrary extension strings may contain a resolved URL.
        if (statusChanged) statusChanged(state, QString());
    } else if (type != QStringLiteral("log")) {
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
    if (running()) m_process->kill();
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
    const auto ids = m_pending.keys();
    for (const auto id : ids) finish(id, Async::Status::Canceled, {}, QStringLiteral("canceled"));
    if (running()) m_process->kill();
}
