#include "RuntimeFixture.h"
#include "TestJsonQt.h"
#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionHost.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUuid>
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

bool openSignInUrl(const QString &url)
{
    if (url.isEmpty()) return false;
    const auto program = QStandardPaths::findExecutable(u"xdg-open"_s);
    if (program.isEmpty()) return false;
    QProcess launcher;
    launcher.setProgram(program);
    launcher.setArguments({url});
    launcher.setStandardInputFile(QProcess::nullDevice());
    launcher.setStandardOutputFile(QProcess::nullDevice());
    launcher.setStandardErrorFile(QProcess::nullDevice());
    return launcher.startDetached();
}

// Headless equivalent of a frontend sign-in driver over CoreClient/ExtensionHost.
class SignInDriver final {
public:
    explicit SignInDriver(CoreClient &client, ExtensionHost *host) : m_client(client)
    {
        m_extConn = m_client.extensionsChanged.connectScoped(m_alive.token(), [this] {
            if (!m_owner.isEmpty()) refresh();
        });
        if (host) {
            m_signInConn = host->signInChanged.connectScoped(m_alive.token(), [this](const std::string &id) {
                if (!m_owner.isEmpty() && id == m_extension.toStdString()) refresh();
            });
        }
    }

    bool active() const { return !m_owner.isEmpty(); }
    const ExtensionSignIn::View &view() const { return m_view; }
    bool hasPrompt() const
    {
        return !m_owner.isEmpty() && m_view.state == ExtensionSignIn::State::Pending && m_view.prompt.has_value();
    }
    bool waitingForCallback() const { return hasPrompt() && m_view.prompt->waiting; }

    bool begin(const QString &id, const ExtensionConnectionRef &ref)
    {
        m_extension = id;
        m_owner = QUuid::createUuid().toString(QUuid::Id128);
        m_view = {};
        std::optional<bool> started;
        m_client.queryValue(m_alive.token(), [id = id.toStdString(), ref, owner = m_owner.toStdString()](AppCore &core) {
            return core.extensionHost() && core.extensionHost()->beginSignIn(id, ref, owner);
        }, [this, owner = m_owner, &started](Async::Result<bool> result) {
            started = result.ok() && *result.value;
            if (owner != m_owner) return;
            if (!*started) {
                m_owner.clear();
                m_view.state = ExtensionSignIn::State::Unavailable;
                return;
            }
            refresh();
        });
        return QTest::qWaitFor([&started] { return started.has_value(); }, 5000) && *started;
    }

    void cancel()
    {
        if (m_owner.isEmpty()) return;
        const QString id = m_extension;
        const QString owner = m_owner;
        m_owner.clear();
        m_view = {};
        m_view.state = ExtensionSignIn::State::Cancelled;
        m_client.post([id = id.toStdString(), owner = owner.toStdString()](AppCore &core) {
            if (auto *host = core.extensionHost()) host->cancelSignIn(id, owner);
        });
    }

    void answer(const QString &value = {})
    {
        QVERIFY(hasPrompt());
        const std::string ticket = m_view.prompt->ticket;
        const std::string id = m_extension.toStdString();
        const std::string owner = m_owner.toStdString();
        m_client.post([id, owner, ticket, value = value.toStdString()](AppCore &core) {
            if (auto *host = core.extensionHost()) host->answerSignIn(id, owner, ticket, value);
        });
    }

    void launch()
    {
        QVERIFY(hasPrompt());
        const std::string ticket = m_view.prompt->ticket;
        const std::string id = m_extension.toStdString();
        const std::string owner = m_owner.toStdString();
        m_client.queryValue(m_alive.token(), [id, owner, ticket](AppCore &core) {
            auto *host = core.extensionHost();
            return host ? host->prepareSignInLaunch(id, owner, ticket) : std::shared_ptr<ExtensionSignIn::Launch>{};
        }, [this, id, owner, ticket](Async::Result<std::shared_ptr<ExtensionSignIn::Launch>> result) {
            if (owner != m_owner.toStdString()) return;
            const auto permit = result.ok() ? *result.value : std::shared_ptr<ExtensionSignIn::Launch>{};
            if (!permit) { refresh(); return; }
            const QString url = QString::fromStdString(permit->claim());
            const bool opened = openSignInUrl(url);
            m_client.post([id, owner, ticket, opened](AppCore &core) {
                if (auto *host = core.extensionHost()) host->signInLaunched(id, owner, ticket, opened);
            });
        });
    }

    void refresh()
    {
        if (m_owner.isEmpty()) return;
        if (m_querying) { m_dirty = true; return; }
        m_querying = true;
        m_client.queryValue(m_alive.token(), [id = m_extension.toStdString(), owner = m_owner.toStdString()](AppCore &core) {
            return core.extensionHost() ? core.extensionHost()->signInView(id, owner) : ExtensionSignIn::View{};
        }, [this, owner = m_owner](Async::Result<ExtensionSignIn::View> result) {
            m_querying = false;
            const bool dirty = std::exchange(m_dirty, false);
            if (owner == m_owner) {
                m_view = result.ok() ? *result.value : ExtensionSignIn::View{};
                if (m_view.state != ExtensionSignIn::State::Pending) {
                    m_owner.clear();
                }
            }
            if (dirty) refresh();
        });
    }

private:
    CoreClient &m_client;
    QString m_extension;
    QString m_owner;
    ExtensionSignIn::View m_view;
    bool m_querying = false;
    bool m_dirty = false;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::ScopedConnection m_extConn;
    muzaiten::native::ScopedConnection m_signInConn;
};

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
            return muzaiten::jsonqt::boolField(
                host()->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
        });
    }
    bool approveConnect(const QString &id, bool grant)
    {
        return host()->setEnabled(id.toStdString(), true, false,
                grant ? std::vector<std::string>{"auth.interaction"} : std::vector<std::string>{})
            && muzaiten::jsonqt::boolField(
                host()->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id.toStdString()}}), "ok");
    }
    ExtensionStatus status(const QString &id = u"fixture.auth"_s)
    {
        const auto statuses = host()->extensions();
        const auto target = id.toStdString();
        for (const auto &status : statuses) if (status.id == target) return status;
        return {};
    }
    bool cleanDiagnostics()
    {
        const auto status = host()->handleIpc("extensions-status", muzaiten::native::Json::object());
        if (protectedValue(muzaiten::jsonqt::toJsonQString(status))) return false;
        for (const auto &extension : host()->extensions()) {
            QFile diagnostic(root.filePath(u"cache/extensions/"_s + QString::fromStdString(extension.id) + u"/host.log"_s));
            if (diagnostic.open(QIODevice::ReadOnly) && protectedValue(QString::fromUtf8(diagnostic.readAll()))) return false;
        }
        return !leaked;
    }
};
} // namespace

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
        QStringList notices;
        auto noticeConn = fixture.runtime.host().notice.connectScoped([&](const std::string &msg, int) {
            notices.push_back(QString::fromStdString(msg));
        });
        Track queued;
        queued.path = fixture.root.filePath(u"synthetic-track.flac"_s).toStdString();
        queued.title = "Queued before sign-in";
        fixture.runtime.client().player()->appendTracks({queued});
        QTRY_VERIFY(fixture.runtime.client().player()->queue().size() == 1);
        QVERIFY(fixture.approveConnect(id, false));
        QTRY_VERIFY(fixture.checks().contains(u"capability_denied"_s));
        QVERIFY(!fixture.status(id).signInAvailable);
        QVERIFY(!muzaiten::jsonqt::boolField(
            fixture.host()->handleIpc("extensions-sign-in", muzaiten::native::Json{{"id", id.toStdString()}}), "ok"));
        QVERIFY(!fixture.checks().contains(u"begun"_s));
        QVERIFY(fixture.approveConnect(id, true));
        QTRY_VERIFY(fixture.checks().contains(u"interaction_unavailable"_s));
        QTRY_VERIFY(fixture.status(id).signInAvailable && !fixture.status(id).connections.empty());

        SignInDriver driver(fixture.runtime.client(), fixture.host());
        QVERIFY(!driver.hasPrompt());
        QVERIFY(driver.begin(id, fixture.status(id).connections.front().ref));
        QTRY_VERIFY(driver.hasPrompt());
        QVERIFY(fixture.checks().contains(u"begun"_s));
        QVERIFY(fixture.checks().contains(u"foreign-flow"_s));
        QVERIFY(fixture.checks().contains(u"foreign-generation"_s));
        QVERIFY(fixture.checks().contains(u"unsafe-url"_s));
        QVERIFY(std::holds_alternative<ExtensionSignIn::Confirm>(driver.view().prompt->form));
        driver.answer();
        QTRY_COMPARE(fixture.checks().count(u"confirmed"_s), 1);
        QTRY_VERIFY(!driver.active() && fixture.status(id).signInAvailable);
        QVERIFY(fixture.status().readiness.front().state == ExtensionReadiness::State::NeedsSignIn);
        QCOMPARE(fixture.runtime.client().player()->queue().size(), 1);
        QCOMPARE(fixture.runtime.client().player()->queue().front().path, queued.path);
        QVERIFY(!fixture.checks().contains(u"unexpected-answer"_s));
        QVERIFY(fixture.launches().isEmpty());
        for (const auto &notice : notices) QVERIFY(!protectedValue(notice));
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
        QTRY_VERIFY(fixture.status(id).signInAvailable && !fixture.status(id).connections.empty());

        SignInDriver driver(fixture.runtime.client(), fixture.host());
        QVERIFY(driver.begin(id, fixture.status(id).connections.front().ref));
        QTRY_VERIFY(driver.hasPrompt());

        QString answerValue;
        bool isLaunch = false;
        if (mode == u"choose"_s) {
            const auto *choices = std::get_if<ExtensionSignIn::Choose>(&driver.view().prompt->form);
            QVERIFY(choices != nullptr && choices->options.size() >= 2);
            QCOMPARE(choices->options.at(0).label, std::string("<b>One</b>"));
            answerValue = QString::fromStdString(choices->options.at(1).id);
        }
        if (mode == u"loopback"_s || mode == u"denied"_s) {
            QTRY_VERIFY(driver.hasPrompt() && std::holds_alternative<ExtensionSignIn::OpenUrl>(driver.view().prompt->form));
            QVERIFY(fixture.checks().contains(u"pre-consent-callback-rejected"_s));
            QVERIFY(fixture.checks().contains(u"foreign-ticket"_s));
            isLaunch = true;
        }
        if (mode == u"open-url"_s || mode == u"device-code"_s) {
            isLaunch = true;
        }
        if (mode == u"continued"_s) {
            QVERIFY(std::holds_alternative<ExtensionSignIn::Confirm>(driver.view().prompt->form));
            driver.answer();
            QTRY_VERIFY(driver.hasPrompt() && std::holds_alternative<ExtensionSignIn::MaskedInput>(driver.view().prompt->form));
        }
        if (mode == u"masked-input"_s || mode == u"continued"_s) {
            QVERIFY(std::holds_alternative<ExtensionSignIn::MaskedInput>(driver.view().prompt->form));
            if (mode == u"masked-input"_s) {
                QVERIFY(!ExtensionSignIn::validMaskedValue(std::string(1025, 'x')));
                QVERIFY(!ExtensionSignIn::validMaskedValue(QString(513, u'é').toStdString()));
                auto value = u"synthetic-masked-sentinel👩\u200d💻"_s;
                value += QString(1024 - value.toUtf8().size(), u'x');
                QVERIFY(ExtensionSignIn::validMaskedValue(value.toStdString()));
                answerValue = value;
            } else {
                answerValue = u"synthetic-masked-sentinel"_s;
                QVERIFY(ExtensionSignIn::validMaskedValue(answerValue.toStdString()));
            }
        }
        if (mode == u"device-code"_s) {
            const auto *device = std::get_if<ExtensionSignIn::DeviceCode>(&driver.view().prompt->form);
            QVERIFY(device != nullptr);
            QCOMPARE(device->code, std::string("synthetic-code-sentinel"));
        }
        QVERIFY(fixture.cleanDiagnostics());
        QVERIFY(fixture.launches().isEmpty());
        if (isLaunch) driver.launch();
        else driver.answer(answerValue);

        QTRY_COMPARE(fixture.checks().count(outcome), 1);
        QTRY_VERIFY(!driver.active() && fixture.status(id).signInAvailable);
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
        QTRY_VERIFY(fixture.status(first).signInAvailable && fixture.status(second).signInAvailable
            && !fixture.status(first).connections.empty() && !fixture.status(second).connections.empty());

        SignInDriver left(fixture.runtime.client(), fixture.host()), right(fixture.runtime.client(), fixture.host());
        QVERIFY(left.begin(first, fixture.status(first).connections.front().ref));
        QVERIFY(right.begin(second, fixture.status(second).connections.front().ref));
        QTRY_VERIFY(left.hasPrompt() && right.hasPrompt());
        left.cancel();
        right.answer();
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
        QTRY_VERIFY(fixture.status(id).signInAvailable && !fixture.status(id).connections.empty());
        const auto original = fixture.status().connections.front().ref;
        if (mode == u"open-url"_s) QVERIFY(QFile::remove(fixture.opener()));

        SignInDriver driver(fixture.runtime.client(), fixture.host());
        QVERIFY(driver.begin(id, original));
        if (mode == u"failed"_s || mode == u"forged-reply"_s) {
            QTRY_VERIFY(fixture.checks().contains(u"begun"_s) && !driver.active());
            QVERIFY(!driver.hasPrompt());
        } else {
            QTRY_VERIFY(driver.hasPrompt());
            if (mode == u"cancel"_s) driver.cancel();
            if (mode == u"open-url"_s) driver.launch();
            if (mode == u"timeout"_s) {
                QTRY_VERIFY(driver.hasPrompt() && std::holds_alternative<ExtensionSignIn::OpenUrl>(driver.view().prompt->form));
                driver.launch();
                QTRY_VERIFY(fixture.checks().contains(u"callback-in-flight"_s));
            }
            if (mode == u"reopen"_s || mode == u"replace"_s || mode == u"remove"_s) {
                driver.answer();
                QTRY_VERIFY(driver.waitingForCallback());
            }
            if (mode == u"reopen"_s || mode == u"replace"_s || mode == u"exit"_s)
                QVERIFY(muzaiten::jsonqt::boolField(fixture.host()->handleIpc("extensions-invoke",
                    muzaiten::native::Json{{"id", id.toStdString()}, {"action", "change"}}), "ok"));
            if (mode == u"remove"_s) {
                auto args = original.toJson();
                args["id"] = id.toStdString();
                QVERIFY(muzaiten::jsonqt::boolField(fixture.host()->handleIpc("extensions-remove-connection", args), "ok"));
            }
            if (mode == u"disable"_s) QVERIFY(fixture.host()->setEnabled(id.toStdString(), false));
            if (mode == u"reapproval"_s) {
                QVERIFY(fixture.add(id, u"choose"_s));
                QVERIFY(!fixture.host()->setEnabled(id.toStdString(), true));
                QVERIFY(driver.hasPrompt());
                std::optional<bool> approved;
                fixture.host()->approveUpdate(id.toStdString(), {}, [&](bool ok, std::string) { approved = ok; });
                QTRY_VERIFY(approved.has_value());
                QVERIFY(*approved);
            }
            if (mode == u"shutdown"_s) QVERIFY(fixture.runtime.shutdown());
            QTRY_VERIFY(!driver.active());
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
