#include "native/Json.h"
#include "native_test/NativeAudioDeviceFixtures.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define private public
#include "playback/DirectDeviceResolver.h"
#undef private

using Status = AudioDeviceControl::DirectTarget::Status;

class AudioDeviceControlTest final {
public:
    NT_SUITE(AudioDeviceControlTest)
        NT_CASE(absentIdentityNeverResolvesToTheReusedNumber)
        NT_CASE(identityFollowsTheCardToItsNewNumber)
        NT_CASE(manualEntryKeepsItsDeviceString)
        NT_CASE(snapshotReadsAnswerLater)
        NT_CASE(systemReadDoesNotWaitForPwDump)
        NT_CASE(takeoverAndReleaseSwitchOnlyTheGivenCard)
        NT_CASE(resolverReusesOnlyFoundCards)
        NT_CASE(resolverLooksAgainForACardRegisteredAfterAMiss)
        NT_CASE(readSnapshotSupportsNullContext)
        NT_CASE(takeOverAndReleaseUseLiveProfileIndicesAndRejectMissingOffProfile)
    NT_END_SUITE()

    // Card A is gone and card B now has A's old number: A's identity must
    // resolve to nothing, never to B.
    void absentIdentityNeverResolvesToTheReusedNumber()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{41, 2, "alsa_card.b", "Card B"}};
        const auto target = AudioDeviceControl::resolveDirect("alsa_card.a", "hw:2");
        NT_COMPARE(target.status, Status::Unavailable);
        NT_VERIFY(!AudioDeviceControl::findSelected("alsa_card.a", "hw:2"));
        NT_VERIFY(AudioDeviceControl::findByHwPath("hw:2").has_value());
    }

    void identityFollowsTheCardToItsNewNumber()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {
            {41, 2, "alsa_card.b", "Card B"},
            {42, 3, "alsa_card.a", "Card A"},
        };
        const auto target = AudioDeviceControl::resolveDirect("alsa_card.a", "hw:2");
        NT_COMPARE(target.status, Status::Resolved);
        NT_COMPARE(target.hwPath, std::string("hw:3"));
        NT_COMPARE(target.description, std::string("Card A"));
        const auto selected = AudioDeviceControl::findSelected("alsa_card.a", "hw:2");
        NT_VERIFY(selected.has_value());
        NT_COMPARE(selected->pwId, 42);
    }

    // An entry without a stable id (typed by hand, or saved before ids were
    // recorded) opens its device string as given.
    void manualEntryKeepsItsDeviceString()
    {
        nt::FakeAudioGraph graph;
        const auto target = AudioDeviceControl::resolveDirect("", "hw:CARD=Example,DEV=0");
        NT_COMPARE(target.status, Status::Manual);
        NT_COMPARE(target.hwPath, std::string("hw:CARD=Example,DEV=0"));
        NT_COMPARE(AudioDeviceControl::resolveDirect("", "").status, Status::Unavailable);
        NT_COMPARE(graph.dumps, 0);
    }

    // One snapshot answers several questions, and a read that has not
    // answered never holds up its caller.
    void snapshotReadsAnswerLater()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.a", "Card A"}};
        graph.readDelayMs = 100;
        muzaiten::native::AliveGuard context;
        std::optional<AudioDeviceControl::Snapshot> answer;
        AudioDeviceControl::readSnapshot(context.token(), [&answer](const AudioDeviceControl::Snapshot &snap) {
            answer = snap;
        });
        NT_VERIFY(!answer);
        NT_TRY_VERIFY(answer.has_value());
        NT_COMPARE(graph.dumps, 1);
        const auto card = AudioDeviceControl::findSelected(*answer, "alsa_card.a", "");
        NT_VERIFY(card.has_value());
        NT_COMPARE(card->hwPath, std::string("hw:3"));
        NT_COMPARE(AudioDeviceControl::sinkNodeId(*answer, "hw:3"), 1042);
        NT_VERIFY(AudioDeviceControl::sinkNodeReady(*answer, "hw:3"));
        NT_COMPARE(graph.dumps, 1);

        // No answer reaches a caller that is gone.
        auto gone = std::make_unique<muzaiten::native::AliveGuard>();
        bool answered = false;
        AudioDeviceControl::readSnapshot(gone->token(), [&answered](const AudioDeviceControl::Snapshot &) { answered = true; });
        gone.reset();
        NT_WAIT(250);
        NT_VERIFY(!answered);
    }

    // The installed reader runs pw-dump without waiting for it, and a pw-dump
    // that hangs answers with an empty graph once its time is up.
    void systemReadDoesNotWaitForPwDump()
    {
        nt::TempDir bin;
        NT_VERIFY(bin.isValid());
        const auto writeTool = [&bin](std::string_view script) {
            const auto toolPath = bin.filePath("pw-dump");
            NT_VERIFY(nt::writeFile(toolPath, script));
            std::error_code ec;
            std::filesystem::permissions(
                toolPath,
                std::filesystem::perms::owner_read
                    | std::filesystem::perms::owner_write
                    | std::filesystem::perms::owner_exec,
                std::filesystem::perm_options::replace,
                ec);
            NT_VERIFY(!ec);
        };
        const char *prevPath = std::getenv("PATH");
        const std::string newPath = bin.pathString() + ":" + (prevPath != nullptr ? prevPath : "");
        nt::ScopedEnv pathEnv("PATH", newPath);

        nt::FakeAudioGraph fixture;
        fixture.cards = {{42, 3, "alsa_card.a", "Card A"}};
        const std::string graphJson = fixture.snapshot().dump();
        NT_VERIFY(static_cast<bool>(fixture.replaced().dumpAsync));

        auto elapsedMs = [](auto start) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
        };

        writeTool("#!/bin/sh\nsleep 0.3\ncat <<'JSON'\n" + graphJson + "\nJSON\n");
        muzaiten::native::AliveGuard context;
        std::optional<AudioDeviceControl::Snapshot> answer;
        auto clockStart = std::chrono::steady_clock::now();
        fixture.replaced().dumpAsync(context.token(), [&answer](std::optional<std::string> out) {
            const auto parsed = out ? muzaiten::native::parseJson(*out)
                                    : std::expected<muzaiten::native::Json, std::string>(std::unexpected("empty"));
            answer = AudioDeviceControl::Snapshot{(parsed && parsed->is_array()) ? *parsed : muzaiten::native::Json::array()};
        });
        NT_VERIFY(elapsedMs(clockStart) < 200);
        NT_VERIFY(!answer);
        NT_TRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 5000);
        NT_VERIFY(AudioDeviceControl::findSelected(*answer, "alsa_card.a", "").has_value());

        writeTool("#!/bin/sh\nexec sleep 30\n");
        answer.reset();
        clockStart = std::chrono::steady_clock::now();
        fixture.replaced().dumpAsync(context.token(), [&answer](std::optional<std::string> out) {
            const auto parsed = out ? muzaiten::native::parseJson(*out)
                                    : std::expected<muzaiten::native::Json, std::string>(std::unexpected("empty"));
            answer = AudioDeviceControl::Snapshot{(parsed && parsed->is_array()) ? *parsed : muzaiten::native::Json::array()};
        });
        NT_VERIFY(elapsedMs(clockStart) < 200);
        NT_TRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 6000);
        NT_VERIFY(answer->empty());

        // A caller that goes away mid-read is not held up by the process and
        // gets no answer; the process is killed and released after it exits.
        writeTool("#!/bin/sh\nsleep 1\necho '[]'\n");
        bool answered = false;
        auto leaving = std::make_unique<muzaiten::native::AliveGuard>();
        fixture.replaced().dumpAsync(leaving->token(), [&answered](std::optional<std::string>) { answered = true; });
        clockStart = std::chrono::steady_clock::now();
        leaving.reset();
        NT_VERIFY(elapsedMs(clockStart) < 200);
        NT_WAIT(1500);
        NT_VERIFY(!answered);

        // A timed-out read whose answer ends its caller: the caller's
        // destruction does not wait for the killed process either.
        writeTool("#!/bin/sh\nexec sleep 30\n");
        auto ending = std::make_unique<muzaiten::native::AliveGuard>();
        std::int64_t deleteMs = -1;
        fixture.replaced().dumpAsync(ending->token(), [&ending, &deleteMs, &elapsedMs](std::optional<std::string>) {
            const auto deletingStart = std::chrono::steady_clock::now();
            ending.reset();
            deleteMs = elapsedMs(deletingStart);
        });
        NT_TRY_VERIFY_WITH_TIMEOUT(ending == nullptr, 6000);
        NT_VERIFY(deleteMs >= 0 && deleteMs < 200);
        NT_WAIT(500);
    }

    void takeoverAndReleaseSwitchOnlyTheGivenCard()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{41, 2, "alsa_card.b", "Card B"}};
        const auto card = AudioDeviceControl::findSelected("alsa_card.b", "");
        NT_VERIFY(card.has_value());
        NT_VERIFY(AudioDeviceControl::takeOver(*card));
        NT_VERIFY(AudioDeviceControl::release(*card));
        const std::vector<std::pair<int, int>> expected{{41, 0}, {41, 1}};
        NT_VERIFY(graph.profileSwitches == expected);
    }

    // A found card is reused until a sound card appears or goes away; an
    // absent one is looked for again at every use.
    void resolverReusesOnlyFoundCards()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.a", "Card A"}};
        DirectDeviceResolver resolver;
        NT_COMPARE(resolver.resolve("alsa_card.a", "").hwPath, std::string("hw:3"));
        const int afterFirst = graph.dumps;
        (void)resolver.resolve("alsa_card.a", "");
        NT_COMPARE(graph.dumps, resolver.m_watching ? afterFirst : afterFirst + 1);

        graph.cards.clear();
        resolver.invalidate();
        NT_COMPARE(resolver.resolve("alsa_card.a", "hw:3").status, Status::Unavailable);
        const int afterAbsent = graph.dumps;
        (void)resolver.resolve("alsa_card.a", "hw:3");
        NT_COMPARE(graph.dumps, afterAbsent + 1);

        // A device-node change forgets the reused answer at once and
        // announces the change once PipeWire had time to catch up.
        graph.cards = {{42, 5, "alsa_card.a", "Card A"}};
        nt::SignalSpy changed(resolver.cardsChanged);
        resolver.handleDeviceNodesChanged();
        NT_COMPARE(resolver.resolve("alsa_card.a", "").hwPath, std::string("hw:5"));
        NT_TRY_COMPARE_WITH_TIMEOUT(changed.count(), std::size_t{1}, 3000);
    }

    // A card may register after the device-node event; an absent answer is not
    // reused, so the next use finds it.
    void resolverLooksAgainForACardRegisteredAfterAMiss()
    {
        nt::FakeAudioGraph graph;
        DirectDeviceResolver resolver;
        NT_COMPARE(resolver.resolve("alsa_card.a", "hw:3").status, Status::Unavailable);
        graph.cards = {{42, 7, "alsa_card.a", "Card A"}};
        NT_COMPARE(resolver.resolve("alsa_card.a", "hw:3").hwPath, std::string("hw:7"));
        NT_VERIFY(graph.profileSwitches.empty());
    }

    void readSnapshotSupportsNullContext()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.a", "Card A"}};
        graph.readDelayMs = 20;
        std::optional<AudioDeviceControl::Snapshot> answer;
        AudioDeviceControl::readSnapshot({}, [&answer](const AudioDeviceControl::Snapshot &snap) {
            answer = snap;
        });
        NT_TRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 2000);
        NT_VERIFY(AudioDeviceControl::findSelected(*answer, "alsa_card.a", "").has_value());

        // Cached snapshot path with null context must also deliver.
        std::optional<AudioDeviceControl::Snapshot> cachedAnswer;
        AudioDeviceControl::readSnapshot({}, [&cachedAnswer](const AudioDeviceControl::Snapshot &snap) {
            cachedAnswer = snap;
        });
        NT_TRY_VERIFY_WITH_TIMEOUT(cachedAnswer.has_value(), 2000);
        NT_VERIFY(AudioDeviceControl::findSelected(*cachedAnswer, "alsa_card.a", "").has_value());
    }

    void takeOverAndReleaseUseLiveProfileIndicesAndRejectMissingOffProfile()
    {
        using muzaiten::native::Json;
        std::vector<std::pair<int, int>> switches;
        bool includeOff = true;
        int liveOffIdx = 7;
        int liveAudioIdx = 9;
        const auto prev = AudioDeviceControl::setTooling({
            [] { return true; },
            [&]() -> std::optional<std::string> {
                Json profiles = Json::array();
                if (includeOff) {
                    profiles.push_back(Json::object({
                        {"index", liveOffIdx},
                        {"name", "off"},
                        {"available", "yes"},
                        {"priority", 0},
                    }));
                }
                profiles.push_back(Json::object({
                    {"index", liveAudioIdx},
                    {"name", "output:analog-stereo"},
                    {"available", "yes"},
                    {"priority", 100},
                }));
                const Json props = Json::object({
                    {"device.api", "alsa"},
                    {"api.alsa.path", "hw:4"},
                    {"api.alsa.card", "4"},
                    {"device.name", "alsa_card.live"},
                    {"device.description", "Live DAC"},
                });
                const Json params = Json::object({
                    {"Profile", Json::array({
                        Json::object({
                            {"index", liveAudioIdx},
                            {"name", "output:analog-stereo"},
                        }),
                    })},
                    {"EnumProfile", std::move(profiles)},
                });
                const Json arr = Json::array({
                    Json::object({
                        {"id", 55},
                        {"type", "PipeWire:Interface:Device"},
                        {"info", Json::object({
                            {"props", props},
                            {"params", params},
                        })},
                    }),
                });
                return arr.dump();
            },
            [&](int pwId, int profileIndex, std::string *) {
                switches.emplace_back(pwId, profileIndex);
                return true;
            },
            {},
        });
        const auto restore = nt::makeScopeGuard([&prev] { AudioDeviceControl::setTooling(prev); });

        // Caller holds stale profile indices (0 and 1); takeOver and release must use live indices (7 and 9).
        AudioDeviceControl::DeviceState stale;
        stale.pwId = 55;
        stale.cardIndex = 4;
        stale.hwPath = "hw:4";
        stale.stableId = "alsa_card.live";
        stale.description = "Live DAC";
        stale.offProfileIndex = 0;
        stale.bestAudioProfileIndex = 1;

        std::string err;
        NT_VERIFY(AudioDeviceControl::takeOver(stale, &err));
        NT_VERIFY(AudioDeviceControl::release(stale, -1, &err));
        const std::vector<std::pair<int, int>> expected{{55, 7}, {55, 9}};
        NT_VERIFY(switches == expected);

        // When the live device has no "off" profile, takeOver must fail instead of falling back to profile 0.
        includeOff = false;
        switches.clear();
        NT_VERIFY(!AudioDeviceControl::takeOver(stale, &err));
        NT_VERIFY(!err.empty());
        NT_VERIFY(switches.empty());
    }
};

NT_MAIN(AudioDeviceControlTest)
