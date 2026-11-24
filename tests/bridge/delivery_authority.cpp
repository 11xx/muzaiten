#include "RuntimeFixture.h"
#include "db/Database.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <QDir>
#include <QTest>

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
        QVERIFY(qEnvironmentVariable("MUZAITEN_BRIDGE_DELIVERY_FIXTURE") ==
            qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        QVERIFY(!qEnvironmentVariableIsEmpty("MUZAITEN_BRIDGE_DELIVERY_FIXTURE"));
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
        QCOMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(u"incorrect phrase"_s));
        QTRY_VERIFY(!core.scrobbleSecrets().vaultState().opening);
        QVERIFY(!core.scrobbleSecrets().vaultState().unlocked);
        QCOMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);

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
        QCOMPARE(credential(core), Result::Ok);
        const auto result = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(target, [result](auto value) { *result = value; });
        QTRY_VERIFY(result->has_value());
        QCOMPARE(**result, Result::Ok);
        QCOMPARE(credential(core), Result::Missing);
        QVERIFY(runtime.shutdown());
    }
};

QTEST_GUILESS_MAIN(LegacyDeliveryAuthority)
#include "delivery_authority.moc"
