#include "RuntimeFixture.h"
#include "extensions/ExtensionHost.h"
#include "ui/ExtensionsDialog.h"

#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QTableWidget>
#include <QTemporaryDir>
#include <atomic>

using namespace Qt::StringLiterals;

namespace {
bool protectedValue(const QString &text)
{
    return text.contains(u"synthetic-masked-sentinel"_s) || text.contains(u"synthetic-code-sentinel"_s)
        || text.contains(u"synthetic-url-sentinel"_s) || text.contains(u"/synthetic-callback?"_s);
}

std::atomic_bool leaked = false;
QtMessageHandler originalHandler;
void captureMessages(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    if (protectedValue(message)) leaked = true;
    else if (originalHandler) originalHandler(type, context, message);
}

class SignInFixture {
public:
    // The test suite runs with a private bus. The runtime selects a separate
    // store for each case, including helpers, approvals and diagnostic files.
    QTemporaryDir root;
    RuntimeFixture runtime;
    QString opener() const { return root.filePath(u"bin/xdg-open"_s); }
    QStringList launches() const
    {
        QFile file(root.filePath(u"browser-checks"_s));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split(u'\n', Qt::SkipEmptyParts) : QStringList{};
    }
    QString statusRoot() const { return root.filePath(u"state/extensions"_s); }
    QStringList checks(const QString &id = u"fixture.auth"_s) const
    {
        QFile file(QDir(statusRoot()).filePath(id + u"/auth-checks"_s));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split(u'\n', Qt::SkipEmptyParts) : QStringList{};
    }
    bool add(const QString &id, const QString &mode)
    {
        const auto bin = root.filePath(id + u".py"_s);
        if ((!QFile::exists(bin) && !QFile::copy(qEnvironmentVariable("MUZAITEN_AUTH_FIXTURE"), bin))
            || !QFile::setPermissions(bin, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        QDir manifests(root.filePath(u"data/extensions"_s));
        if (!QDir().mkpath(manifests.path())) return false;
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Synthetic "_s + id}, {u"version"_s, u"1"_s},
            {u"executable"_s, bin}, {u"args"_s, QJsonArray{u"--id"_s, id, u"--case"_s, mode}},
            {u"protocol_versions"_s, QJsonArray{1}}, {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"auth.interaction"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{{u"id"_s, u"change"_s}, {u"label"_s, u"Change"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}}}}};
        QFile file(manifests.filePath(id + u".extension.json"_s));
        const auto bytes = QJsonDocument(manifest).toJson();
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }
    ExtensionHost *host() { return runtime.core().extensionHost(); }
    bool start()
    {
        const auto bin = root.filePath(u"bin"_s);
        if (!QDir().mkpath(bin)) return false;
        QFile desktopOpener(opener());
        if (!desktopOpener.open(QIODevice::WriteOnly)
            || !desktopOpener.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        desktopOpener.write(R"OPEN(#!/bin/sh
case "$#" in 1) ;; *) exit 9 ;; esac
case "$1" in
  'https://sign-in.example.invalid/start?opaque=synthetic-url-sentinel')
    printf '%s\n' synthetic-destination >> "$MUZAITEN_STATE_ROOT/browser-checks"
    ;;
  *) printf '%s\n' unexpected-destination >> "$MUZAITEN_STATE_ROOT/browser-checks"; exit 9 ;;
esac
printf '%s\n' synthetic-url-sentinel >&2
)OPEN");
        desktopOpener.close();
        qputenv("PATH", bin.toUtf8());
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        return runtime.start() && QTest::qWaitFor([this] {
            return host()->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        });
    }
    bool approveConnect(const QString &id, bool grant)
    {
        return host()->setEnabled(id, true, false, grant ? QStringList{u"auth.interaction"_s} : QStringList{})
            && host()->handleIpc(u"extensions-connect"_s, {{u"id"_s, id}}).value(u"ok"_s).toBool();
    }
    ExtensionStatus status(const QString &id = u"fixture.auth"_s)
    {
        const auto statuses = host()->extensions();
        for (const auto &status : statuses) if (status.id == id) return status;
        return {};
    }
    bool cleanDiagnostics()
    {
        const auto status = host()->handleIpc(u"extensions-status"_s, {});
        if (protectedValue(QString::fromUtf8(QJsonDocument(status).toJson()))) return false;
        for (const auto &extension : host()->extensions()) {
            QFile diagnostic(root.filePath(u"cache/extensions/"_s + extension.id + u"/host.log"_s));
            if (diagnostic.open(QIODevice::ReadOnly) && protectedValue(QString::fromUtf8(diagnostic.readAll()))) return false;
        }
        return !leaked;
    }
};

QPushButton *signIn(ExtensionsDialog &dialog) { return dialog.findChild<QPushButton *>(u"extensionSignIn"_s); }
QDialog *sheet(ExtensionsDialog &dialog)
{
    for (auto *prompt : dialog.findChildren<QDialog *>(u"extensionSignInPrompt"_s)) if (prompt->isVisible()) return prompt;
    return nullptr;
}
QPushButton *accept(ExtensionsDialog &dialog)
{
    auto *prompt = sheet(dialog);
    return prompt ? prompt->findChild<QPushButton *>(u"extensionSignInAccept"_s) : nullptr;
}
bool waitingForCallback(ExtensionsDialog &dialog)
{
    auto *prompt = sheet(dialog);
    return prompt && std::ranges::any_of(prompt->findChildren<QLabel *>(), [](const auto *label) {
        return label->text() == u"Waiting for the browser callback."_s;
    });
}
}

class ExtensionSignInTest final : public QObject {
    Q_OBJECT
    QByteArray savedPath, savedRoot;

private slots:
    void init()
    {
        savedPath = qgetenv("PATH");
        savedRoot = qgetenv("MUZAITEN_STATE_ROOT");
        leaked = false;
        originalHandler = qInstallMessageHandler(captureMessages);
    }

    void cleanup()
    {
        qputenv("PATH", savedPath);
        qputenv("MUZAITEN_STATE_ROOT", savedRoot);
        qInstallMessageHandler(originalHandler);
        QVERIFY(!leaked);
    }

    void optionalGrantAndUserInitiation()
    {
        SignInFixture fixture;
        const auto id = u"fixture.auth"_s;
        QVERIFY(fixture.add(id, u"confirm"_s));
        QVERIFY(fixture.start());
        QSignalSpy notices(&fixture.runtime.host(), &RuntimeHost::notice);
        Track queued;
        queued.path = fixture.root.filePath(u"synthetic-track.flac"_s);
        queued.title = u"Queued before sign-in"_s;
        fixture.runtime.client().player()->appendTracks({queued});
        QTRY_VERIFY(fixture.runtime.client().player()->queue().size() == 1);
        QVERIFY(fixture.approveConnect(id, false));
        QTRY_VERIFY(fixture.checks().contains(u"capability_denied"_s));
        ExtensionsDialog manager(&fixture.runtime.client());
        manager.show();
        QTRY_VERIFY(manager.findChild<QTableWidget *>()->rowCount() == 1);
        QVERIFY(!signIn(manager)->isEnabled());
        QVERIFY(!fixture.host()->handleIpc(u"extensions-sign-in"_s, {{u"id"_s, id}}).value(u"ok"_s).toBool());
        QVERIFY(!fixture.checks().contains(u"begun"_s));
        QVERIFY(fixture.approveConnect(id, true));
        QTRY_VERIFY(fixture.checks().contains(u"interaction_unavailable"_s));
        QTRY_VERIFY(signIn(manager)->isEnabled());
        QVERIFY(!sheet(manager));
        QTest::mouseClick(signIn(manager), Qt::LeftButton);
        QTRY_VERIFY(accept(manager));
        QVERIFY(fixture.checks().contains(u"begun"_s));
        QVERIFY(fixture.checks().contains(u"foreign-flow"_s));
        QVERIFY(fixture.checks().contains(u"foreign-generation"_s));
        QVERIFY(fixture.checks().contains(u"unsafe-url"_s));
        for (const auto *label : sheet(manager)->findChildren<QLabel *>())
            QCOMPARE(label->textFormat(), Qt::PlainText);
        QTest::mouseClick(accept(manager), Qt::LeftButton);
        QTRY_COMPARE(fixture.checks().count(u"confirmed"_s), 1);
        QTRY_VERIFY(!sheet(manager) && signIn(manager)->isEnabled());
        QVERIFY(fixture.status().readiness.front().state == ExtensionReadiness::State::NeedsSignIn);
        QCOMPARE(fixture.runtime.client().player()->queue().size(), 1);
        QCOMPARE(fixture.runtime.client().player()->queue().front().path, queued.path);
        QVERIFY(!fixture.checks().contains(u"unexpected-answer"_s));
        QVERIFY(fixture.launches().isEmpty());
        for (const auto &notice : notices) QVERIFY(!protectedValue(notice.front().toString()));
        QVERIFY(fixture.cleanDiagnostics());
    }

    void typedForms_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::addColumn<QString>("outcome");
        QTest::addRow("choose") << u"choose"_s << u"chosen"_s;
        QTest::addRow("open-url") << u"open-url"_s << u"opened"_s;
        QTest::addRow("device-code") << u"device-code"_s << u"opened"_s;
        QTest::addRow("masked-input") << u"masked-input"_s << u"submitted"_s;
        QTest::addRow("loopback") << u"loopback"_s << u"callback"_s;
        QTest::addRow("loopback-denial") << u"denied"_s << u"denied"_s;
        QTest::addRow("continued-prompt") << u"continued"_s << u"submitted"_s;
    }

    void typedForms()
    {
        QFETCH(QString, mode);
        QFETCH(QString, outcome);
        SignInFixture fixture;
        const auto id = u"fixture.auth"_s;
        QVERIFY(fixture.add(id, mode));
        QVERIFY(fixture.start());
        QVERIFY(fixture.approveConnect(id, true));
        ExtensionsDialog manager(&fixture.runtime.client());
        manager.show();
        QTRY_VERIFY(signIn(manager)->isEnabled());
        QTest::mouseClick(signIn(manager), Qt::LeftButton);
        QTRY_VERIFY(accept(manager));
        if (mode == u"choose"_s) {
            auto *choices = sheet(manager)->findChild<QComboBox *>();
            QVERIFY(choices);
            QCOMPARE(choices->itemText(0), u"<b>One</b>"_s);
            choices->setCurrentIndex(1);
        }
        if (mode == u"loopback"_s || mode == u"denied"_s) {
            QTRY_VERIFY(accept(manager) && accept(manager)->text() == u"Open browser"_s);
            QVERIFY(fixture.checks().contains(u"pre-consent-callback-rejected"_s));
            QVERIFY(fixture.checks().contains(u"foreign-ticket"_s));
        }
        if (mode == u"continued"_s) {
            QTest::mouseClick(accept(manager), Qt::LeftButton);
            QTRY_VERIFY(sheet(manager) && sheet(manager)->findChild<QLineEdit *>());
        }
        if (mode == u"masked-input"_s || mode == u"continued"_s) {
            auto *field = sheet(manager)->findChild<QLineEdit *>();
            QVERIFY(field);
            QCOMPARE(field->echoMode(), QLineEdit::Password);
            if (mode == u"masked-input"_s) {
                field->insert(QString(1025, u'x'));
                QVERIFY(!accept(manager)->isEnabled());
                field->setText(QString(513, u'é'));
                QVERIFY(!accept(manager)->isEnabled());
                auto value = u"synthetic-masked-sentinel👩\u200d💻"_s;
                value += QString(1024 - value.toUtf8().size(), u'x');
                field->setText(value);
                QVERIFY(accept(manager)->isEnabled());
            } else {
                QTest::keyClicks(field, u"synthetic-masked-sentinel"_s);
            }
        }
        if (mode == u"device-code"_s) {
            const auto labels = sheet(manager)->findChildren<QLabel *>();
            QVERIFY(std::ranges::any_of(labels, [](const auto *label) { return label->text() == u"synthetic-code-sentinel"_s; }));
        }
        QVERIFY(fixture.cleanDiagnostics());
        QVERIFY(fixture.launches().isEmpty());
        QTest::mouseClick(accept(manager), Qt::LeftButton);
        QTRY_COMPARE(fixture.checks().count(outcome), 1);
        QTRY_VERIFY(!sheet(manager) && signIn(manager)->isEnabled());
        if (mode == u"loopback"_s || mode == u"denied"_s) {
            QTRY_VERIFY(fixture.checks().contains(u"replay-closed"_s));
            QCOMPARE(fixture.checks().count(u"wrong-callback-rejected"_s), 3);
            QVERIFY(fixture.checks().contains(u"callback-http-ok"_s));
        }
        if (mode == u"device-code"_s || mode == u"open-url"_s || mode == u"loopback"_s || mode == u"denied"_s)
            QTRY_COMPARE(fixture.launches(), QStringList{u"synthetic-destination"_s});
        else QVERIFY(fixture.launches().isEmpty());
        QVERIFY(!fixture.checks().contains(u"unexpected-answer"_s));
        QVERIFY(fixture.cleanDiagnostics());
    }

    void separateHelpers()
    {
        SignInFixture fixture;
        const auto first = u"fixture.auth"_s, second = u"fixture.other"_s;
        QVERIFY(fixture.add(first, u"confirm"_s) && fixture.add(second, u"confirm"_s));
        QVERIFY(fixture.start());
        QVERIFY(fixture.approveConnect(first, true) && fixture.approveConnect(second, true));
        ExtensionsDialog left(&fixture.runtime.client()), right(&fixture.runtime.client());
        left.show();
        right.show();
        QTRY_VERIFY(signIn(left)->isEnabled() && signIn(right)->isEnabled() && fixture.status(second).signInAvailable);
        right.findChild<QTableWidget *>()->selectRow(1);
        QTest::mouseClick(signIn(left), Qt::LeftButton);
        QTest::mouseClick(signIn(right), Qt::LeftButton);
        QTRY_VERIFY(accept(left) && accept(right));
        sheet(left)->reject();
        QTest::mouseClick(accept(right), Qt::LeftButton);
        QTRY_COMPARE(fixture.checks(first).count(u"cancelled"_s), 1);
        QTRY_COMPARE(fixture.checks(second).count(u"confirmed"_s), 1);
        QVERIFY(!fixture.checks(first).contains(u"confirmed"_s));
        QVERIFY(!fixture.checks(second).contains(u"cancelled"_s));
    }

    void terminalPaths_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::addRow("cancel") << u"cancel"_s;
        QTest::addRow("expired-callback") << u"timeout"_s;
        QTest::addRow("reopen") << u"reopen"_s;
        QTest::addRow("replace") << u"replace"_s;
        QTest::addRow("remove") << u"remove"_s;
        QTest::addRow("disable") << u"disable"_s;
        QTest::addRow("reapproval") << u"reapproval"_s;
        QTest::addRow("exit") << u"exit"_s;
        QTest::addRow("shutdown") << u"shutdown"_s;
        QTest::addRow("forged-reply") << u"forged-reply"_s;
        QTest::addRow("no-desktop-opener") << u"open-url"_s;
        QTest::addRow("helper-failure") << u"failed"_s;
    }

    void terminalPaths()
    {
        QFETCH(QString, mode);
        SignInFixture fixture;
        const auto id = u"fixture.auth"_s;
        QVERIFY(fixture.add(id, mode));
        QVERIFY(fixture.start());
        QVERIFY(fixture.approveConnect(id, true));
        ExtensionsDialog manager(&fixture.runtime.client());
        manager.show();
        QTRY_VERIFY(signIn(manager)->isEnabled());
        const auto original = fixture.status().connections.first().ref;
        if (mode == u"open-url"_s) QVERIFY(QFile::remove(fixture.opener()));
        QTest::mouseClick(signIn(manager), Qt::LeftButton);
        if (mode == u"failed"_s || mode == u"forged-reply"_s) {
            QTRY_VERIFY(fixture.checks().contains(u"begun"_s)
                && signIn(manager)->text() == u"Sign in…"_s);
            QVERIFY(!sheet(manager));
        } else {
            QTRY_VERIFY(accept(manager));
            if (mode == u"cancel"_s) sheet(manager)->reject();
            if (mode == u"open-url"_s) QTest::mouseClick(accept(manager), Qt::LeftButton);
            if (mode == u"timeout"_s) {
                QTRY_VERIFY(accept(manager) && accept(manager)->text() == u"Open browser"_s);
                QTest::mouseClick(accept(manager), Qt::LeftButton);
                QTRY_VERIFY(fixture.checks().contains(u"callback-in-flight"_s));
            }
            if (mode == u"reopen"_s || mode == u"replace"_s || mode == u"remove"_s) {
                QTest::mouseClick(accept(manager), Qt::LeftButton);
                QTRY_VERIFY(waitingForCallback(manager));
            }
            if (mode == u"reopen"_s || mode == u"replace"_s || mode == u"exit"_s)
                QVERIFY(fixture.host()->handleIpc(u"extensions-invoke"_s, {{u"id"_s, id}, {u"action"_s, u"change"_s}}).value(u"ok"_s).toBool());
            if (mode == u"remove"_s) {
                auto args = original.toJson();
                args.insert(u"id"_s, id);
                QVERIFY(fixture.host()->handleIpc(u"extensions-remove-connection"_s, args).value(u"ok"_s).toBool());
            }
            if (mode == u"disable"_s) QVERIFY(fixture.host()->setEnabled(id, false));
            if (mode == u"reapproval"_s) {
                QVERIFY(fixture.add(id, u"choose"_s));
                QVERIFY(!fixture.host()->setEnabled(id, true));
                QVERIFY(sheet(manager));
                std::optional<bool> approved;
                fixture.host()->approveUpdate(id, {}, [&](bool ok, QString) { approved = ok; });
                QTRY_VERIFY(approved.has_value());
                QVERIFY(*approved);
            }
            if (mode == u"shutdown"_s) QVERIFY(fixture.runtime.shutdown());
            QTRY_VERIFY(!sheet(manager));
        }
        if (mode == u"open-url"_s) QTRY_COMPARE(fixture.checks().count(u"interaction_unavailable"_s), 2);
        if (mode == u"cancel"_s) QTRY_COMPARE(fixture.checks().count(u"cancelled"_s), 1);
        if (mode == u"timeout"_s || mode == u"reopen"_s || mode == u"replace"_s || mode == u"remove"_s) {
            QTRY_VERIFY(fixture.checks().contains(u"stale-listener-closed"_s));
            QCOMPARE(fixture.checks().count(u"callback"_s), 0);
        }
        if (mode == u"timeout"_s) {
            QCOMPARE(fixture.checks().count(u"timed_out"_s), 1);
            QVERIFY(fixture.checks().contains(u"partial-callback-closed"_s));
        }
        if (mode == u"reopen"_s || mode == u"replace"_s) {
            QTRY_VERIFY(fixture.checks().contains(u"old-scope"_s));
            const auto status = fixture.status();
            const auto current = std::ranges::find_if(status.connections, [](const auto &row) { return row.connected; });
            QVERIFY(current != status.connections.end());
            if (mode == u"reopen"_s) {
                QCOMPARE(current->ref.id, original.id);
                QCOMPARE(current->ref.generation, original.generation + 1);
            } else {
                QVERIFY(current->ref.id != original.id);
            }
        }
        if (mode == u"timeout"_s) QTRY_COMPARE(fixture.launches(), QStringList{u"synthetic-destination"_s});
        else QVERIFY(fixture.launches().isEmpty());
        QVERIFY(!fixture.checks().contains(u"unexpected-answer"_s));
        if (mode != u"shutdown"_s) QVERIFY(fixture.cleanDiagnostics());
    }
};

QTEST_MAIN(ExtensionSignInTest)
#include "test_extension_sign_in.moc"
