#include "NativeSignalSpy.h"
#include "RuntimeFixture.h"
#include "app/AppPaths.h"
#include "app/StorePathChecks.h"
#include "db/Database.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionLibrary.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionTypes.h"
#include "runtime/LibraryWriter.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <QDir>
#include <QFileInfo>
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

const std::string target = "00000000-0000-4000-8000-000000000002";
const std::string passphrase = "private synthetic bridge passphrase";

Result credential(AppCore &core)
{
    const auto result = std::make_shared<std::optional<Result>>();
    core.scrobbleCredentialStatus(QString::fromStdString(target), [result](auto status) { *result = status.result; });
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
            const auto fixtureRoot = StorePaths::resolvedPath(fixture.toStdString());
            const auto strictlyUnderFixture = [&fixtureRoot](const QString &path) {
                if (path.isEmpty() || !QDir::isAbsolutePath(path)) return false;
                const auto resolved = StorePaths::resolvedPath(path.toStdString());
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
            QVERIFY(resolved.root.empty());
            QVERIFY(ordinary.root.empty());
            for (const auto &path : {resolved.data, resolved.state, resolved.config, resolved.cache,
                                     ordinary.data, ordinary.state, ordinary.config, ordinary.cache}) {
                QVERIFY2(strictlyUnderFixture(QString::fromStdString(path)), path.c_str());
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
                track.path = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(u"local.wav"_s).toStdString();
                track.artistName = "Fixture";
                track.title = "Play " + std::to_string(i);
                track.albumTitle = "Local album";
                track.trackNumber = i + 1;
                track.durationMs = 120000 + i;
                track.musicBrainz.recordingId = "00000000-0000-4000-8000-000000000111";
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
        core.adoptScrobbleCredential(QString::fromStdString(target), Backend::Passphrase, [result](auto value) { *result = value; });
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
        QVERIFY(!core.stores().profile().root.empty());
        QVERIFY(core.stores().legacyBridge());
        QVERIFY(&core.scrobbleSecrets() != &core.extensionHost()->nativeSecrets());
        QCOMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase("incorrect phrase"));
        QTRY_VERIFY(!core.scrobbleSecrets().vaultState().opening);
        QVERIFY(!core.scrobbleSecrets().vaultState().unlocked);
        QCOMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(!core.extensionHost()->secretVaultState().unlocked);

        const auto result = std::make_shared<std::optional<Result>>();
        core.storeScrobbleCredential(QString::fromStdString(target), Backend::Passphrase,
            ScrobbleSessions::secret("private-fixture-rotated"), [result](auto value) { *result = value; });
        QTRY_VERIFY(result->has_value());
        QCOMPARE(**result, Result::Ok);
        core.setScrobbleOffline(false);
        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, std::string(ScrobbleDeliveryStore::legacyGeneration)});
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
        core.disconnectScrobbleCredential(QString::fromStdString(target), [result](auto value) { *result = value; });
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
        QVERIFY(core.stores().profile().root.empty());
        QVERIFY(core.stores().legacyBridge());
        QCOMPARE(&core.scrobbleSecrets(), &core.extensionHost()->nativeSecrets());

        muzaiten::test::NativeSignalSpy scrobbleChanged(core.scrobbleCredentialsChanged);
        muzaiten::test::NativeSignalSpy hostVaultChanged(core.extensionHost()->secretVaultChanged);

        core.extensionHost()->openSecretVault(true, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(core.extensionHost()->secretVaultState().unlocked);
        QVERIFY(core.scrobbleSecrets().vaultState().unlocked);
        QVERIFY(!hostVaultChanged.isEmpty());
        QVERIFY(!scrobbleChanged.isEmpty());

        // Concurrent requests from extensions and scrobblers serialize through the shared instance.
        const auto extResult = std::make_shared<std::optional<Result>>();
        const auto scrobbleResult = std::make_shared<std::optional<Result>>();
        core.extensionHost()->nativeSecrets().selectBackend(Backend::Passphrase);
        core.extensionHost()->nativeSecrets().request("fixture.ext", "fp", "conn",
            "slot", ExtensionSecrets::Operation::Put, "value",
            muzaiten::native::Deadline(5000), [] { return true; },
            [extResult](Result r, std::string_view) { *extResult = r; });
        core.scrobbleSecrets().requestScrobbler(Backend::Passphrase, target, "initial",
            ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
            [scrobbleResult](Result r, std::string_view) { *scrobbleResult = r; });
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

        {
            std::promise<void> endpointSet;
            core.lastFmScrobbler()->post([w = core.lastFmScrobbler(), endpoint, &endpointSet] {
                w->setApiEndpoint(endpoint.toStdString());
                endpointSet.set_value();
            });
            endpointSet.get_future().wait();
        }
        core.setScrobbleOffline(false);

        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, std::string(ScrobbleDeliveryStore::legacyGeneration)});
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
        {
            std::promise<void> endpointSet;
            core.lastFmScrobbler()->post([w = core.lastFmScrobbler(), endpoint, &endpointSet] {
                w->setApiEndpoint(endpoint.toStdString());
                endpointSet.set_value();
            });
            endpointSet.get_future().wait();
        }
        core.setScrobbleOffline(false);

        QTRY_COMPARE_WITH_TIMEOUT(core.listenHistory()->sentCount(ScrobbleDestinationConfig::lastFmId()),
                                  sentBefore + 1, 10000);
        core.setScrobbleOffline(true);
        QVERIFY(runtime.shutdown());
    }

    void bridgedLastFmStorageAfterDisconnect()
    {
        RuntimeFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        const QString lastFm = QString::fromStdString(ScrobbleDestinationConfig::lastFmId());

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

        QVERIFY(runtime.shutdown());
    }

    void rolledBackRemoveDestination()
    {
        const auto removeId = u"00000000-0000-4000-8000-000000000001"_s;
        const std::string removeIdStd = removeId.toStdString();
        RuntimeFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        auto *client = &runtime.client();
        const auto &env = client->environment();
        const LibraryReader::Paths paths{env.libraryPath, env.playlistPath,
            env.historyPath, env.featuresPath, env.selectedHistory, env.scrobbleDelivery};
        LibraryWriter writer(paths);
        bool writerStopped = false;
        auto writerStopConn = writer.stopped.connectScoped([&] { writerStopped = true; });
        const auto stopWriter = qScopeGuard([&] {
            writer.stop();
            (void)QTest::qWaitFor([&] { return writerStopped; }, 8000);
        });
        QVERIFY(!core.stores().legacyBridge());
        QVERIFY(core.scrobbleDestinations().find(removeIdStd) != nullptr);
        QVERIFY(client->scrobbleDestinations().find(removeIdStd) != nullptr);

        QVector<QPair<QString, ScrobbleRemovalStatus>> removals;
        auto removalsConn = client->scrobbleRemovalChanged.connectScoped([&](const QString &id, ScrobbleRemovalStatus st) {
            removals.push_back({id, st});
        });
        client->removeScrobbleDestination(removeId, writer);
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(removals, [&](const auto &entry) {
            return entry.first == removeId
                && entry.second.stage == ScrobbleRemovalStatus::Stage::Removed;
        }), 10000);
        QVERIFY(core.scrobbleDestinations().find(removeIdStd) == nullptr);
        QVERIFY2(client->scrobbleDestinations().find(removeIdStd) == nullptr,
                 "Rolled-back CoreClient must read operational scrobble destinations after removal");
        QVERIFY(!client->scrobbleRemovals().contains(removeId));

        // Repeated removal of an already-absent ID must resolve cleanly instead of stalling at Removing.
        removals.clear();
        client->removeScrobbleDestination(removeId, writer);
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(removals, [&](const auto &entry) {
            return entry.first == removeId
                && entry.second.stage == ScrobbleRemovalStatus::Stage::Removed;
        }), 10000);
        QVERIFY(!client->scrobbleRemovals().contains(removeId));
        QVERIFY(runtime.shutdown());
    }

    void adoptedLastFmExplicitLoginMatchesDelivery()
    {
        const auto endpoint = qEnvironmentVariable("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        QVERIFY(!endpoint.isEmpty());
        RuntimeFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(core.stores().legacyBridge());

        {
            std::promise<void> endpointSet;
            core.lastFmScrobbler()->post([w = core.lastFmScrobbler(), endpoint, &endpointSet] {
                w->setApiEndpoint(endpoint.toStdString());
                endpointSet.set_value();
            });
            endpointSet.get_future().wait();
        }
        core.setScrobbleOffline(false);

        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, std::string(ScrobbleDeliveryStore::legacyGeneration)});
        QVERIFY(held.isOpen());
        QTRY_VERIFY_WITH_TIMEOUT(held.count(ScrobbleDestinationConfig::lastFmId(), false) == 0
                                 && held.count(ScrobbleDestinationConfig::lastFmId(), true) >= 1, 10000);
        core.setScrobbleOffline(true);

        const QString lastFm = QString::fromStdString(ScrobbleDestinationConfig::lastFmId());
        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        QTRY_VERIFY(disconnected->has_value());
        QCOMPARE(**disconnected, Result::Ok);

        // Frontend environment and CoreClient must only expose retained Last.fm
        // application settings, never retained user session keys or user tokens.
        QCOMPARE(runtime.client().scrobbleApplicationSetting(u"lastfm.apiKey"_s), u"source-explicit-lastfm-key"_s);
        QCOMPARE(runtime.client().scrobbleApplicationSetting(u"lastfm.sharedSecret"_s), u"source-explicit-lastfm-secret"_s);
        QVERIFY(runtime.client().scrobbleApplicationSetting(u"lastfm.sessionKey"_s).isEmpty());
        QVERIFY(runtime.client().scrobbleApplicationSetting(u"listenbrainz.token"_s).isEmpty());
        QVERIFY(runtime.client().scrobbleApplicationSetting(QString::fromStdString(ScrobbleDestinationConfig::tokenSettingKey(target))).isEmpty());
        QCOMPARE(runtime.client().lastFmApplicationFallback(u"lastfm.apiKey"_s),
                 CoreClient::LastFmApplicationFallback::RetainedProfile);
        QCOMPARE(runtime.client().lastFmApplicationFallback(u"lastfm.sharedSecret"_s),
                 CoreClient::LastFmApplicationFallback::RetainedProfile);

        QStringList authUrls;
        auto authUrlConn = runtime.client().lastFmAuthenticationUrlReady.connectScoped([&](const QString &url) {
            authUrls.push_back(url);
        });
        runtime.client().post([](AppCore &app) {
            app.startLastFmAuthentication(Backend::SessionMemory);
        });
        QTRY_VERIFY_WITH_TIMEOUT(!authUrls.isEmpty(), 6000);
        QVERIFY(authUrls.first().contains(u"api_key=source-explicit-lastfm-key"_s));

        QVERIFY(runtime.shutdown());
    }

    void adoptedLastFmCredentialsDialogBeforeAndAfterDisconnect()
    {
        RuntimeFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        QVERIFY(core.stores().legacyBridge());

        const QString lastFm = QString::fromStdString(ScrobbleDestinationConfig::lastFmId());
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

        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        QTRY_VERIFY(disconnected->has_value());
        QCOMPARE(**disconnected, Result::Ok);

        const auto after = statusOf();
        QVERIFY(after.legacy);
        QVERIFY(!after.legacyActive);
        QCOMPARE(after.result, Result::Missing);

        QVERIFY(runtime.shutdown());
    }
};

QTEST_MAIN(LegacyDeliveryAuthority)
#include "delivery_authority.moc"
