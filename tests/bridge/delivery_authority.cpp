#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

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

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define private public
#include "extensions/ExtensionHost.h"
#undef private

namespace {
using Backend = ExtensionSecretBackend;
using Result = ScrobbleSessions::Result;

const std::string target = "00000000-0000-4000-8000-000000000002";
const std::string passphrase = "private synthetic bridge passphrase";

std::string envValue(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

bool envEmpty(const char *name) noexcept
{
    const char *v = std::getenv(name);
    return v == nullptr || v[0] == '\0';
}

Result credential(AppCore &core)
{
    const auto result = std::make_shared<std::optional<Result>>();
    core.scrobbleCredentialStatus(target, [result](auto status) { *result = status.result; });
    if (!nt::waitFor([result] { return result->has_value(); }, 6000)) return Result::Unavailable;
    return **result;
}
} // namespace

class LegacyDeliveryAuthority final {
public:
    NT_SUITE(LegacyDeliveryAuthority)
        NT_CASE(recordLocalListens)
        NT_CASE(seed)
        NT_CASE(competingOwner)
        NT_CASE(lockedAndRotate)
        NT_CASE(disconnected)
        NT_CASE(ordinarySharedSecrets)
        NT_CASE(bridgedLastFmEnvUpload)
        NT_CASE(bridgedLastFmEnvUploadRollback)
        NT_CASE(bridgedLastFmStorageAfterDisconnect)
        NT_CASE(rolledBackRemoveDestination)
        NT_CASE(adoptedLastFmExplicitLoginMatchesDelivery)
        NT_CASE(adoptedLastFmCredentialsDialogBeforeAndAfterDisconnect)
    NT_END_SUITE()

    void initTestCase()
    {
        const std::string fixture = envValue("MUZAITEN_BRIDGE_DELIVERY_FIXTURE");
        NT_VERIFY(!fixture.empty());
        NT_VERIFY(std::filesystem::path(fixture).is_absolute());
        std::error_code ec;
        NT_VERIFY(std::filesystem::is_directory(fixture, ec) && !ec);
        if (envEmpty("MUZAITEN_STATE_ROOT")) {
            const auto fixtureRoot = StorePaths::resolvedPath(fixture);
            const auto strictlyUnderFixture = [&fixtureRoot](const std::string &path) {
                if (path.empty() || !std::filesystem::path(path).is_absolute()) return false;
                const auto resolved = StorePaths::resolvedPath(path);
                return StorePaths::within(resolved, fixtureRoot) && resolved != fixtureRoot;
            };
            for (const char *overrideVar : {"MUZAITEN_DEV_STATE", "MUZAITEN_DATA_DIR", "MUZAITEN_STATE_DIR",
                                            "MUZAITEN_CONFIG_DIR", "MUZAITEN_CACHE_DIR"}) {
                NT_VERIFY2(envEmpty(overrideVar), overrideVar);
            }
            for (const char *xdgVar : {"XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"}) {
                const std::string value = envValue(xdgVar);
                NT_VERIFY2(strictlyUnderFixture(value), xdgVar);
            }
            const auto resolved = AppPaths::resolveProfile();
            const auto ordinary = AppPaths::ordinaryProfile();
            NT_VERIFY(resolved.root.empty());
            NT_VERIFY(ordinary.root.empty());
            for (const auto &path : {resolved.data, resolved.state, resolved.config, resolved.cache,
                                     ordinary.data, ordinary.state, ordinary.config, ordinary.cache}) {
                NT_VERIFY2(strictlyUnderFixture(path), path);
            }
        } else {
            NT_COMPARE(fixture, envValue("MUZAITEN_STATE_ROOT"));
        }
    }

    void recordLocalListens()
    {
        NT_COMPARE(envValue("MUZAITEN_STORE_GENERATION"), "selected");
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        runtime.client().post([](AppCore &core) {
            const std::filesystem::path root(envValue("MUZAITEN_STATE_ROOT"));
            for (int i = 0; i < 2; ++i) {
                Track track;
                track.path = (root / "local.wav").string();
                track.artistName = "Fixture";
                track.title = "Play " + std::to_string(i);
                track.albumTitle = "Local album";
                track.trackNumber = i + 1;
                track.durationMs = 120000 + i;
                track.musicBrainz.recordingId = "00000000-0000-4000-8000-000000000111";
                core.listenTracker()->listenReached(track, 1710100040 + i * 100);
            }
        });
        NT_VERIFY(runtime.drain());
        NT_VERIFY(runtime.shutdown());
    }

    void seed()
    {
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        core.scrobbleSecrets().openVault(true, ExtensionSecrets::passphrase(passphrase));
        NT_TRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        NT_COMPARE(credential(core), Result::Ok);

        const auto result = std::make_shared<std::optional<Result>>();
        core.adoptScrobbleCredential(target, Backend::Passphrase, [result](auto value) { *result = value; });
        NT_TRY_VERIFY(result->has_value());
        NT_COMPARE(**result, Result::Ok);
        NT_VERIFY(runtime.shutdown());
    }

    void competingOwner()
    {
        nt::RuntimeFixture runtime;
        NT_VERIFY(!runtime.start());
        NT_VERIFY(runtime.startupError().find("Another runtime owns") != std::string::npos);
    }

    void lockedAndRotate()
    {
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        NT_VERIFY(!core.stores().profile().root.empty());
        NT_VERIFY(core.stores().legacyBridge());
        NT_VERIFY(&core.scrobbleSecrets() != &core.extensionHost()->nativeSecrets());
        NT_COMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase("incorrect phrase"));
        NT_TRY_VERIFY(!core.scrobbleSecrets().vaultState().opening);
        NT_VERIFY(!core.scrobbleSecrets().vaultState().unlocked);
        NT_COMPARE(credential(core), Result::Locked);
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        NT_TRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        NT_VERIFY(!core.extensionHost()->secretVaultState().unlocked);

        const auto result = std::make_shared<std::optional<Result>>();
        core.storeScrobbleCredential(target, Backend::Passphrase,
            ScrobbleSessions::secret("private-fixture-rotated"), [result](auto value) { *result = value; });
        NT_TRY_VERIFY(result->has_value());
        NT_COMPARE(**result, Result::Ok);
        core.setScrobbleOffline(false);
        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, std::string(ScrobbleDeliveryStore::legacyGeneration)});
        NT_VERIFY(held.isOpen());
        NT_TRY_COMPARE_WITH_TIMEOUT(held.count(target, true), 1, 10000);
        NT_VERIFY(runtime.shutdown());
    }

    void disconnected()
    {
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        NT_TRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        NT_VERIFY(!core.extensionHost()->secretVaultState().unlocked);
        NT_COMPARE(credential(core), Result::Ok);
        const auto result = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(target, [result](auto value) { *result = value; });
        NT_TRY_VERIFY(result->has_value());
        NT_COMPARE(**result, Result::Ok);
        NT_COMPARE(credential(core), Result::Missing);
        NT_VERIFY(runtime.shutdown());
    }

    void ordinarySharedSecrets()
    {
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        NT_VERIFY(core.stores().profile().root.empty());
        NT_VERIFY(core.stores().legacyBridge());
        NT_COMPARE(&core.scrobbleSecrets(), &core.extensionHost()->nativeSecrets());

        nt::SignalSpy scrobbleChanged(core.scrobbleCredentialsChanged);
        nt::SignalSpy hostVaultChanged(core.extensionHost()->secretVaultChanged);

        core.extensionHost()->openSecretVault(true, ExtensionSecrets::passphrase(passphrase));
        NT_TRY_VERIFY(core.extensionHost()->secretVaultState().unlocked);
        NT_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        NT_VERIFY(!hostVaultChanged.empty());
        NT_VERIFY(!scrobbleChanged.empty());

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
        NT_TRY_VERIFY(extResult->has_value() && scrobbleResult->has_value());
        NT_COMPARE(**extResult, Result::Ok);
        NT_COMPARE(**scrobbleResult, Result::Missing);

        core.scrobbleSecrets().lockVault();
        NT_VERIFY(!core.scrobbleSecrets().vaultState().unlocked);
        NT_VERIFY(!core.extensionHost()->secretVaultState().unlocked);

        core.scrobbleSecrets().openVault(false, ExtensionSecrets::passphrase(passphrase));
        NT_TRY_VERIFY(core.scrobbleSecrets().vaultState().unlocked);
        NT_VERIFY(core.extensionHost()->secretVaultState().unlocked);

        NT_VERIFY(runtime.shutdown());
    }

    void bridgedLastFmEnvUpload()
    {
        const std::string endpoint = envValue("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        NT_VERIFY(!endpoint.empty());
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        NT_VERIFY(core.stores().legacyBridge());

        {
            std::promise<void> endpointSet;
            core.lastFmScrobbler()->post([w = core.lastFmScrobbler(), endpoint, &endpointSet] {
                w->setApiEndpoint(endpoint);
                endpointSet.set_value();
            });
            endpointSet.get_future().wait();
        }
        core.setScrobbleOffline(false);

        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, std::string(ScrobbleDeliveryStore::legacyGeneration)});
        NT_VERIFY(held.isOpen());
        NT_TRY_VERIFY_WITH_TIMEOUT(held.count(ScrobbleDestinationConfig::lastFmId(), false) == 0
                                   && held.count(ScrobbleDestinationConfig::lastFmId(), true) >= 1, 10000);
        core.setScrobbleOffline(true);
        NT_VERIFY(runtime.shutdown());
    }

    void bridgedLastFmEnvUploadRollback()
    {
        const std::string endpoint = envValue("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        NT_VERIFY(!endpoint.empty());
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        NT_VERIFY(!core.stores().legacyBridge());
        NT_VERIFY(core.listenHistory() != nullptr);

        const int sentBefore = core.listenHistory()->sentCount(ScrobbleDestinationConfig::lastFmId());
        {
            std::promise<void> endpointSet;
            core.lastFmScrobbler()->post([w = core.lastFmScrobbler(), endpoint, &endpointSet] {
                w->setApiEndpoint(endpoint);
                endpointSet.set_value();
            });
            endpointSet.get_future().wait();
        }
        core.setScrobbleOffline(false);

        NT_TRY_COMPARE_WITH_TIMEOUT(core.listenHistory()->sentCount(ScrobbleDestinationConfig::lastFmId()),
                                    sentBefore + 1, 10000);
        core.setScrobbleOffline(true);
        NT_VERIFY(runtime.shutdown());
    }

    void bridgedLastFmStorageAfterDisconnect()
    {
        nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        const std::string lastFm = ScrobbleDestinationConfig::lastFmId();

        const auto statusOf = [&core, &lastFm]() {
            const auto observed = std::make_shared<std::optional<ScrobbleSessions::Status>>();
            core.scrobbleCredentialStatus(lastFm, [observed](auto status) { *observed = status; });
            if (!nt::waitFor([observed] { return observed->has_value(); }, 6000))
                return ScrobbleSessions::Status{};
            return **observed;
        };

        const auto before = statusOf();
        NT_VERIFY(before.legacy);
        NT_VERIFY(before.legacyActive);
        NT_VERIFY(!before.backend.has_value());

        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        NT_TRY_VERIFY(disconnected->has_value());
        NT_COMPARE(**disconnected, Result::Ok);

        const auto after = statusOf();
        NT_VERIFY(after.legacy);
        NT_VERIFY(!after.legacyActive);
        NT_VERIFY(!after.backend.has_value());
        NT_COMPARE(after.result, Result::Missing);

        NT_VERIFY(runtime.shutdown());
    }

    void rolledBackRemoveDestination()
    {
        const std::string removeIdStd = "00000000-0000-4000-8000-000000000001";
        nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        auto *client = &runtime.client();
        const auto &env = client->environment();
        const LibraryReader::Paths paths{env.libraryPath, env.playlistPath,
            env.historyPath, env.featuresPath, env.selectedHistory, env.scrobbleDelivery};
        LibraryWriter writer(paths);
        bool writerStopped = false;
        auto writerStopConn = writer.stopped.connectScoped([&] { writerStopped = true; });
        const auto stopWriter = nt::makeScopeGuard([&] {
            writer.stop();
            (void)nt::waitFor([&] { return writerStopped; }, 8000);
        });
        NT_VERIFY(!core.stores().legacyBridge());
        NT_VERIFY(core.scrobbleDestinations().find(removeIdStd) != nullptr);
        NT_VERIFY(client->scrobbleDestinations().find(removeIdStd) != nullptr);

        std::vector<std::pair<std::string, ScrobbleRemovalStatus>> removals;
        auto removalsConn = client->scrobbleRemovalChanged.connectScoped([&](const std::string &id, ScrobbleRemovalStatus st) {
            removals.emplace_back(id, st);
        });
        client->removeScrobbleDestination(removeIdStd, writer);
        NT_TRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(removals, [&](const auto &entry) {
            return entry.first == removeIdStd
                && entry.second.stage == ScrobbleRemovalStatus::Stage::Removed;
        }), 10000);
        NT_VERIFY(core.scrobbleDestinations().find(removeIdStd) == nullptr);
        NT_VERIFY2(client->scrobbleDestinations().find(removeIdStd) == nullptr,
                   "Rolled-back CoreClient must read operational scrobble destinations after removal");
        NT_VERIFY(!client->scrobbleRemovals().contains(removeIdStd));

        // Repeated removal of an already-absent ID must resolve cleanly instead of stalling at Removing.
        removals.clear();
        client->removeScrobbleDestination(removeIdStd, writer);
        NT_TRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(removals, [&](const auto &entry) {
            return entry.first == removeIdStd
                && entry.second.stage == ScrobbleRemovalStatus::Stage::Removed;
        }), 10000);
        NT_VERIFY(!client->scrobbleRemovals().contains(removeIdStd));
        NT_VERIFY(runtime.shutdown());
    }

    void adoptedLastFmExplicitLoginMatchesDelivery()
    {
        const std::string endpoint = envValue("MUZAITEN_BRIDGE_LASTFM_ENDPOINT");
        NT_VERIFY(!endpoint.empty());
        nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        NT_VERIFY(core.stores().legacyBridge());

        {
            std::promise<void> endpointSet;
            core.lastFmScrobbler()->post([w = core.lastFmScrobbler(), endpoint, &endpointSet] {
                w->setApiEndpoint(endpoint);
                endpointSet.set_value();
            });
            endpointSet.get_future().wait();
        }
        core.setScrobbleOffline(false);

        const auto delivery = StoreGeneration::select().scrobbleDelivery();
        ScrobbleDeliveryStore held({delivery, std::string(ScrobbleDeliveryStore::legacyGeneration)});
        NT_VERIFY(held.isOpen());
        NT_TRY_VERIFY_WITH_TIMEOUT(held.count(ScrobbleDestinationConfig::lastFmId(), false) == 0
                                   && held.count(ScrobbleDestinationConfig::lastFmId(), true) >= 1, 10000);
        core.setScrobbleOffline(true);

        const std::string lastFm = ScrobbleDestinationConfig::lastFmId();
        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        NT_TRY_VERIFY(disconnected->has_value());
        NT_COMPARE(**disconnected, Result::Ok);

        // Frontend environment and CoreClient must only expose retained Last.fm
        // application settings, never retained user session keys or user tokens.
        NT_COMPARE(runtime.client().scrobbleApplicationSetting("lastfm.apiKey"), std::string("source-explicit-lastfm-key"));
        NT_COMPARE(runtime.client().scrobbleApplicationSetting("lastfm.sharedSecret"), std::string("source-explicit-lastfm-secret"));
        NT_VERIFY(runtime.client().scrobbleApplicationSetting("lastfm.sessionKey").empty());
        NT_VERIFY(runtime.client().scrobbleApplicationSetting("listenbrainz.token").empty());
        NT_VERIFY(runtime.client().scrobbleApplicationSetting(ScrobbleDestinationConfig::tokenSettingKey(target)).empty());
        NT_COMPARE(runtime.client().lastFmApplicationFallback("lastfm.apiKey"),
                   CoreClient::LastFmApplicationFallback::RetainedProfile);
        NT_COMPARE(runtime.client().lastFmApplicationFallback("lastfm.sharedSecret"),
                   CoreClient::LastFmApplicationFallback::RetainedProfile);

        std::vector<std::string> authUrls;
        auto authUrlConn = runtime.client().lastFmAuthenticationUrlReady.connectScoped([&](const std::string &url) {
            authUrls.push_back(url);
        });
        runtime.client().post([](AppCore &app) {
            app.startLastFmAuthentication(Backend::SessionMemory);
        });
        NT_TRY_VERIFY_WITH_TIMEOUT(!authUrls.empty(), 6000);
        NT_VERIFY(authUrls.front().find("api_key=source-explicit-lastfm-key") != std::string::npos);

        NT_VERIFY(runtime.shutdown());
    }

    void adoptedLastFmCredentialsDialogBeforeAndAfterDisconnect()
    {
        nt::RuntimeFixture runtime([] { return new nt::InertPlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        NT_VERIFY(core.stores().legacyBridge());

        const std::string lastFm = ScrobbleDestinationConfig::lastFmId();
        const auto statusOf = [&core, &lastFm]() {
            const auto observed = std::make_shared<std::optional<ScrobbleSessions::Status>>();
            core.scrobbleCredentialStatus(lastFm, [observed](auto status) { *observed = status; });
            if (!nt::waitFor([observed] { return observed->has_value(); }, 6000))
                return ScrobbleSessions::Status{};
            return **observed;
        };

        const auto before = statusOf();
        NT_VERIFY(before.legacy);
        NT_VERIFY(before.legacyActive);

        const auto disconnected = std::make_shared<std::optional<Result>>();
        core.disconnectScrobbleCredential(lastFm, [disconnected](Result r) { *disconnected = r; });
        NT_TRY_VERIFY(disconnected->has_value());
        NT_COMPARE(**disconnected, Result::Ok);

        const auto after = statusOf();
        NT_VERIFY(after.legacy);
        NT_VERIFY(!after.legacyActive);
        NT_COMPARE(after.result, Result::Missing);

        NT_VERIFY(runtime.shutdown());
    }
};

NT_MAIN(LegacyDeliveryAuthority)
