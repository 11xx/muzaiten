#include "NavigationFixture.h"
#include "RuntimeFixture.h"
#include "app/AppPaths.h"
#include "app/StorePathChecks.h"
#include "db/Database.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionLibrary.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionTypes.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "ui/ScrobbleCredentialsDialog.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>
#include <QUrl>

#define private public
#include "extensions/ExtensionHost.h"
#undef private

using namespace Qt::StringLiterals;

namespace {
using Backend = ExtensionSecretBackend;
using Result = ScrobbleSessions::Result;

const auto target = u"00000000-0000-4000-8000-000000000002"_s;
const auto passphrase = u"private synthetic bridge passphrase"_s;

Result credential(AppCore &core)
{
    const auto result = std::make_shared<std::optional<Result>>();
    core.scrobbleCredentialStatus(target, [result](auto status) { *result = status.result; });
    if (!QTest::qWaitFor([result] { return result->has_value(); }, 6000)) return Result::Unavailable;
    return **result;
}
}

class LegacyDeliveryAuthority final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        const auto fixture = qEnvironmentVariable("MUZAITEN_BRIDGE_DELIVERY_FIXTURE");
        QVERIFY(!fixture.isEmpty());
        QVERIFY(QDir::isAbsolutePath(fixture));
        QVERIFY(QFileInfo(fixture).isDir());
        if (qEnvironmentVariableIsEmpty("MUZAITEN_STATE_ROOT")) {
            const auto fixtureRoot = StorePaths::resolvedPath(fixture);
            const auto strictlyUnderFixture = [&fixtureRoot](const QString &path) {
                if (path.isEmpty() || !QDir::isAbsolutePath(path)) return false;
                const auto resolved = StorePaths::resolvedPath(path);
                return StorePaths::within(resolved, fixtureRoot) && resolved != fixtureRoot;
            };
            for (const char *overrideVar : {"MUZAITEN_DEV_STATE", "MUZAITEN_DATA_DIR", "MUZAITEN_STATE_DIR",
                                            "MUZAITEN_CONFIG_DIR", "MUZAITEN_CACHE_DIR"}) {
                QVERIFY2(qEnvironmentVariableIsEmpty(overrideVar), overrideVar);
            }
            for (const char *xdgVar : {"XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"}) {
                const auto value = qEnvironmentVariable(xdgVar);
                QVERIFY2(strictlyUnderFixture(value), xdgVar);
            }
            const auto resolved = AppPaths::resolveProfile();
            const auto ordinary = AppPaths::ordinaryProfile();
            QVERIFY(resolved.root.isEmpty());
            QVERIFY(ordinary.root.isEmpty());
            for (const auto &path : {resolved.data, resolved.state, resolved.config, resolved.cache,
                                     ordinary.data, ordinary.state, ordinary.config, ordinary.cache}) {
                QVERIFY2(strictlyUnderFixture(path), qPrintable(path));
            }
        } else {
            QCOMPARE(fixture, qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        }
    }

    void recordLocalListens()
    {
        QCOMPARE(qEnvironmentVariable("MUZAITEN_STORE_GENERATION"), u"selected"_s);
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        runtime.client().post([](AppCore &core) {
            for (int i = 0; i < 2; ++i) {
                Track track;
                track.path = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(u"local.wav"_s);
                track.artistName = u"Fixture"_s;
                track.title = u"Play %1"_s.arg(i);
                track.albumTitle = u"Local album"_s;
                track.trackNumber = i + 1;
                track.durationMs = 120000 + i;
                track.musicBrainz.recordingId = u"00000000-0000-4000-8000-000000000111"_s;
                core.listenTracker()->listenReached(track, 1710100040 + i * 100);
            }
        });
        QVERIFY(runtime.drain());
        QVERIFY(runtime.shutdown());
    }

    void seed()
    {
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        core.scrobbleSecrets().openVault(true, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QCOMPARE(credential(core), Result::Ok);

        const auto result = std::make_shared<std::optional<Result>>();
        core.adoptScrobbleCredential(target, Backend::Passphrase, [result](auto value) { *result = value; });
        QTRY_VERIFY(result->has_value());
        QCOMPARE(**result, Result::Ok);
        QVERIFY(runtime.shutdown());
    }

    void competingOwner()
    {
        RuntimeFixture runtime;
        QVERIFY(!runtime.start());
        QVERIFY(runtime.startupError().contains(u"Another runtime owns"_s));
    }

    void lockedAndRotate()
    {
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(!core.stores().profile().root.isEmpty());
        QVERIFY(core.stores().legacyBridge());
        QVERIFY(&core.scrobbleSecrets() != &core.extensionHost()->nativeSecrets());
        QCOMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(u"incorrect phrase"_s));
        QTRY_VERIFY(!core.scrobbleSecrets().vaultState().opening);
        QVERIFY(!core.scrobbleSecrets().vaultState().unlocked);
        QCOMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(!core.extensionHost()->secretVaultState().unlocked);

        const auto result = std::make_shared<std::optional<Result>>();
        core.storeScrobbleCredential(target, Backend::Passphrase,
            ScrobbleSessions::secret(u"private-fixture-rotated"_s), [result](auto value) { *result = value; });
        QTRY_VERIFY(result->has_value());
        QCOMPARE(**result, Result::Ok);
        core.setScrobbleOffline(false);
        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(held.isOpen());
        QTRY_COMPARE_WITH_TIMEOUT(held.count(target, true), 1, 10000);
        QVERIFY(runtime.shutdown());
    }

    void disconnected()
    {
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(!core.extensionHost()->secretVaultState().unlocked);
        QCOMPARE(credential(core), Result::Ok);
        const auto result = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(target, [result](auto value) { *result = value; });
        QTRY_VERIFY(result->has_value());
        QCOMPARE(**result, Result::Ok);
        QCOMPARE(credential(core), Result::Missing);
        QVERIFY(runtime.shutdown());
    }

    void ordinarySharedSecrets()
    {
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(core.stores().profile().root.isEmpty());
        QVERIFY(core.stores().legacyBridge());
        QCOMPARE(&core.scrobbleSecrets(), &core.extensionHost()->nativeSecrets());

        QSignalSpy scrobbleChanged(&core, &AppCore::scrobbleCredentialsChanged);
        QSignalSpy hostVaultChanged(core.extensionHost(), &ExtensionHost::secretVaultChanged);

        core.extensionHost()->openSecretVault(true, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.extensionHost()->secretVaultState().unlocked);
        QVERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(!hostVaultChanged.isEmpty());
        QVERIFY(!scrobbleChanged.isEmpty());

        // Concurrent requests from extensions and scrobblers serialize through the shared instance.
        const auto extResult = std::make_shared<std::optional<Result>>();
        const auto scrobbleResult = std::make_shared<std::optional<Result>>();
        core.extensionHost()->nativeSecrets().selectBackend(Backend::Passphrase);
        core.extensionHost()->nativeSecrets().request(u"fixture.ext"_s, QByteArrayLiteral("fp"), u"conn"_s,
            u"slot"_s, ExtensionSecrets::Operation::Put, QByteArrayLiteral("value"),
            QDeadlineTimer(5000, Qt::PreciseTimer), [] { return true; },
            [extResult](Result r, QByteArrayView) { *extResult = r; });
        core.scrobbleSecrets().requestScrobbler(Backend::Passphrase, target, u"initial"_s,
            ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
            [scrobbleResult](Result r, QByteArrayView) { *scrobbleResult = r; });
        QTRY_VERIFY(extResult->has_value() && scrobbleResult->has_value());
        QCOMPARE(**extResult, Result::Ok);
        QCOMPARE(**scrobbleResult, Result::Missing);

        core.scrobbleSecrets().lockVault();
        QVERIFY(!core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(!core.extensionHost()->secretVaultState().unlocked);

        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(core.extensionHost()->secretVaultState().unlocked);

        QVERIFY(runtime.shutdown());
    }

    void bridgedLastFmEnvUpload()
    {
        const auto endpoint = qEnvironmentVariable("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        QVERIFY(!endpoint.isEmpty());
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(core.stores().legacyBridge());

        QVERIFY(QMetaObject::invokeMethod(core.lastFmScrobbler(), "setApiEndpoint",
                                          Qt::BlockingQueuedConnection, Q_ARG(QUrl, QUrl(endpoint))));
        core.setScrobbleOffline(false);

        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(held.isOpen());
        QTRY_VERIFY_WITH_TIMEOUT(held.count(ScrobbleDestinationConfig::lastFmId(), false) == 0
                                 && held.count(ScrobbleDestinationConfig::lastFmId(), true) >= 1, 10000);
        core.setScrobbleOffline(true);
        QVERIFY(runtime.shutdown());
    }

    void bridgedLastFmEnvUploadRollback()
    {
        const auto endpoint = qEnvironmentVariable("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        QVERIFY(!endpoint.isEmpty());
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(!core.stores().legacyBridge());
        QVERIFY(core.listenHistory() != nullptr);

        const int sentBefore = core.listenHistory()->sentCount(ScrobbleDestinationConfig::lastFmId());
        QVERIFY(QMetaObject::invokeMethod(core.lastFmScrobbler(), "setApiEndpoint",
                                          Qt::BlockingQueuedConnection, Q_ARG(QUrl, QUrl(endpoint))));
        core.setScrobbleOffline(false);

        QTRY_COMPARE_WITH_TIMEOUT(core.listenHistory()->sentCount(ScrobbleDestinationConfig::lastFmId()),
                                  sentBefore + 1, 10000);
        core.setScrobbleOffline(true);
        QVERIFY(runtime.shutdown());
    }

    void bridgedLastFmStorageAfterDisconnect()
    {
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        const auto lastFm = ScrobbleDestinationConfig::lastFmId();

        const auto statusOf = [&core, &lastFm]() {
            const auto observed = std::make_shared<std::optional<ScrobbleSessions::Status>>();
            core.scrobbleCredentialStatus(lastFm, [observed](auto status) { *observed = status; });
            if (!QTest::qWaitFor([observed] { return observed->has_value(); }, 6000))
                return ScrobbleSessions::Status{};
            return **observed;
        };

        const auto before = statusOf();
        QVERIFY(before.legacy);
        QVERIFY(before.legacyActive);
        QVERIFY(!before.backend.has_value());

        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        QTRY_VERIFY(disconnected->has_value());
        QCOMPARE(**disconnected, Result::Ok);

        const auto after = statusOf();
        QVERIFY(after.legacy);
        QVERIFY(!after.legacyActive);
        QVERIFY(!after.backend.has_value());
        QCOMPARE(after.result, Result::Missing);

        auto window = runtime.makeWindow();
        QVERIFY(window);
        QAction *lastFmAction = nullptr;
        for (auto *candidate : window->findChildren<QAction *>()) {
            if (candidate->text() == u"Last.fm API settings…"_s) {
                lastFmAction = candidate;
                break;
            }
        }
        QVERIFY(lastFmAction != nullptr);

        bool exercised = false;
        bool storageEnabled = false;
        QString buttonText;
        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, window.get(), [&] {
            QPointer<QDialog> dialog(qobject_cast<QDialog *>(QApplication::activeModalWidget()));
            if (!dialog) return;
            const auto close = qScopeGuard([dialog] { if (dialog && dialog->isVisible()) dialog->reject(); });
            auto *actionButton = dialog->findChild<QPushButton *>(u"lastfm.accountAction"_s);
            auto *storage = dialog->findChild<QComboBox *>(u"scrobbleStorageChoice"_s);
            if (!actionButton || !storage) return;
            if (!QTest::qWaitFor([actionButton] {
                return actionButton->isEnabled() && actionButton->text() == u"Log in to Last.fm"_s;
            }, 6000)) return;
            buttonText = actionButton->text();
            storageEnabled = storage->isEnabled();
            exercised = true;
        });
        timer.start(0);
        lastFmAction->trigger();
        QVERIFY(exercised);
        QCOMPARE(buttonText, u"Log in to Last.fm"_s);
        QVERIFY2(storageEnabled, "Last.fm storage selector must be enabled after disconnect on bridged profiles");

        window.reset();
        QVERIFY(runtime.shutdown());
    }

    void rolledBackRemoveDestination()
    {
        const auto removeId = u"00000000-0000-4000-8000-000000000001"_s;
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        auto *client = runtime.client();
        auto *writer = runtime.writer();
        QVERIFY(!core.stores().legacyBridge());
        QVERIFY(core.scrobbleDestinations().find(removeId) != nullptr);
        QVERIFY(client->scrobbleDestinations().find(removeId) != nullptr);

        QSignalSpy removals(client, &CoreClient::scrobbleRemovalChanged);
        client->removeScrobbleDestination(removeId, *writer);
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(removals, [&](const QList<QVariant> &entry) {
            return entry.value(0).toString() == removeId
                && entry.value(1).value<ScrobbleRemovalStatus>().stage == ScrobbleRemovalStatus::Stage::Removed;
        }), 10000);
        QVERIFY(core.scrobbleDestinations().find(removeId) == nullptr);
        QVERIFY2(client->scrobbleDestinations().find(removeId) == nullptr,
                 "Rolled-back CoreClient must read operational scrobble destinations after removal");
        QVERIFY(!client->scrobbleRemovals().contains(removeId));

        // Repeated removal of an already-absent ID must resolve cleanly instead of stalling at Removing.
        removals.clear();
        client->removeScrobbleDestination(removeId, *writer);
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(removals, [&](const QList<QVariant> &entry) {
            return entry.value(0).toString() == removeId
                && entry.value(1).value<ScrobbleRemovalStatus>().stage == ScrobbleRemovalStatus::Stage::Removed;
        }), 10000);
        QVERIFY(!client->scrobbleRemovals().contains(removeId));
        QVERIFY(runtime.shutdown());
    }

    void adoptedLastFmExplicitLoginMatchesDelivery()
    {
        const auto endpoint = qEnvironmentVariable("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        QVERIFY(!endpoint.isEmpty());
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(core.stores().legacyBridge());

        QVERIFY(QMetaObject::invokeMethod(core.lastFmScrobbler(), "setApiEndpoint",
                                          Qt::BlockingQueuedConnection, Q_ARG(QUrl, QUrl(endpoint))));
        core.setScrobbleOffline(false);

        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(held.isOpen());
        QTRY_VERIFY_WITH_TIMEOUT(held.count(ScrobbleDestinationConfig::lastFmId(), false) == 0
                                 && held.count(ScrobbleDestinationConfig::lastFmId(), true) >= 1, 10000);
        core.setScrobbleOffline(true);

        const auto lastFm = ScrobbleDestinationConfig::lastFmId();
        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        QTRY_VERIFY(disconnected->has_value());
        QCOMPARE(**disconnected, Result::Ok);

        // Frontend environment and CoreClient must only expose retained Last.fm
        // application settings, never retained user session keys or user tokens.
        QCOMPARE(runtime.client()->scrobbleApplicationSetting(u"lastfm.apiKey"_s), u"source-explicit-lastfm-key"_s);
        QCOMPARE(runtime.client()->scrobbleApplicationSetting(u"lastfm.sharedSecret"_s), u"source-explicit-lastfm-secret"_s);
        QVERIFY(runtime.client()->scrobbleApplicationSetting(u"lastfm.sessionKey"_s).isEmpty());
        QVERIFY(runtime.client()->scrobbleApplicationSetting(u"listenbrainz.token"_s).isEmpty());
        QVERIFY(runtime.client()->scrobbleApplicationSetting(ScrobbleDestinationConfig::tokenSettingKey(target)).isEmpty());
        QCOMPARE(runtime.client()->lastFmApplicationFallback(u"lastfm.apiKey"_s),
                 CoreClient::LastFmApplicationFallback::RetainedProfile);
        QCOMPARE(runtime.client()->lastFmApplicationFallback(u"lastfm.sharedSecret"_s),
                 CoreClient::LastFmApplicationFallback::RetainedProfile);

        auto window = runtime.makeWindow();
        QVERIFY(window);
        QAction *lastFmAction = nullptr;
        for (auto *candidate : window->findChildren<QAction *>()) {
            if (candidate->text() == u"Last.fm API settings…"_s) {
                lastFmAction = candidate;
                break;
            }
        }
        QVERIFY(lastFmAction != nullptr);

        QDesktopServices::setUrlHandler(u"https"_s, this, "ignoreBrowserUrl");
        const auto unsetHandler = qScopeGuard([] { QDesktopServices::unsetUrlHandler(u"https"_s); });
        QSignalSpy authUrlReady(runtime.client(), &CoreClient::lastFmAuthenticationUrlReady);

        bool clickedLogin = false;
        QString keyPlaceholder;
        QString secretPlaceholder;
        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, window.get(), [&] {
            QPointer<QDialog> dialog(qobject_cast<QDialog *>(QApplication::activeModalWidget()));
            if (!dialog) return;
            const auto close = qScopeGuard([dialog] { if (dialog && dialog->isVisible()) dialog->reject(); });
            auto *actionButton = dialog->findChild<QPushButton *>(u"lastfm.accountAction"_s);
            auto *storage = dialog->findChild<QComboBox *>(u"scrobbleStorageChoice"_s);
            auto *apiKey = dialog->findChild<QLineEdit *>(u"lastfm.apiKey"_s);
            auto *sharedSecret = dialog->findChild<QLineEdit *>(u"lastfm.sharedSecret"_s);
            if (!actionButton || !storage || !apiKey || !sharedSecret) return;
            keyPlaceholder = apiKey->placeholderText();
            secretPlaceholder = sharedSecret->placeholderText();
            if (!QTest::qWaitFor([actionButton] {
                return actionButton->isEnabled() && actionButton->text() == u"Log in to Last.fm"_s;
            }, 6000)) return;
            storage->setCurrentIndex(storage->findData(static_cast<int>(Backend::SessionMemory)));
            actionButton->click();
            clickedLogin = QTest::qWaitFor([&authUrlReady] { return !authUrlReady.isEmpty(); }, 6000);
        });
        timer.start(0);
        lastFmAction->trigger();
        QVERIFY(clickedLogin);
        QCOMPARE(keyPlaceholder, u"Using retained profile setting (leave blank)"_s);
        QCOMPARE(secretPlaceholder, u"Using retained profile setting (leave blank)"_s);
        QVERIFY(!keyPlaceholder.contains(QChar(0x2014)));
        QVERIFY(!secretPlaceholder.contains(QChar(0x2014)));
        QVERIFY(!authUrlReady.isEmpty());
        QVERIFY(authUrlReady.first().first().toUrl().toString().contains(u"api_key=source-explicit-lastfm-key"_s));

        window.reset();
        QVERIFY(runtime.shutdown());
    }

    void adoptedLastFmCredentialsDialogBeforeAndAfterDisconnect()
    {
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(core.stores().legacyBridge());

        auto window = runtime.makeWindow();
        QVERIFY(window);
        const auto destinations = runtime.client()->scrobbleDestinations();
        const auto *lastFm = destinations.find(ScrobbleDestinationConfig::lastFmId());
        QVERIFY(lastFm != nullptr);

        bool beforeVerified = false;
        bool afterVerified = false;
        QString promptText;

        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, window.get(), [&] {
            QPointer<QDialog> dialog(qobject_cast<QDialog *>(QApplication::activeModalWidget()));
            if (!dialog) return;
            const auto close = qScopeGuard([dialog] { if (dialog && dialog->isVisible()) dialog->reject(); });
            auto *legacy = dialog->findChild<QLabel *>(u"scrobbleLegacyStatus"_s);
            auto *disconnectBtn = dialog->findChild<QPushButton *>(u"scrobbleDisconnect"_s);
            auto *result = dialog->findChild<QLabel *>(u"scrobbleCredentialResult"_s);
            if (!legacy || !disconnectBtn || !result) return;
            if (!QTest::qWaitFor([legacy, disconnectBtn] {
                return legacy->text().contains(u"legacy settings copy is present"_s) && disconnectBtn->isEnabled();
            }, 6000)) return;
            beforeVerified = true;

            // Clicking Disconnect must accurately state that the retained legacy copy is kept.
            QTimer confirmTimer;
            confirmTimer.setSingleShot(true);
            QObject::connect(&confirmTimer, &QTimer::timeout, dialog.data(), [&] {
                auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                if (!box) return;
                promptText = box->text();
                if (auto *yes = box->button(QMessageBox::Yes)) yes->click();
            });
            confirmTimer.start(0);
            disconnectBtn->click();

            afterVerified = QTest::qWaitFor([legacy, disconnectBtn, result] {
                return result->text() == u"Disconnected."_s
                    && legacy->text().contains(u"retained and inactive"_s)
                    && !disconnectBtn->isEnabled();
            }, 6000);
        });
        timer.start(0);
        showScrobbleCredentials(*runtime.client(), window.get(), *lastFm);
        QVERIFY(beforeVerified);
        QVERIFY(afterVerified);
        QVERIFY2(promptText.contains(u"original settings copy and pending listens are kept"_s), qPrintable(promptText));
        QVERIFY2(!promptText.contains(u"Remove the active credential and any legacy settings copy"_s), qPrintable(promptText));
        QVERIFY2(!promptText.contains(QChar(0x2014)), qPrintable(promptText));

        // Reopening the Credentials dialog after disconnect must keep Disconnect disabled.
        bool reopenedDisabled = false;
        QTimer reopenTimer;
        reopenTimer.setSingleShot(true);
        QObject::connect(&reopenTimer, &QTimer::timeout, window.get(), [&] {
            QPointer<QDialog> dialog(qobject_cast<QDialog *>(QApplication::activeModalWidget()));
            if (!dialog) return;
            const auto close = qScopeGuard([dialog] { if (dialog && dialog->isVisible()) dialog->reject(); });
            auto *legacy = dialog->findChild<QLabel *>(u"scrobbleLegacyStatus"_s);
            auto *disconnectBtn = dialog->findChild<QPushButton *>(u"scrobbleDisconnect"_s);
            if (!legacy || !disconnectBtn) return;
            reopenedDisabled = QTest::qWaitFor([legacy, disconnectBtn] {
                return legacy->text().contains(u"retained and inactive"_s) && !disconnectBtn->isEnabled();
            }, 6000);
        });
        reopenTimer.start(0);
        showScrobbleCredentials(*runtime.client(), window.get(), *lastFm);
        QVERIFY(reopenedDisabled);

        window.reset();
        QVERIFY(runtime.shutdown());
    }

public slots:
    void ignoreBrowserUrl(const QUrl &) {}
};

QTEST_MAIN(LegacyDeliveryAuthority)
#include "delivery_authority.moc"
