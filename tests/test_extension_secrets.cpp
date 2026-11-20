#include "RuntimeFixture.h"
#include "core/MediaRef.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionSecretVault.h"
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
#include <QDialogButtonBox>
#include <QInputDialog>
#include <QLineEdit>
#include <QPushButton>
#include <QSemaphore>
#include <QThreadPool>
#include <QtConcurrentRun>
#include <QScopeGuard>
#include <QTimer>
#include <sys/resource.h>
#include <unistd.h>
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
    QTest::keyClick(combo, index == 2 ? Qt::Key_End : index == 0 ? Qt::Key_Home
        : combo->currentIndex() == 0 ? Qt::Key_Down : Qt::Key_Up);
    return QTest::qWaitFor([combo, index] { return combo->isEnabled() && combo->currentIndex() == index; });
}

const auto passphrase = u"synthetic-vault-passphrase é e\u0301 🛰   "_s;

bool vaultAction(ExtensionsDialog &manager, bool create, const QString &text, const QString &confirmation = {},
                 bool accepts = true)
{
    auto *button = manager.findChild<QPushButton *>(create ? u"extensionVaultCreate"_s : u"extensionVaultUnlock"_s);
    if (!button || !QTest::qWaitFor([button] { return button->isEnabled(); })) return false;
    bool exercised = false;
    QTimer::singleShot(0, &manager, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        const auto cancel = qScopeGuard([dialog] { if (dialog->isVisible()) dialog->reject(); });
        auto *input = dialog->findChild<QLineEdit *>(u"extensionVaultPassphrase"_s);
        auto *confirm = dialog->findChild<QLineEdit *>(u"extensionVaultConfirm"_s);
        auto *apply = dialog->findChild<QPushButton *>(u"extensionVaultApply"_s);
        if (dialog->objectName() != u"extensionVaultPrompt"_s || !input || !apply || (create && !confirm)
            || input->echoMode() != QLineEdit::Password) return;
        input->setText(text);
        if (confirm) confirm->setText(confirmation);
        QTest::mouseClick(apply, Qt::LeftButton);
        exercised = dialog->isVisible() != accepts;
    });
    QTest::mouseClick(button, Qt::LeftButton);
    return exercised;
}

bool lockVault(ExtensionsDialog &manager)
{
    auto *button = manager.findChild<QPushButton *>(u"extensionVaultLock"_s);
    if (!button || !QTest::qWaitFor([button] { return button->isEnabled(); })) return false;
    QTest::mouseClick(button, Qt::LeftButton);
    return QTest::qWaitFor([button] { return !button->isEnabled(); });
}

QString copyNative(ExtensionsDialog &manager, int destination, bool accept = true)
{
    auto *button = manager.findChild<QPushButton *>(u"extensionCopyCredentials"_s);
    auto *status = manager.findChild<QLabel *>(u"extensionCopyStatus"_s);
    if (!button || !status || !QTest::qWaitFor([button] { return button->isEnabled(); })) return {};
    QTimer::singleShot(0, &manager, [destination, accept] {
        auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto *choices = dialog->findChild<QComboBox *>();
        if (!choices || destination >= choices->count() || !accept) { dialog->reject(); return; }
        choices->setCurrentIndex(destination);
        dialog->accept();
    });
    QTest::mouseClick(button, Qt::LeftButton);
    if (!accept) return u"cancelled"_s;
    if (!QTest::qWaitFor([status] { return status->text().startsWith(u"Copy results for "_s); }, 35000))
        return {};
    return status->text();
}

QString vaultFile(const Fixture &f)
{
    return f.root.filePath(u"state/extension-credentials/vault"_s);
}

using SecretResult = ExtensionSecrets::Result;
using SecretOperation = ExtensionSecrets::Operation;

const QByteArray probeScope(32, 'p');
const QByteArray probeFirst(64, '1'), probeSecond(64, '2'), probeInterrupted(64, '3');

auto openProbe(const QString &root, bool create = false)
{
    const auto input = ExtensionSecrets::passphrase(passphrase);
    return ExtensionSecretVault::open(root, probeScope, create, input->bytes, [] { return true; });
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

    // The default outage never creates a vault. Native confirmation and unlock
    // preserve exact Unicode and v1 preserves the full credential byte range.
    void vaultWrite()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"storage_unavailable"_s);
        QVERIFY(!QFile::exists(vaultFile(f)));
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 2));
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QVERIFY(vaultAction(manager, true, passphrase, passphrase + u" ", false));
        QVERIFY(vaultAction(manager, true, QString(600, u'é'), QString(600, u'é'), false));
        QVERIFY(!QFile::exists(vaultFile(f)));

        QElapsedTimer timer;
        QTimer heartbeat;
        int ticks = 0;
        connect(&heartbeat, &QTimer::timeout, &manager, [&] { ++ticks; });
        heartbeat.start(2);
        timer.start();
        QVERIFY(vaultAction(manager, true, passphrase, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        const auto elapsed = timer.elapsed();
        QVERIFY(ticks > 0);
        struct rusage usage{};
        QVERIFY(getrusage(RUSAGE_SELF, &usage) == 0);
        qInfo("Native vault create: %lld ms, %d UI timer ticks, process peak %ld KiB",
              static_cast<long long>(elapsed), ticks, usage.ru_maxrss);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"put"_s, u"second"_s, first, u"other"_s), u"ok"_s);
        QCOMPARE(f.storage().keys(), (QStringList{u"backend"_s, u"persistent"_s, u"state"_s}));
        const auto status = QJsonDocument(f.host()->handleIpc(u"extensions-status"_s, {})).toJson();
        QVERIFY(!status.contains("synthetic-credential-fixture"));
        QVERIFY(!status.contains("synthetic-vault-passphrase"));
        QVERIFY(!status.contains("extension-credentials"));

        // Hold the worker until the real v1 request has been admitted, then
        // lock through the manager before any stale value can be delivered.
        auto *pool = QThreadPool::globalInstance();
        const int oldLimit = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        QSemaphore workerStarted, releaseWorker;
        auto blocker = QtConcurrent::run([&] { workerStarted.release(); releaseWorker.acquire(); });
        const auto release = qScopeGuard([&] {
            releaseWorker.release();
            blocker.waitForFinished();
            pool->setMaxThreadCount(oldLimit);
        });
        QVERIFY(workerStarted.tryAcquire(1, 2000));
        const auto pending = f.invoke({{u"op"_s, u"arm-get"_s}});
        QTRY_VERIFY(std::ranges::any_of(f.status().readiness, [](const auto &status) {
            return status.reason == u"upstream_unavailable"_s;
        }));
        QVERIFY(lockVault(manager));
        releaseWorker.release();
        QTRY_COMPARE(*pending, u"canceled"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
    }

    void vaultReopen()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"passphrase"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        const auto fileBytes = [&f] {
            QFile file(vaultFile(f));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const auto original = fileBytes();
        QVERIFY(!original.isEmpty());
        QVERIFY(vaultAction(manager, false, passphrase.normalized(QString::NormalizationForm_C)));
        QTRY_COMPARE(f.storage().value(u"state"_s).toString(), u"authentication-failed"_s);
        QVERIFY(fileBytes() == original);
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QElapsedTimer timer;
        timer.start();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        qInfo("Native vault unlock: %lld ms", static_cast<long long>(timer.elapsed()));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"second"_s, first, u"other"_s), u"ok"_s);
        const auto dir = QFileInfo(vaultFile(f)).absoluteFilePath();
        const auto parent = QFileInfo(dir).absolutePath();
        QVERIFY(QFile::setPermissions(parent, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restore = qScopeGuard([&] {
            QFile::setPermissions(parent, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        QCOMPARE(f.call(u"delete"_s), u"storage_read_only"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(QFile::setPermissions(parent, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(f.call(u"delete"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
    }

    void vaultAfterDelete()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"get"_s, u"second"_s, first, u"other"_s), u"ok"_s);
    }

    void vaultRefuses()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_COMPARE(f.storage().value(u"state"_s).toString(), qEnvironmentVariable("MUZAITEN_VAULT_EXPECTED_STATE"));
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
    }

    void sessionToVault()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 1));
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(copyNative(manager, 1, false), u"cancelled"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(copyNative(manager, 1).contains(u"Storage is locked"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(vaultAction(manager, true, passphrase, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        const auto copied = copyNative(manager, 1);
        QVERIFY(copied.contains(u"credential (Destination verified)"_s));
        QVERIFY(copied.contains(u"other (No source value)"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(choose(manager, 2));
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        const auto before = f.connection().ref;
        QCOMPARE(f.run({{u"op"_s, u"reopen"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().connected && f.connection().ref.generation > before.generation);
        QCOMPARE(f.run({{u"op"_s, u"get"_s}, {u"context"_s, before.toJson()}}), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.run({{u"op"_s, u"replace"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().connected && f.connection().ref.id != before.id);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);

        // A previous transfer still identifies its own connection after an account change.
        const auto *report = manager.findChild<QLabel *>(u"extensionCopyStatus"_s);
        QVERIFY(report);
        const auto receipt = report->text();
        QVERIFY(receipt.contains(before.id));
        QVERIFY(!receipt.contains(f.connection().ref.id));
        QVERIFY(receipt.contains(first));
        QVERIFY(receipt.contains(u"From Memory for this session to Passphrase vault"_s));
    }

    void migrateKeyring()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, true, passphrase, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        QVERIFY(copyNative(manager, 0).contains(u"credential (Destination verified)"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(choose(manager, 2));
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        // One slot conflicts and the other reaches a real CreateItem before
        // the fixture refuses its verification GetSecret.
        QCOMPARE(f.call(u"put"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s, first, u"other"_s), u"ok"_s);
        QVERIFY(qputenv("MUZAITEN_TEST_VOLATILE_KEYRING", "1"));
        const auto volatileCopy = copyNative(manager, 1);
        qunsetenv("MUZAITEN_TEST_VOLATILE_KEYRING");
        QVERIFY(volatileCopy.contains(u"other (The destination keyring is for this session only)"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s, first, u"other"_s), u"ok"_s);
        QVERIFY(qputenv("MUZAITEN_TEST_FAIL_KEYRING_REREAD", "1"));
        const auto refused = copyNative(manager, 1);
        qunsetenv("MUZAITEN_TEST_FAIL_KEYRING_REREAD");
        QVERIFY(refused.contains(u"credential (Values conflict"_s));
        QVERIFY(refused.contains(u"other (Access denied)"_s));
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s, first, u"other"_s), u"ok"_s);
    }

    void retryKeyringMigration()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        const auto retried = copyNative(manager, 1);
        QVERIFY(retried.contains(u"credential (Values conflict"_s));
        QVERIFY(retried.contains(u"other (Destination verified). Vault copy removed"_s));
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, {}, first, u"other"_s), u"secret_missing"_s);
        QVERIFY(choose(manager, 0));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s, first, u"other"_s), u"ok"_s);
    }

    void createProbe()
    {
        const auto opened = openProbe(qEnvironmentVariable("MUZAITEN_STATE_ROOT"), true);
        QCOMPARE(opened.result, SecretResult::Ok);
    }

    void competeFirst() { compete(probeFirst, u"first"_s); }
    void competeSecond() { compete(probeSecond, u"second"_s); }

    void killBeforePublish()
    {
        const auto root = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        const auto opened = openProbe(root);
        QCOMPARE(opened.result, SecretResult::Ok);
        QByteArray output;
        int checks = 0;
        ExtensionSecretVault::access(root, probeScope, opened.key, probeInterrupted, SecretOperation::Put,
            "synthetic-credential-fixture-interrupted", output, [&checks] {
                if (++checks == 2) _exit(42);
                return true;
            });
        QFAIL("the fault hook did not interrupt publication");
    }

    void checkCompetingWrites()
    {
        const auto root = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        const auto opened = openProbe(root);
        QCOMPARE(opened.result, SecretResult::Ok);
        QByteArray output;
        QCOMPARE(ExtensionSecretVault::access(root, probeScope, opened.key, probeFirst, SecretOperation::DeleteIfEqual,
            "synthetic-credential-fixture-stale-source", output, [] { return true; }), SecretResult::Conflict);
        for (const auto &key : {probeFirst, probeSecond}) {
            QCOMPARE(ExtensionSecretVault::access(root, probeScope, opened.key, key, SecretOperation::Get, {},
                output, [] { return true; }), SecretResult::Ok);
            QVERIFY(output == QByteArrayView("synthetic-credential-fixture-competing"));
            ExtensionSecrets::wipe(output);
        }
        QCOMPARE(ExtensionSecretVault::access(root, probeScope, opened.key, probeInterrupted,
            SecretOperation::Get, {}, output, [] { return true; }), SecretResult::Missing);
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

private:
    void compete(QByteArrayView slot, const QString &name)
    {
        const QDir root(qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        ExtensionSecretVault::Opened opened{SecretResult::Busy, {}};
        QVERIFY(QTest::qWaitFor([&] {
            opened = openProbe(root.path());
            return opened.result != SecretResult::Busy;
        }));
        QCOMPARE(opened.result, SecretResult::Ok);
        QFile ready(root.filePath(name));
        QVERIFY(ready.open(QIODevice::WriteOnly));
        ready.close();
        QVERIFY(QTest::qWaitFor([&] { return root.exists(u"start"_s); }));
        SecretResult result = SecretResult::Busy;
        QByteArray output;
        QVERIFY(QTest::qWaitFor([&] {
            result = ExtensionSecretVault::access(root.path(), probeScope, opened.key, slot, SecretOperation::Put,
                "synthetic-credential-fixture-competing", output, [] { return true; });
            return result != SecretResult::Busy;
        }));
        QCOMPARE(result, SecretResult::Ok);
    }

};

QTEST_MAIN(ExtensionSecretsTest)
#include "test_extension_secrets.moc"
