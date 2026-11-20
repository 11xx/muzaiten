#include "RuntimeFixture.h"
#include "core/MediaRef.h"
#include "extensions/ExtensionHost.h"
#include "player/PlaybackSessionEvent.h"
#include "ui/ExtensionsDialog.h"

#include <QComboBox>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QDBusVariant>
#include <algorithm>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>

using namespace Qt::StringLiterals;

namespace {
const auto first = u"fixture.first"_s;
const auto second = u"fixture.second"_s;
const auto slot = u"credential"_s;

class Fixture {
public:
    RuntimeFixture runtime;
    const QDir root{qEnvironmentVariable("MUZAITEN_STATE_ROOT")};
    ExtensionHost *host() { return runtime.core().extensionHost(); }

    bool add(const QString &id, const QString &version = u"1"_s)
    {
        const auto dir = root.filePath(u"data/extensions"_s);
        if (!QDir().mkpath(dir)) return false;
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, id}, {u"version"_s, version},
            {u"executable"_s, qEnvironmentVariable("MUZAITEN_SECRETS_FIXTURE")}, {u"args"_s, QJsonArray{id, version}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s, u"work.status"_s, u"playback.report"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"secrets"_s}}, {u"secret_slots"_s, QJsonArray{slot, u"other"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{{u"id"_s, u"fixture"_s}, {u"label"_s, u"Fixture"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}}}}};
        QFile file(QDir(dir).filePath(id + u".extension.json"_s));
        const auto bytes = QJsonDocument(manifest).toJson();
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }
    bool start()
    {
        return runtime.start() && QTest::qWaitFor([this] {
            return host()->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        });
    }
    ExtensionStatus status(const QString &id = first)
    {
        for (const auto &candidate : host()->extensions()) if (candidate.id == id) return candidate;
        return {};
    }
    ExtensionConnectionStatus connection(const QString &id = first)
    {
        for (const auto &row : status(id).connections) if (!row.retired) return row;
        return {};
    }
    bool command(const QString &name, const QString &id, QJsonObject params = {})
    {
        params.insert(u"id"_s, id);
        return host()->handleIpc(u"extensions-"_s + name, params).value(u"ok"_s).toBool();
    }
    bool connectHelper(const QString &id = first) { return command(u"connect"_s, id); }
    bool grant(const QString &id = first, bool secrets = true)
    {
        return host()->setEnabled(id, true, false, secrets ? QStringList{u"secrets"_s} : QStringList{});
    }
    QJsonObject storage() { return host()->handleIpc(u"extensions-status"_s, {}).value(u"secret_storage"_s).toObject(); }

    std::shared_ptr<QString> invoke(QJsonObject input, const QString &id = first)
    {
        auto observed = std::make_shared<QString>();
        host()->invokeAction(id, u"fixture"_s, input, [observed](Async::Result<ActionResult> response) {
            *observed = response.ok() ? response.value->message : u"host-error"_s;
        });
        return observed;
    }
    QString run(QJsonObject input, const QString &id = first)
    {
        const auto observed = invoke(std::move(input), id);
        return QTest::qWaitFor([observed] { return !observed->isEmpty(); }, 6500) ? *observed : u"no-reply"_s;
    }
    QString call(const QString &operation, const QString &expect = {}, const QString &id = first,
                 const QString &name = slot)
    {
        return run({{u"op"_s, operation}, {u"expect"_s, expect}, {u"slot"_s, name}}, id);
    }
    void retainWork()
    {
        PlaybackSessionEvent event;
        event.trackPath = MediaRef{first, u"fixture-item"_s}.toUri();
        event.sessionId = u"synthetic-session"_s;
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Started;
        event.atMs = 456;
        host()->recordSessionEvent(event);
    }
};

class FaultService final : public QDBusVirtualObject {
public:
    enum Mode { Denied, Locked, LockedDefault, HoldSearch, DeletePrompt, HoldDelete };
    Mode mode = Denied;
    int searches = 0, deletes = 0, continuationCalls = 0, dismissed = 0;
    QDBusMessage held;
    explicit FaultService(QString name)
        : busName(std::move(name)), bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, busName)) {}
    ~FaultService() override { stop(); }
    bool start()
    {
        return bus.registerVirtualObject(u"/org/freedesktop/secrets"_s, this, QDBusConnection::SubPath)
            && bus.registerService(u"org.freedesktop.secrets"_s);
    }
    void stop()
    {
        if (!bus.isConnected()) return;
        bus.unregisterService(u"org.freedesktop.secrets"_s);
        QDBusConnection::disconnectFromBus(busName);
        bus = QDBusConnection(QString());
    }
    QString introspect(const QString &) const override { return {}; }
    static QVariantList matches(bool unlocked, bool locked)
    {
        const QList<QDBusObjectPath> item{QDBusObjectPath(u"/org/freedesktop/secrets/collection/fixture/item"_s)};
        return {QVariant::fromValue(unlocked ? item : QList<QDBusObjectPath>{}),
                QVariant::fromValue(locked ? item : QList<QDBusObjectPath>{})};
    }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override
    {
        if (message.member() == u"SearchItems"_s) {
            ++searches;
            if (mode == Denied)
                return connection.send(message.createErrorReply(QDBusError::AccessDenied, u"fixture refusal"_s));
            if (mode == HoldSearch) {
                held = message;
                return true;
            }
            return connection.send(message.createReply(matches(mode == DeletePrompt || mode == HoldDelete, mode == Locked)));
        }
        if (message.member() == u"Delete"_s) {
            ++deletes;
            if (mode == HoldDelete) {
                held = message;
                return true;
            }
            return connection.send(message.createReply(QVariant::fromValue(
                QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))));
        }
        if (message.member() == u"Dismiss"_s) {
            ++dismissed;
            return connection.send(message.createReply());
        }
        ++continuationCalls;
        if (mode == LockedDefault && message.member() == u"ReadAlias"_s)
            return connection.send(message.createReply(QVariant::fromValue(
                QDBusObjectPath(u"/org/freedesktop/secrets/collection/fixture"_s))));
        if (mode == LockedDefault && message.member() == u"Get"_s)
            return connection.send(message.createReply(QVariant::fromValue(QDBusVariant(true))));
        return connection.send(message.createErrorReply(QDBusError::UnknownMethod, u"unexpected call"_s));
    }
    bool release(const QVariantList &reply)
    {
        const bool sent = bus.send(held.createReply(reply));
        held = {};
        return sent;
    }
private:
    QString busName;
    QDBusConnection bus;
};

bool lockDefaultCollection()
{
    const auto service = u"org.freedesktop.secrets"_s;
    const auto path = u"/org/freedesktop/secrets"_s;
    const auto interface = u"org.freedesktop.Secret.Service"_s;
    const auto bus = QDBusConnection::sessionBus();
    auto alias = QDBusMessage::createMethodCall(service, path, interface, u"ReadAlias"_s);
    alias << u"default"_s;
    const auto collection = bus.call(alias, QDBus::Block, 2000);
    if (collection.type() != QDBusMessage::ReplyMessage || collection.arguments().size() != 1) return false;
    const auto object = qvariant_cast<QDBusObjectPath>(collection.arguments().first());
    if (object.path().isEmpty() || object.path() == u"/"_s) return false;
    auto lock = QDBusMessage::createMethodCall(service, path, interface, u"Lock"_s);
    lock << QVariant::fromValue(QList<QDBusObjectPath>{object});
    return bus.call(lock, QDBus::Block, 2000).type() == QDBusMessage::ReplyMessage;
}

bool choose(ExtensionsDialog &manager, int index)
{
    auto *combo = manager.findChild<QComboBox *>(u"extensionSecretBackend"_s);
    if (!combo || !QTest::qWaitFor([combo] { return combo->isEnabled(); })) return false;
    if (combo->currentIndex() == index) return false;
    combo->setFocus();
    QTest::keyClick(combo, index == 1 ? Qt::Key_Down : Qt::Key_Up);
    return QTest::qWaitFor([combo, index] { return combo->isEnabled() && combo->currentIndex() == index; });
}
}

class ExtensionSecretsTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        const auto address = qEnvironmentVariable("MUZAITEN_SECRETS_TEST_BUS");
        QVERIFY2(!address.isEmpty() && address == qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS").section(u',', 0, 0)
                     && !qEnvironmentVariableIsEmpty("MUZAITEN_STATE_ROOT")
                     && !qEnvironmentVariableIsEmpty("MUZAITEN_SECRETS_FIXTURE"),
                 "Run this test via run_extension_secrets.py");
    }

    // Caller claim: only an approved registered slot in the live local binding
    // works, and same-slot operations observe helper request order.
    void writeDurable()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.add(second));
        QVERIFY(f.start());
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"unchecked"_s);
        QVERIFY(f.grant(first, false));
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s), u"capability_denied"_s);

        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"get"_s, {}, first, u"unknown"_s), u"invalid_secret_request"_s);
        QCOMPARE(f.call(u"put"_s, u"oversize"_s), u"invalid_secret_request"_s);
        QCOMPARE(f.run({{u"op"_s, u"get"_s}, {u"extra"_s, QJsonObject{{u"collection"_s, u"foreign"_s}}}}),
                 u"invalid_secret_request"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.run({{u"op"_s, u"batch"_s}}), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, {}, first, u"other"_s), u"secret_missing"_s);

        const auto original = f.connection().ref;
        QCOMPARE(f.run({{u"op"_s, u"reopen"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().ref.generation > original.generation);
        QCOMPARE(f.connection().ref.id, original.id);
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, original.toJson()}}), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);

        QVERIFY(f.grant(second));
        QVERIFY(f.connectHelper(second));
        QTRY_VERIFY(f.connection(second).connected);
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, f.connection().ref.toJson()}}, second), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s, second), u"ok"_s);
        const auto secondOld = f.connection(second).ref;
        QCOMPARE(f.run({{u"op"_s, u"replace"_s}}, second), u"opening"_s);
        QTRY_VERIFY(f.connection(second).ref.id != secondOld.id && f.connection(second).connected);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);
        const auto retired = f.connection(second).ref;
        QVERIFY(f.command(u"remove-connection"_s, second, retired.toJson()));
        QTRY_VERIFY(f.connection(second).ref.id.isEmpty());
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, retired.toJson()}}, second), u"stale_connection"_s);
        QVERIFY(f.connectHelper(second));
        QTRY_VERIFY(f.connection(second).connected);
        QVERIFY(f.connection(second).ref.id != retired.id);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);

        QCOMPARE(f.call(u"put"_s, u"first"_s, second), u"ok"_s);
        const auto previousApproval = f.connection(second).ref;
        QVERIFY(f.add(second, u"2"_s));
        QVERIFY(f.grant(second));
        QVERIFY(f.connectHelper(second));
        QTRY_VERIFY(f.connection(second).connected);
        QVERIFY(f.connection(second).ref.id != previousApproval.id);
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, previousApproval.toJson()}}, second), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);

        QVERIFY(lockDefaultCollection());
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"secret_locked"_s);
        QCOMPARE(f.call(u"delete"_s), u"secret_locked"_s);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 1));
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"session-memory"_s);
        QVERIFY(!f.storage().value(u"persistent"_s).toBool());
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QVERIFY(f.host()->setEnabled(first, false));
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(f.runtime.shutdown());
    }

    // Separate app and daemon processes use the same private operational store.
    void reopenDurable()
    {
        Fixture f;
        QVERIFY(f.start());
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"session-memory"_s);
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 0));
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"delete"_s), u"ok"_s);
        QCOMPARE(f.call(u"delete"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
    }

    // The clone carries identical connection IDs, approvals, manifest bytes and
    // executable paths. Only the private profile location differs.
    void clonedProfile()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 0));
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"delete"_s), u"secret_missing"_s);
    }

    // A bus fixture holds specific calls so the test can cancel or replace
    // the binding before I/O completes. The helper and storage client are real.
    void keyringFaults()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        Track track;
        track.path = f.root.filePath(u"synthetic-track.flac"_s);
        track.title = u"Queued before storage failed"_s;
        f.runtime.client().player()->appendTracks({track});
        QTRY_COMPARE(f.runtime.client().player()->queue().size(), 1);
        f.retainWork();
        QCOMPARE(f.run({{u"op"_s, u"upstream"_s}}), u"reported"_s);

        QCOMPARE(f.call(u"put"_s, u"first"_s), u"storage_unavailable"_s);
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"unavailable"_s);
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"keyring"_s);
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);

        FaultService fixture(u"synthetic-keyring"_s);
        QVERIFY(fixture.start());
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"secret_denied"_s);
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"denied"_s);
        fixture.mode = FaultService::Locked;
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"locked"_s);
        fixture.mode = FaultService::LockedDefault;
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QCOMPARE(fixture.continuationCalls, 2);

        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        auto *label = manager.findChild<QLabel *>(u"extensionSecretStatus"_s);
        QVERIFY(label);
        QTRY_VERIFY(label->text().startsWith(u"The OS keyring is locked."_s));
        QCOMPARE(f.runtime.client().player()->queue().size(), 1);
        QCOMPARE(f.status().outboxBacklog, 1);
        QTRY_VERIFY(f.connection().work.pending == 5 && f.connection().work.unknown == 2);
        QVERIFY(std::ranges::any_of(f.status().readiness, [](const auto &status) {
            return status.reason == u"upstream_unavailable"_s;
        }));

        fixture.mode = FaultService::DeletePrompt;
        QCOMPARE(f.call(u"delete"_s), u"secret_denied"_s);
        QCOMPARE(fixture.deletes, 1);
        QTRY_COMPARE(fixture.dismissed, 1);
        QCOMPARE(fixture.continuationCalls, 2);

        fixture.mode = FaultService::HoldSearch;
        const auto cancelled = f.invoke({{u"op"_s, u"arm-cancel"_s}});
        QTRY_COMPARE(fixture.held.member(), u"SearchItems"_s);
        QCOMPARE(f.run({{u"op"_s, u"cancel"_s}}), u"cancelling"_s);
        QTRY_COMPARE(*cancelled, u"canceled"_s);
        fixture.mode = FaultService::Denied;
        QVERIFY(fixture.release(FaultService::matches(false, false)));
        QCOMPARE(f.call(u"get"_s), u"secret_denied"_s);
        QCOMPARE(fixture.continuationCalls, 2);

        fixture.mode = FaultService::HoldDelete;
        const auto deletion = f.invoke({{u"op"_s, u"delete"_s}});
        QTRY_COMPARE(fixture.held.member(), u"Delete"_s);
        const auto searches = fixture.searches;
        const auto old = f.connection().ref;
        QCOMPARE(f.run({{u"op"_s, u"replace"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().ref.id != old.id && f.connection().connected);
        const auto current = f.invoke({{u"op"_s, u"get"_s}});
        QVERIFY(f.runtime.drain());
        QCOMPARE(fixture.searches, searches);
        fixture.mode = FaultService::Denied;
        QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/"_s))}));
        QTRY_COMPARE(*deletion, u"host-error"_s);
        QTRY_COMPARE(*current, u"secret_denied"_s);
        QCOMPARE(fixture.searches, searches + 1);
        QCOMPARE(fixture.deletes, 2);
        QCOMPARE(fixture.continuationCalls, 2);

        // A lost acknowledgement blocks its own slot. Other slots can still
        // reach the same service and receive its actual result.
        fixture.mode = FaultService::HoldDelete;
        const auto timed = f.invoke({{u"op"_s, u"delete"_s}, {u"deadline"_s, 700}});
        QTRY_COMPARE(fixture.held.member(), u"Delete"_s);
        QTRY_COMPARE(*timed, u"timeout"_s);
        const auto searchesAfterTimeout = fixture.searches;
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);
        QCOMPARE(fixture.searches, searchesAfterTimeout);
        fixture.mode = FaultService::Denied;
        QCOMPARE(f.call(u"get"_s, {}, first, u"other"_s), u"secret_denied"_s);
        QCOMPARE(fixture.searches, searchesAfterTimeout + 1);
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);
        QCOMPARE(fixture.searches, searchesAfterTimeout + 1);
        fixture.stop();
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);

        FaultService recovery(u"synthetic-keyring-recovery"_s);
        QVERIFY(recovery.start());
        recovery.mode = FaultService::Locked;
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        recovery.mode = FaultService::HoldSearch;
        const auto beforeSelection = f.invoke({{u"op"_s, u"get"_s}});
        QTRY_COMPARE(recovery.held.member(), u"SearchItems"_s);
        QVERIFY(choose(manager, 1));
        QTRY_COMPARE(*beforeSelection, u"canceled"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.runtime.client().player()->queue().size(), 1);
        QCOMPARE(f.status().outboxBacklog, 1);
        QVERIFY(f.runtime.shutdown());
    }
    // The prior process shut down after the storage and upstream failures.
    // Retired-account work and unacknowledged playback reports remain durable.
    void retainedAfterFaults()
    {
        Fixture f;
        QVERIFY(f.start());
        // Recovery also writes the interrupted ending for the retained start.
        QCOMPARE(f.status().outboxBacklog, 2);
        QVERIFY(std::ranges::any_of(f.status().connections, [](const auto &connection) {
            return connection.retired && connection.work.pending == 5 && connection.work.unknown == 2;
        }));
    }
};

QTEST_MAIN(ExtensionSecretsTest)
#include "test_extension_secrets.moc"
