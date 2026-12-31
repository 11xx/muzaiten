#include "app/AppPaths.h"
#include "app/LegacyReturn.h"
#include "app/StoreGeneration.h"
#include "domain/DomainCommands.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <unistd.h>
#include <utility>
#include <vector>

#define private public
#include "app/AppCore.h"
#undef private

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

namespace {
namespace nj = muzaiten::native;
using nj::Json;

std::string envValue(const char *name)
{
    const char *value = std::getenv(name);
    return value ? value : "";
}

Track trackOf(const Json &row)
{
    Track track;
    track.path = nj::getString(row, "path");
    track.title = nj::getString(row, "title");
    track.artistName = nj::getString(row, "artist");
    track.albumTitle = nj::getString(row, "album");
    track.durationMs = nj::getInt64(row, "duration_ms", 0);
    track.musicBrainz.recordingId = nj::getString(row, "mbid");
    return track;
}

StoreGeneration legacyGeneration()
{
    return StoreGeneration::process({}, StoreGeneration::DomainSelection::LegacyBridge);
}
} // namespace

class LegacyReturnCaller {
public:
    NT_SUITE(LegacyReturnCaller)
        NT_CASE(record)
        NT_CASE(stopAt)
        NT_CASE(reportChoice)
    NT_END_SUITE()

    // Records what playback and the import workers would, from a plan of rows.
    void record()
    {
        const auto plan = nj::parseJsonObject(envValue("MUZAITEN_RETURN_PLAN"));
        NT_VERIFY(plan.has_value());
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        int published = 0, expected = 0;
        runtime.client().post([&](AppCore &core) {
            for (const auto &row : nj::getArrayOrEmpty(*plan, "listens"))
                core.listenTracker()->listenReached(trackOf(row), nj::getInt64(row, "at", 0));
            for (const auto &row : nj::getArrayOrEmpty(*plan, "plays")) {
                ListenHistoryStore::PlayEvent event;
                event.track = trackOf(row);
                event.startedAtSecs = nj::getInt64(row, "at", 0);
                event.endedAtSecs = event.startedAtSecs + 3;
                event.playedMs = 3000;
                event.durationMs = event.track.durationMs;
                event.completion = nj::getDouble(row, "completion", -1.0);
                event.outcome = "finished";
                event.userInitiated = true;
                event.source = "queue";
                event.shuffleMode = "off";
                event.sessionId = "return-session";
                core.playEventRecorder()->playEventReady(event);
            }
            for (const auto &row : nj::getArrayOrEmpty(*plan, "removals"))
                core.recordSelectedHistoryEvent("org.muzaiten.queue-removal/1", Json{
                    {"occurred_at", nj::getInt64(row, "at", 0)}, {"track", ListenHistoryStore::trackSnapshot(trackOf(row))},
                    {"was_radio_pick", false}, {"was_unheard", true}, {"radio_active", false}});
            for (const auto &row : nj::getArrayOrEmpty(*plan, "picks"))
                core.recordSelectedHistoryEvent("org.muzaiten.radio-pick/1", Json{
                    {"occurred_at", nj::getInt64(row, "at", 0)}, {"track", ListenHistoryStore::trackSnapshot(trackOf(row))},
                    {"session_kind", "track"}, {"exploration", 40}, {"weights", Json{{"rating", 0.5}}},
                    {"components", Json::array({Json{{"name", "rating"}, {"value", 0.25}}})}, {"score", 0.75}});
            std::vector<ListenHistoryStore::ImportedListen> imported;
            for (const auto &row : nj::getArrayOrEmpty(*plan, "imported")) {
                const auto track = trackOf(row);
                imported.push_back({"listenbrainz", nj::getInt64(row, "at", 0), track.title, track.artistName,
                    track.albumTitle, track.musicBrainz.recordingId, track.path, nj::getString(row, "row"), "account", "{}"});
            }
            std::vector<ListenHistoryStore::PlaycountBaseline> counts;
            for (const auto &row : nj::getArrayOrEmpty(*plan, "counts"))
                counts.push_back({"lastfm", nj::getString(row, "artist"), nj::getString(row, "title"), {},
                    nj::getString(row, "path"), nj::getInt64(row, "count", 0), nj::getInt64(row, "at", 0)});
            muzaiten::domain::EditRadioAnnotations pins{muzaiten::domain::RadioAnnotation::ContentPin, 1'700'000'000'000, {}};
            for (const auto &row : nj::getArrayOrEmpty(*plan, "pins"))
                pins.values.emplace_back(nj::getString(row, "file"), nj::getBool(row, "on", false));
            const auto reply = [&published](int, std::string error) {
                ++published;
                NT_VERIFY2(error.empty(), error);
            };
            if (!imported.empty()) ++expected, core.publishBackfillPage("account", std::move(imported), reply);
            if (!pins.values.empty()) {
                ++expected;
                (void)core.m_catalogueOwner->submit(core.m_alive.token(),
                    muzaiten::domain::CoreCommand{nj::randomUuidV4(), std::move(pins), {}},
                    [reply](muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> saved) {
                        reply(0, saved ? std::string() : saved.error().detail);
                    });
            }
            if (!counts.empty()) ++expected, core.publishBackfillPage("account", std::move(counts), reply);
        });
        NT_VERIFY(runtime.drain());
        NT_TRY_COMPARE(published, expected);
        NT_VERIFY(runtime.shutdown());
    }

    // Stops going back right after one named step.
    void stopAt()
    {
        static const auto target = envValue("MUZAITEN_RETURN_STEP");
        static const auto action = envValue("MUZAITEN_RETURN_ACTION");
        LegacyReturn::setStepHookForTesting([](std::string_view step) {
            if (step != target) return;
            if (action == "kill") ::raise(SIGKILL);
            if (action == "fail") throw std::runtime_error("injected failure");
            if (action == "wait") {
                const std::filesystem::path gate = envValue("MUZAITEN_RETURN_GATE");
                std::ofstream(gate.string() + ".reached").flush();
                while (!std::filesystem::exists(gate)) ::usleep(20'000);
                return;
            }
            // Every further write of more than a page fails, as on a full disk.
            std::signal(SIGXFSZ, SIG_IGN);
            const rlimit limit{4096, 4096};
            ::setrlimit(RLIMIT_FSIZE, &limit);
        });
        std::string problem;
        try {
            LegacyReturn::goBack(legacyGeneration(), false);
        } catch (const std::exception &failure) {
            problem = failure.what();
        }
        std::puts(problem.c_str());
        NT_VERIFY(!problem.empty());
    }

    void reportChoice()
    {
        const auto profile = AppPaths::resolveProfile();
        std::printf("keeps=%d interrupted=%d\n", LegacyReturn::keepsOlderLibrary(profile), LegacyReturn::interrupted(profile));
    }
};

NT_MAIN(LegacyReturnCaller)
