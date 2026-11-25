#include "RuntimeFixture.h"
#include "app/AppPaths.h"
#include "app/StorePathChecks.h"
#include "db/Database.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionLibrary.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionTypes.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <QDir>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTest>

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
};

QTEST_GUILESS_MAIN(LegacyDeliveryAuthority)
#include "delivery_authority.moc"
