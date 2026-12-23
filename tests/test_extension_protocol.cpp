#include "TestJsonQt.h"
#include "extensions/ExtensionProcess.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTest>
#include <QTemporaryDir>
#include <cerrno>
#include <csignal>
#include <memory>
#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

namespace {
QString fixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_EXTENSION_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../tests/fixtures/extension_fixture.py"))).canonicalFilePath()
        : override;
}
ExtensionManifest fixtureManifest(const QString &fault, bool bidirectional)
{
    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = muzaiten::native::Json::array({1});
    manifest.status.id = "example.fixture";
    manifest.status.version = "1.0";
    manifest.status.executable = (bidirectional ? QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_session_fixture.py"))
                                                : fixturePath()).toStdString();
    manifest.status.capabilities = {"actions", "media.resolve", "playback.report"};
    if (bidirectional) manifest.status.capabilities.push_back("connections");
    manifest.status.granted = manifest.status.capabilities;
    if (!fault.isEmpty()) manifest.arguments = {"--fault", fault.toStdString()};
    return manifest;
}
struct Observations {
    int ready = 0, status = 0, stops = 0;
    bool crashed = false;
    QString stopReason;
    QVector<Async::Result<muzaiten::native::Json>> replies;
};
struct Session {
    QTemporaryDir directory;
    ExtensionProcess process;
    std::shared_ptr<Observations> observed = std::make_shared<Observations>();
    explicit Session(const QString &fault, bool bidirectional = false)
        : process(fixtureManifest(fault, bidirectional), directory.filePath(QStringLiteral("data")).toStdString(),
                  directory.filePath(QStringLiteral("state")).toStdString(),
                  directory.filePath(QStringLiteral("cache")).toStdString())
    {
        process.becameReady = [state = observed] { ++state->ready; };
        process.notified = [state = observed](std::string, muzaiten::native::Json) { ++state->status; };
        process.stopped = [state = observed](std::string reason, bool crashed) {
            ++state->stops; state->stopReason = QString::fromStdString(reason); state->crashed = crashed;
        };
    }
    ExtensionProcess::Reply reply() const
    {
        return [state = observed](Async::Result<muzaiten::native::Json> result) { state->replies.append(std::move(result)); };
    }
    ~Session()
    {
        process.stop();
        [[maybe_unused]] const bool stopped = QTest::qWaitFor([this] { return !process.running(); }, 5000);
    }
};
}

class ExtensionProtocolTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void validHandshakeAndDuplicateReply();
    void malformedMessagesFailPendingRequests_data();
    void malformedMessagesFailPendingRequests();
    void cancelHasOneTerminalResultAndLateReplyKeepsProcessUsable();
    void deadlineHasOneTerminalResultAfterCancelReply();
    void processExitFailsPendingRequest();
    void helperRequestsRespectCancelAndDeadline_data();
    void helperRequestsRespectCancelAndDeadline();
    void helperDirectionRejectsRepeatedAndOverLimitIds_data();
    void helperDirectionRejectsRepeatedAndOverLimitIds();
    void publicReasonAndRequestErrorAllowlist();
    void settingsStartupDeliveryOptIn();
    void processGroupTeardownAndEnvHygiene();
    void logFrameFloodTriggersProtocolError();
    void foregroundPlaybackSlotReservationAndPriorityDispatch();
};

void ExtensionProtocolTest::initTestCase()
{
    QVERIFY2(QFileInfo(fixturePath()).isExecutable(), qPrintable(fixturePath()));
}

// Claim: a valid helper completes the caller's request once, even if its reply
// is duplicated. Rejects counting duplicate replies as another completion or
// treating a recently retired identifier as an unsolicited protocol error.
void ExtensionProtocolTest::validHandshakeAndDuplicateReply()
{
    Session session(QStringLiteral("duplicate-reply"));
    QVERIFY(session.directory.isValid());
    QVERIFY(session.process.start());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->ready == 1; }, 5000));
    session.process.request(42, "actions.invoke", muzaiten::native::Json::object(), 2000, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 1; }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().request, Async::RequestId(42));
    QVERIFY(session.observed->replies.first().ok());
    QCOMPARE(muzaiten::jsonqt::qstr(*session.observed->replies.first().value, "kind"), QStringLiteral("enqueue"));
    QCOMPARE(session.observed->stops, 0);
    QVERIFY(session.process.ready());
}

void ExtensionProtocolTest::malformedMessagesFailPendingRequests_data()
{
    QTest::addColumn<QString>("fault");
    QTest::addColumn<QString>("code");
    QTest::newRow("version") << QStringLiteral("bad-version") << QStringLiteral("protocol_mismatch");
    QTest::newRow("json") << QStringLiteral("bad-json") << QStringLiteral("extension_protocol_error");
    QTest::newRow("utf8") << QStringLiteral("bad-utf8") << QStringLiteral("extension_protocol_error");
    QTest::newRow("oversize-valid-json") << QStringLiteral("oversize-line") << QStringLiteral("extension_protocol_error");
    QTest::newRow("unsolicited-reply") << QStringLiteral("unknown-reply-id") << QStringLiteral("extension_protocol_error");
}

// Claim: invalid framing/handshake or a truly unsolicited reply terminates the
// helper and fails its pending caller once. Oversize input is valid JSON so a
// parser error cannot stand in for enforcing the line limit.
void ExtensionProtocolTest::malformedMessagesFailPendingRequests()
{
    QFETCH(QString, fault);
    QFETCH(QString, code);
    Session session(fault);
    QVERIFY(session.directory.isValid());
    QVERIFY(session.process.start());
    session.process.request(7, "actions.invoke", muzaiten::native::Json::object(), 4000, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->stops == 1 && !session.process.running(); }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().status, Async::Status::Failed);
    QCOMPARE(session.observed->replies.first().error.code, code);
    QCOMPARE(session.observed->stopReason, code);
    QVERIFY(session.observed->crashed);
    QVERIFY(!session.process.ready());
}

// Claim: cancellation gives one Canceled result, and its later wire reply only
// retires a slot. Rejects a second callback or killing the helper for that reply.
void ExtensionProtocolTest::cancelHasOneTerminalResultAndLateReplyKeepsProcessUsable()
{
    Session session(QStringLiteral("late-cancel"));
    QVERIFY(session.directory.isValid());
    QVERIFY(session.process.start());
    QVERIFY(QTest::qWaitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(11, "actions.invoke", muzaiten::native::Json{{"hold", true}}, 4000, session.reply());
    session.process.cancel(11);
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().status, Async::Status::Canceled);
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 1; }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    session.process.request(12, "actions.invoke", muzaiten::native::Json::object(), 2000, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 2; }, 5000));
    QCOMPARE(session.observed->replies.size(), 2);
    QCOMPARE(session.observed->replies.last().request, Async::RequestId(12));
    QVERIFY(session.observed->replies.last().ok());
    QCOMPARE(session.observed->stops, 0);
}

// Claim: the caller's deadline is terminal even when the helper later replies
// to cancel. Rejects a timeout being replaced by the late error or callback.
void ExtensionProtocolTest::deadlineHasOneTerminalResultAfterCancelReply()
{
    Session session(QStringLiteral("never-reply"));
    QVERIFY(session.directory.isValid());
    QVERIFY(session.process.start());
    QVERIFY(QTest::qWaitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(21, "actions.invoke", muzaiten::native::Json::object(), 100, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 1; }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().status, Async::Status::Failed);
    QCOMPARE(session.observed->replies.first().error.code, QStringLiteral("timeout"));
    QCOMPARE(session.observed->stops, 0);
    QVERIFY(session.process.ready());
}

// Claim: helper exit completes an outstanding resolver with a host-owned error.
// Rejects a caller left pending after a process crash.
void ExtensionProtocolTest::processExitFailsPendingRequest()
{
    Session session(QStringLiteral("crash-on-resolve"));
    QVERIFY(session.directory.isValid());
    QVERIFY(session.process.start());
    QVERIFY(QTest::qWaitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(31, "media.resolve", muzaiten::native::Json::object(), 4000, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->stops == 1 && !session.process.running(); }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().error.code, QStringLiteral("extension_exited"));
    QCOMPARE(session.observed->replies.first().status, Async::Status::Failed);
}

void ExtensionProtocolTest::helperRequestsRespectCancelAndDeadline_data()
{
    QTest::addColumn<QString>("fault");
    QTest::newRow("helper-cancels") << QStringLiteral("reverse-cancel");
    QTest::newRow("helper-deadline") << QStringLiteral("reverse-timeout");
}

// The helper receives one terminal result even if the host's asynchronous
// service completes later. Late completion must leave the pipe usable.
void ExtensionProtocolTest::helperRequestsRespectCancelAndDeadline()
{
    QFETCH(QString, fault);
    Session session(fault, true);
    ExtensionProcess::IncomingReply reply;
    std::shared_ptr<ExtensionProcess::Incoming> incoming;
    session.process.requested = [&](std::string method, muzaiten::native::Json, auto token, auto callback) {
        QCOMPARE(method, std::string("connections.open"));
        if (incoming) { callback(muzaiten::native::Json::object(), "connection_removed"); return; }
        incoming = std::move(token);
        reply = std::move(callback);
    };
    QVERIFY(session.process.start());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 1; }, 5000));
    QVERIFY(incoming && !incoming->active());
    QVERIFY(reply);
    reply(muzaiten::native::Json::object(), {});
    // A second result for the same request makes the fixture exit. The
    // observable pipe survives through a harmless host notification.
    session.process.retireConnection({"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1});
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 2; }, 5000));
    QVERIFY(session.process.ready());
    QCOMPARE(session.observed->stops, 0);
}
void ExtensionProtocolTest::helperDirectionRejectsRepeatedAndOverLimitIds_data()
{
    QTest::addColumn<QString>("fault");
    QTest::addColumn<int>("admitted");
    QTest::newRow("repeat") << QStringLiteral("repeat-id") << 1;
    QTest::newRow("over-limit") << QStringLiteral("too-many") << 16;
}

// A malicious helper cannot reuse a request number or fill a seventeenth
// outstanding slot, regardless of how many host-origin requests are active.
void ExtensionProtocolTest::helperDirectionRejectsRepeatedAndOverLimitIds()
{
    QFETCH(QString, fault);
    QFETCH(int, admitted);
    Session session(fault, true);
    QVector<std::shared_ptr<ExtensionProcess::Incoming>> admittedRequests;
    session.process.requested = [&](std::string, muzaiten::native::Json, auto token, auto) { admittedRequests.append(std::move(token)); };
    QVERIFY(session.process.start());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->stops == 1; }, 5000));
    QCOMPARE(session.observed->stopReason, QStringLiteral("extension_protocol_error"));
    QCOMPARE(admittedRequests.size(), admitted);
    for (const auto &request : admittedRequests) QVERIFY(!request->active());
}

void ExtensionProtocolTest::publicReasonAndRequestErrorAllowlist()
{
    const QStringList allowedReasons = {
        QStringLiteral("below_floor"),
        QStringLiteral("player_declined"),
        QStringLiteral("upstream_request_failed"),
        QStringLiteral("player_js_missing"),
        QStringLiteral("player_js_unsupported"),
        QStringLiteral("challenge_solver_unavailable"),
        QStringLiteral("sig_solve_failed"),
        QStringLiteral("n_solve_failed"),
        QStringLiteral("bad_signature_cipher"),
        QStringLiteral("unexpected_response"),
        QStringLiteral("local_storage"),
    };
    for (const QString &reason : allowedReasons) {
        QCOMPARE(ExtensionProcess::publicReason(reason.toStdString()), reason.toStdString());
    }
    for (const QString &rejected : {
             QStringLiteral("https://secret.invalid/token=123"),
             QStringLiteral("arbitrary_internal_error"),
             QStringLiteral("cookie=abc"),
             QStringLiteral("below_floor extra"),
             QString(),
         }) {
        QVERIFY(ExtensionProcess::publicReason(rejected.toStdString()).empty());
    }

    for (const QString &code : {
             QStringLiteral("po_token_unavailable"),
             QStringLiteral("sabr_error"),
             QStringLiteral("sabr_protection_blocked"),
             QStringLiteral("rendition_unavailable"),
             QStringLiteral("upstream_unavailable"),
             QStringLiteral("auth_expired"),
             QStringLiteral("needs_sign_in"),
         }) {
        QCOMPARE(ExtensionProcess::requestError(
                     "media.resolve",
                     muzaiten::native::Json{{"code", muzaiten::jsonqt::jstr(code)}}),
                 code.toStdString());
    }
    // Non-media methods do not admit media-only codes.
    QCOMPARE(ExtensionProcess::requestError(
                 "actions.invoke",
                 muzaiten::native::Json{{"code", "po_token_unavailable"}}),
             std::string("extension_request_failed"));
    // Unrecognized / secret codes collapse to extension_request_failed.
    QCOMPARE(ExtensionProcess::requestError(
                 "media.resolve",
                 muzaiten::native::Json{{"code", "secret_token_xyz"}}),
             std::string("extension_request_failed"));
}

// Claim: declaring helpers receive validated effective settings in the startup
// hello frame; undeclared helpers receive no settings member.
void ExtensionProtocolTest::settingsStartupDeliveryOptIn()
{
    const QString prefsFixture = QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_preferences_fixture.py"));
    QVERIFY2(QFileInfo(prefsFixture).isExecutable(), qPrintable(prefsFixture));

    // 1. Undeclared helper receives no settings key in hello.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = muzaiten::native::Json::array({1});
        manifest.status.id = "example.undeclared";
        manifest.status.version = "1.0";
        manifest.status.executable = prefsFixture.toStdString();
        manifest.arguments = {"--id", manifest.status.id, "--version", manifest.status.version};
        manifest.status.capabilities = {"actions"};
        manifest.status.granted = manifest.status.capabilities;

        ExtensionProcess process(manifest, dir.filePath(QStringLiteral("data")).toStdString(),
                                 dir.filePath(QStringLiteral("state")).toStdString(),
                                 dir.filePath(QStringLiteral("cache")).toStdString());
        auto observed = std::make_shared<Observations>();
        process.becameReady = [observed] { ++observed->ready; };
        process.notified = [observed](std::string, muzaiten::native::Json) { ++observed->status; };
        QVERIFY(process.start());
        QVERIFY(QTest::qWaitFor([&] { return observed->ready == 1; }, 5000));
        process.request(1, "actions.invoke",
                        muzaiten::native::Json{{"action", "inspect-settings"}, {"input", muzaiten::native::Json::object()}},
                        2000, [observed](Async::Result<muzaiten::native::Json> r) { observed->replies.append(std::move(r)); });
        QVERIFY(QTest::qWaitFor([&] { return observed->replies.size() == 1; }, 5000));
        QVERIFY(observed->replies.first().ok());
        const QJsonObject payload = QJsonDocument::fromJson(
            muzaiten::jsonqt::qstr(*observed->replies.first().value, "text").toUtf8()).object();
        QCOMPARE(payload.value(QStringLiteral("has_settings")).toBool(), false);
        QVERIFY(payload.value(QStringLiteral("settings")).isNull());
        process.stop();
        QVERIFY(QTest::qWaitFor([&] { return !process.running(); }, 5000));
    }

    // 2. Declaring helper receives effective settings in hello.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString samplePath = QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_preferences_sample.extension.json"));
        ExtensionManifest manifest = ExtensionManifestReader::read(samplePath.toStdString());
        QVERIFY2(manifest.valid, manifest.status.message.c_str());
        manifest.status.granted = manifest.status.capabilities;

        const muzaiten::native::Json supplied{
            {"prefer_high_quality", false},
            {"preferred_codec", "aac"},
            {"catalogue_page_size", 120},
            {"content_region", "JP"},
        };
        ExtensionProcess process(manifest, dir.filePath(QStringLiteral("data")).toStdString(),
                                 dir.filePath(QStringLiteral("state")).toStdString(),
                                 dir.filePath(QStringLiteral("cache")).toStdString(),
                                 std::make_shared<ExtensionDiagnostics>(), supplied);
        auto observed = std::make_shared<Observations>();
        process.becameReady = [observed] { ++observed->ready; };
        process.notified = [observed](std::string, muzaiten::native::Json) { ++observed->status; };
        QVERIFY(process.start());
        QVERIFY(QTest::qWaitFor([&] { return observed->ready == 1; }, 5000));
        process.request(2, "actions.invoke",
                        muzaiten::native::Json{{"action", "inspect-settings"}, {"input", muzaiten::native::Json::object()}},
                        2000, [observed](Async::Result<muzaiten::native::Json> r) { observed->replies.append(std::move(r)); });
        QVERIFY(QTest::qWaitFor([&] { return observed->replies.size() == 1; }, 5000));
        QVERIFY(observed->replies.first().ok());
        const QJsonObject payload = QJsonDocument::fromJson(
            muzaiten::jsonqt::qstr(*observed->replies.first().value, "text").toUtf8()).object();
        QCOMPARE(payload.value(QStringLiteral("has_settings")).toBool(), true);
        QCOMPARE(payload.value(QStringLiteral("settings")).toObject(),
                 QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(supplied)).object());
        process.stop();
        QVERIFY(QTest::qWaitFor([&] { return !process.running(); }, 5000));
    }
}

void ExtensionProtocolTest::processGroupTeardownAndEnvHygiene()
{
#ifndef Q_OS_UNIX
    QSKIP("Process-group isolation test requires POSIX");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString scriptPath = dir.filePath(QStringLiteral("pg_helper.py"));
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, subprocess, sys

child = subprocess.Popen(["/bin/sleep", "30"])
for raw in sys.stdin:
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        sys.stdout.write(json.dumps({
            "v": 1, "type": "hello", "protocol_version": 1,
            "extension": {"id": "example.pg", "version": "1.0"},
            "capabilities": msg["granted"],
        }) + "\n")
        sys.stdout.flush()
    elif t == "request" and msg.get("method") == "actions.invoke":
        info = {
            "grandchild_pid": child.pid,
            "has_dbus": "DBUS_SESSION_BUS_ADDRESS" in os.environ,
            "has_display": "DISPLAY" in os.environ,
            "has_wayland": "WAYLAND_DISPLAY" in os.environ,
        }
        sys.stdout.write(json.dumps({
            "v": 1, "type": "reply", "id": msg["id"],
            "result": {"kind": "message", "text": json.dumps(info)},
        }) + "\n")
        sys.stdout.flush()
)PY";
    {
        QFile f(scriptPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(script), script.size());
    }
    QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    const QByteArray prevDbus = qgetenv("DBUS_SESSION_BUS_ADDRESS");
    const QByteArray prevDisplay = qgetenv("DISPLAY");
    const QByteArray prevWayland = qgetenv("WAYLAND_DISPLAY");
    const auto restoreEnv = qScopeGuard([&] {
        if (prevDbus.isNull()) qunsetenv("DBUS_SESSION_BUS_ADDRESS"); else qputenv("DBUS_SESSION_BUS_ADDRESS", prevDbus);
        if (prevDisplay.isNull()) qunsetenv("DISPLAY"); else qputenv("DISPLAY", prevDisplay);
        if (prevWayland.isNull()) qunsetenv("WAYLAND_DISPLAY"); else qputenv("WAYLAND_DISPLAY", prevWayland);
    });
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/synthetic-sentinel-bus");
    qputenv("DISPLAY", ":99");
    qputenv("WAYLAND_DISPLAY", "wayland-99");

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = muzaiten::native::Json::array({1});
    manifest.status.id = "example.pg";
    manifest.status.version = "1.0";
    manifest.status.executable = scriptPath.toStdString();
    manifest.status.capabilities = {"actions"};
    manifest.status.granted = manifest.status.capabilities;

    ExtensionProcess process(manifest, dir.filePath(QStringLiteral("data")).toStdString(),
                             dir.filePath(QStringLiteral("state")).toStdString(),
                             dir.filePath(QStringLiteral("cache")).toStdString());
    auto observed = std::make_shared<Observations>();
    process.becameReady = [observed] { ++observed->ready; };
    QVERIFY(process.start());
    QVERIFY(QTest::qWaitFor([&] { return observed->ready == 1; }, 5000));

    process.request(1, "actions.invoke",
                    muzaiten::native::Json{{"action", "probe"}, {"input", muzaiten::native::Json::object()}},
                    3000, [observed](Async::Result<muzaiten::native::Json> r) { observed->replies.append(std::move(r)); });
    QVERIFY(QTest::qWaitFor([&] { return observed->replies.size() == 1; }, 5000));
    QVERIFY(observed->replies.first().ok());
    const QJsonObject info = QJsonDocument::fromJson(
        muzaiten::jsonqt::qstr(*observed->replies.first().value, "text").toUtf8()).object();
    const pid_t grandchildPid = static_cast<pid_t>(info.value(QStringLiteral("grandchild_pid")).toInteger(0));
    QVERIFY(grandchildPid > 0);
    QCOMPARE(info.value(QStringLiteral("has_dbus")).toBool(true), false);
    QCOMPARE(info.value(QStringLiteral("has_display")).toBool(true), false);
    QCOMPARE(info.value(QStringLiteral("has_wayland")).toBool(true), false);
    QCOMPARE(::kill(grandchildPid, 0), 0);

    process.stop();
    QVERIFY(QTest::qWaitFor([&] { return !process.running(); }, 5000));
    QVERIFY(QTest::qWaitFor([&] {
        return ::kill(grandchildPid, 0) == -1 && errno == ESRCH;
    }, 3000));
#endif
}

void ExtensionProtocolTest::logFrameFloodTriggersProtocolError()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString scriptPath = dir.filePath(QStringLiteral("log_flood.py"));
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

for raw in sys.stdin:
    msg = json.loads(raw)
    if msg.get("type") == "hello":
        sys.stdout.write(json.dumps({
            "v": 1, "type": "hello", "protocol_version": 1,
            "extension": {"id": "example.flood", "version": "1.0"},
            "capabilities": msg["granted"],
        }) + "\n")
        for _ in range(400):
            sys.stdout.write('{"v":1,"type":"log"}\n')
        sys.stdout.flush()
)PY";
    {
        QFile f(scriptPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(script), script.size());
    }
    QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = muzaiten::native::Json::array({1});
    manifest.status.id = "example.flood";
    manifest.status.version = "1.0";
    manifest.status.executable = scriptPath.toStdString();
    manifest.status.capabilities = {"actions"};
    manifest.status.granted = manifest.status.capabilities;

    ExtensionProcess process(manifest, dir.filePath(QStringLiteral("data")).toStdString(),
                             dir.filePath(QStringLiteral("state")).toStdString(),
                             dir.filePath(QStringLiteral("cache")).toStdString());
    auto observed = std::make_shared<Observations>();
    process.stopped = [observed](std::string reason, bool crashed) {
        ++observed->stops;
        observed->stopReason = QString::fromStdString(reason);
        observed->crashed = crashed;
    };
    QVERIFY(process.start());
    QVERIFY(QTest::qWaitFor([&] { return observed->stops == 1; }, 5000));
    QCOMPARE(observed->stopReason, QStringLiteral("extension_protocol_error"));
    QVERIFY(observed->crashed);
}

void ExtensionProtocolTest::foregroundPlaybackSlotReservationAndPriorityDispatch()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath(QStringLiteral("wire.jsonl"));
    const QString helloGate = dir.filePath(QStringLiteral("allow-hello"));
    const QString releaseResolve = dir.filePath(QStringLiteral("release-resolve"));
    const QString releaseFetches = dir.filePath(QStringLiteral("release-fetches"));
    const QString scriptPath = dir.filePath(QStringLiteral("priority_helper.py"));

    const QByteArray script = QStringLiteral(R"PY(#!/usr/bin/env python3
import json, pathlib, sys, threading, time

LOG = pathlib.Path(%1)
HELLO_GATE = pathlib.Path(%2)
RELEASE_RESOLVE = pathlib.Path(%3)
RELEASE_FETCHES = pathlib.Path(%4)
LOCK = threading.Lock()

def write_msg(obj):
    with LOCK:
        sys.stdout.write(json.dumps(obj) + "\n")
        sys.stdout.flush()

def log_event(obj):
    with LOCK:
        with LOG.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(obj) + "\n")

held_fetches = []
held_resolves = []

def release_watcher():
    while True:
        time.sleep(0.01)
        if RELEASE_RESOLVE.exists():
            with LOCK:
                items = list(held_resolves)
                held_resolves.clear()
            for req_id in items:
                write_msg({"v": 1, "type": "reply", "id": req_id, "result": {"ok": True}})
        if RELEASE_FETCHES.exists():
            with LOCK:
                items = list(held_fetches)
                held_fetches.clear()
            for req_id in items:
                write_msg({"v": 1, "type": "reply", "id": req_id, "result": {"ok": True}})

threading.Thread(target=release_watcher, daemon=True).start()

for raw in sys.stdin:
    msg = json.loads(raw)
    if msg.get("type") == "hello":
        while not HELLO_GATE.exists():
            time.sleep(0.01)
        write_msg({
            "v": 1, "type": "hello", "protocol_version": 1,
            "extension": {"id": "example.priority", "version": "1.0"},
            "capabilities": msg["granted"],
        })
    elif msg.get("type") == "request":
        method = msg["method"]
        params = msg.get("params") or {}
        log_event({"id": msg["id"], "method": method, "purpose": params.get("purpose", ""),
                   "tag": params.get("tag", "")})
        if method == "resource.fetch" and params.get("hold"):
            with LOCK:
                held_fetches.append(msg["id"])
        elif method == "media.resolve" and params.get("hold"):
            with LOCK:
                held_resolves.append(msg["id"])
        else:
            write_msg({"v": 1, "type": "reply", "id": msg["id"], "result": {"ok": True}})
)PY")
                                  .arg(QString::fromUtf8(QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
                                       QString::fromUtf8(QJsonDocument(QJsonArray{helloGate}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
                                       QString::fromUtf8(QJsonDocument(QJsonArray{releaseResolve}).toJson(QJsonDocument::Compact)).mid(1).chopped(1),
                                       QString::fromUtf8(QJsonDocument(QJsonArray{releaseFetches}).toJson(QJsonDocument::Compact)).mid(1).chopped(1))
                                  .toUtf8();
    {
        QFile f(scriptPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(f.write(script), script.size());
    }
    QVERIFY(QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    const auto touch = [](const QString &p) {
        QFile f(p);
        return f.open(QIODevice::WriteOnly | QIODevice::Truncate);
    };
    const auto readLog = [&logPath]() {
        QVector<QJsonObject> rows;
        QFile f(logPath);
        if (!f.open(QIODevice::ReadOnly)) return rows;
        for (const QByteArray &line : f.readAll().split('\n')) {
            if (line.trimmed().isEmpty()) continue;
            rows.append(QJsonDocument::fromJson(line).object());
        }
        return rows;
    };

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = muzaiten::native::Json::array({1});
    manifest.status.id = "example.priority";
    manifest.status.version = "1.0";
    manifest.status.executable = scriptPath.toStdString();
    manifest.status.capabilities = {"actions", "catalogue", "lease", "media.resolve", "resource.fetch"};
    manifest.status.granted = manifest.status.capabilities;

    ExtensionProcess process(manifest, dir.filePath(QStringLiteral("data")).toStdString(),
                             dir.filePath(QStringLiteral("state")).toStdString(),
                             dir.filePath(QStringLiteral("cache")).toStdString());
    auto observed = std::make_shared<Observations>();
    process.becameReady = [observed] { ++observed->ready; };
    process.stopped = [observed](std::string reason, bool crashed) {
        ++observed->stops;
        observed->stopReason = QString::fromStdString(reason);
        observed->crashed = crashed;
    };
    const auto stopOnExit = qScopeGuard([&] {
        process.stop();
        [[maybe_unused]] const bool done = QTest::qWaitFor([&] { return !process.running(); }, 5000);
    });

    // 1. Queue mixed-tier requests BEFORE hello completes and verify dispatch order:
    //    Tier 0 (foreground media.resolve, lease.release) -> Tier 1 (actions.invoke)
    //    -> Tier 2 (catalogue.detail, speculative media.resolve) -> Tier 3 (resource.fetch).
    QVERIFY(process.start());
    process.request(1, "resource.fetch", muzaiten::native::Json{{"tag", "t3-fetch"}}, 4000,
                    [observed](auto r) { observed->replies.append(std::move(r)); });
    process.request(2, "catalogue.detail", muzaiten::native::Json{{"tag", "t2-cat"}}, 4000,
                    [observed](auto r) { observed->replies.append(std::move(r)); });
    process.request(3, "media.resolve", muzaiten::native::Json{{"purpose", "prefetch"}, {"tag", "t2-prefetch"}}, 4000,
                    [observed](auto r) { observed->replies.append(std::move(r)); });
    process.request(4, "actions.invoke", muzaiten::native::Json{{"tag", "t1-action"}}, 4000,
                    [observed](auto r) { observed->replies.append(std::move(r)); });
    process.request(5, "media.resolve", muzaiten::native::Json{{"purpose", "play"}, {"tag", "t0-play"}}, 4000,
                    [observed](auto r) { observed->replies.append(std::move(r)); });
    process.request(6, "lease.release", muzaiten::native::Json{{"tag", "t0-lease"}}, 4000,
                    [observed](auto r) { observed->replies.append(std::move(r)); });

    QVERIFY(touch(helloGate));
    QVERIFY(QTest::qWaitFor([&] { return observed->ready == 1 && observed->replies.size() == 6; }, 5000));
    const auto phase1 = readLog();
    QCOMPARE(phase1.size(), 6);
    QCOMPARE(phase1.at(0).value(QStringLiteral("tag")).toString(), QStringLiteral("t0-play"));
    QCOMPARE(phase1.at(1).value(QStringLiteral("tag")).toString(), QStringLiteral("t0-lease"));
    QCOMPARE(phase1.at(2).value(QStringLiteral("tag")).toString(), QStringLiteral("t1-action"));
    QCOMPARE(phase1.at(3).value(QStringLiteral("tag")).toString(), QStringLiteral("t2-cat"));
    QCOMPARE(phase1.at(4).value(QStringLiteral("tag")).toString(), QStringLiteral("t2-prefetch"));
    QCOMPARE(phase1.at(5).value(QStringLiteral("tag")).toString(), QStringLiteral("t3-fetch"));

    // 2. Unconditional 2-slot reservation with leaseSlots == 0 under a 16-item resource.fetch flood:
    //    only 14 resource.fetch are admitted; 15th and 16th fail with extension_busy;
    //    foreground media.resolve (play) and lease.release both succeed using the 2 reserved slots.
    int busyCount = 0;
    int fetchOkCount = 0;
    for (int i = 0; i < 16; ++i) {
        process.request(100 + i, "resource.fetch",
                        muzaiten::native::Json{{"hold", true}, {"tag", "flood-" + std::to_string(i)}}, 4000,
                        [&](Async::Result<muzaiten::native::Json> r) {
                            if (r.ok()) ++fetchOkCount;
                            else if (r.error.code == "extension_busy") ++busyCount;
                        });
    }
    QCOMPARE(busyCount, 2);
    QVERIFY(QTest::qWaitFor([&] { return readLog().size() == 6 + 14; }, 5000));

    // Also verify resource.consumed is deferred while foreground media.resolve is in flight,
    // and flushes cleanly once media.resolve completes.
    bool playDone = false;
    bool playOk = false;
    process.request(200, "media.resolve",
                    muzaiten::native::Json{{"purpose", "play"}, {"hold", true}, {"tag", "fg-under-flood"}}, 4000,
                    [&](Async::Result<muzaiten::native::Json> r) {
                        playDone = true;
                        playOk = r.ok();
                    });
    bool leaseDone = false;
    bool leaseOk = false;
    process.request(201, "lease.release",
                    muzaiten::native::Json{{"tag", "lease-under-flood"}}, 4000,
                    [&](Async::Result<muzaiten::native::Json> r) {
                        leaseDone = true;
                        leaseOk = r.ok();
                    });
    QVERIFY(QTest::qWaitFor([&] { return leaseDone; }, 5000));
    QVERIFY(leaseOk);

    int consumedOk = 0;
    for (int i = 0; i < 3; ++i) {
        process.request(300 + i, "resource.consumed",
                        muzaiten::native::Json{{"tag", "deferred-consumed-" + std::to_string(i)}}, 4000,
                        [&](Async::Result<muzaiten::native::Json> r) {
                            if (r.ok()) ++consumedOk;
                        });
    }
    QTest::qWait(80);
    QCOMPARE(playDone, false);
    QCOMPARE(consumedOk, 0);
    for (const auto &row : readLog()) {
        QVERIFY(row.value(QStringLiteral("method")).toString() != QStringLiteral("resource.consumed"));
    }

    QVERIFY(touch(releaseResolve));
    QVERIFY(QTest::qWaitFor([&] { return playDone; }, 5000));
    QVERIFY(playOk);

    QVERIFY(touch(releaseFetches));
    QVERIFY(QTest::qWaitFor([&] { return fetchOkCount == 14 && consumedOk == 3 && process.idle(); }, 5000));
    QCOMPARE(observed->stops, 0);
}

QTEST_GUILESS_MAIN(ExtensionProtocolTest)
#include "test_extension_protocol.moc"
