#include "extensions/ExtensionProcess.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QTest>
#include <QTemporaryDir>
#include <memory>

namespace {
QString fixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_EXTENSION_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../tests/fixtures/extension_fixture.py"))).canonicalFilePath()
        : override;
}
ExtensionManifest fixtureManifest(const QString &fault)
{
    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.status.id = QStringLiteral("example.fixture");
    manifest.status.version = QStringLiteral("1.0");
    manifest.status.executable = fixturePath();
    manifest.status.capabilities = {QStringLiteral("actions"), QStringLiteral("media.resolve"), QStringLiteral("playback.report")};
    if (!fault.isEmpty()) manifest.arguments = {QStringLiteral("--fault"), fault};
    return manifest;
}
struct Observations {
    int ready = 0, status = 0, stops = 0;
    bool crashed = false;
    QString stopReason;
    QVector<Async::Result<QJsonObject>> replies;
};
struct Session {
    QTemporaryDir directory;
    ExtensionProcess process;
    std::shared_ptr<Observations> observed = std::make_shared<Observations>();
    explicit Session(const QString &fault)
        : process(fixtureManifest(fault), directory.filePath(QStringLiteral("data")),
                  directory.filePath(QStringLiteral("state")), directory.filePath(QStringLiteral("cache")))
    {
        process.becameReady = [state = observed] { ++state->ready; };
        process.statusChanged = [state = observed](QString, QString) { ++state->status; };
        process.stopped = [state = observed](QString reason, bool crashed) {
            ++state->stops; state->stopReason = std::move(reason); state->crashed = crashed;
        };
    }
    ExtensionProcess::Reply reply() const
    {
        return [state = observed](Async::Result<QJsonObject> result) { state->replies.append(std::move(result)); };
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
    session.process.request(42, QStringLiteral("actions.invoke"), {}, 2000, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 1; }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().request, Async::RequestId(42));
    QVERIFY(session.observed->replies.first().ok());
    QCOMPARE(session.observed->replies.first().value->value(QStringLiteral("kind")).toString(), QStringLiteral("enqueue"));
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
    session.process.request(7, QStringLiteral("actions.invoke"), {}, 4000, session.reply());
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
    session.process.request(11, QStringLiteral("actions.invoke"), {{QStringLiteral("hold"), true}}, 4000, session.reply());
    session.process.cancel(11);
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().status, Async::Status::Canceled);
    QVERIFY(QTest::qWaitFor([&] { return session.observed->status == 1; }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    session.process.request(12, QStringLiteral("actions.invoke"), {}, 2000, session.reply());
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
    session.process.request(21, QStringLiteral("actions.invoke"), {}, 100, session.reply());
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
    session.process.request(31, QStringLiteral("media.resolve"), {}, 4000, session.reply());
    QVERIFY(QTest::qWaitFor([&] { return session.observed->stops == 1 && !session.process.running(); }, 5000));
    QCOMPARE(session.observed->replies.size(), 1);
    QCOMPARE(session.observed->replies.first().error.code, QStringLiteral("extension_exited"));
    QCOMPARE(session.observed->replies.first().status, Async::Status::Failed);
}

QTEST_GUILESS_MAIN(ExtensionProtocolTest)
#include "test_extension_protocol.moc"
