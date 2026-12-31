#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace muzaiten::domain;
using muzaiten::musicdata::TypeId;

namespace {

constexpr auto removalKind = "org.muzaiten.queue-removal/1";

struct Fixture {
    Fixture()
    {
        AppPaths::Profile profile;
        profile.root = directory.pathString();
        profile.data = directory.filePathString("data");
        profile.state = directory.filePathString("state");
        profile.cache = directory.filePathString("cache");
        profile.config = directory.filePathString("config");
        for (const auto *name : {"data", "state", "cache", "config"}) NT_VERIFY(directory.mkpath(name));
        path.emplace(*HistoryPath::checked(profile, GenerationId::mint()));
        std::optional<CoreResult<void>> ready;
        owner = std::make_unique<DomainCoordinator>(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { ready.emplace(std::move(result)); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->error().detail);
    }

    ~Fixture() { close(); }

    void close()
    {
        bool closed = false;
        owner->close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 20000));
    }

    std::vector<HistoryRuntimeRecord> stored() const
    {
        const auto history = HistoryStore::open(*path);
        NT_VERIFY2(history.has_value(), history ? "" : history.error().detail);
        return history->recentRuntimeRecords(removalKind, 1000).value();
    }

    nt::TempDir directory;
    std::optional<HistoryPath> path;
    std::unique_ptr<DomainCoordinator> owner;
};

HistoryRuntimeRecord removal(std::string body)
{
    return {TypeId::mint("evidence").format(), removalKind, std::move(body)};
}

ListenCommand listen()
{
    using namespace muzaiten::musicdata;
    auto at = object();
    setMember(at, "utc", Value{std::uint64_t{1700000123000}});
    setMember(at, "precision", stringValue("second"));
    setMember(at, "anchor", stringValue("start"));
    ListenCommand command;
    command.id = TypeId::mint("listen").format();
    command.at = encodeRecord(at);
    return command;
}

}

class HistoryEventBurstTest final {
public:
    NT_SUITE(HistoryEventBurstTest)
        NT_CASE(oneCallCanRecordAnEventPerRemovedSong)
        NT_CASE(aRefusedEventLeavesItsNeighboursStored)
        NT_CASE(closeDrainsAWaitingBurst)
    NT_END_SUITE()

    // Removing many songs submits every event before the loop runs again.
    void oneCallCanRecordAnEventPerRemovedSong()
    {
        Fixture fixture;
        int saved = 0;
        std::vector<std::string> refused;
        const auto note = [&](const auto &result) {
            if (result) ++saved;
            else refused.push_back(result.error().detail);
        };
        for (int row = 0; row < 200; ++row) {
            const auto sent = fixture.owner->submit(fixture.owner->aliveToken(), removal(std::to_string(row)),
                [&](CoreResult<void> result) { note(result); });
            if (!sent) note(sent);
        }
        const auto played = fixture.owner->submit(fixture.owner->aliveToken(), listen(),
            [&](CoreResult<NativeListenOutcome> result) { note(result); });
        if (!played) note(played);
        NT_VERIFY(nt::waitFor([&] { return saved + static_cast<int>(refused.size()) == 201; }, 20000));
        NT_COMPARE(refused.size(), std::size_t{0});

        const auto stored = fixture.stored();
        NT_COMPARE(stored.size(), std::size_t{200});
        for (int row = 0; row < 200; ++row)
            NT_COMPARE(stored[static_cast<std::size_t>(199 - row)].body, std::to_string(row));
    }

    void aRefusedEventLeavesItsNeighboursStored()
    {
        Fixture fixture;
        const auto first = removal("first");
        auto reused = first;
        reused.body = "different";
        const std::vector<HistoryRuntimeRecord> events{first, first, reused, {TypeId::mint("evidence").format(), "unknown/1", "{}"},
            removal("last")};
        std::vector<std::string> replies;
        for (const auto &event : events)
            NT_VERIFY(fixture.owner->submit(fixture.owner->aliveToken(), event, [&](CoreResult<void> result) {
                replies.push_back(result ? "saved" : result.error().detail);
            }).has_value());
        NT_VERIFY(nt::waitFor([&] { return replies.size() == events.size(); }, 10000));
        NT_COMPARE(replies[0], std::string("saved"));
        NT_COMPARE(replies[1], std::string("saved"));
        NT_COMPARE(replies[2], std::string("History event ID reused"));
        NT_COMPARE(replies[3], std::string("Invalid History event"));
        NT_COMPARE(replies[4], std::string("saved"));
        NT_COMPARE(fixture.stored().size(), std::size_t{2});
    }

    void closeDrainsAWaitingBurst()
    {
        Fixture fixture;
        for (int row = 0; row < 40; ++row)
            NT_VERIFY(fixture.owner->submit(fixture.owner->aliveToken(), removal("{}"), {}).has_value());
        fixture.close();
        NT_COMPARE(fixture.stored().size(), std::size_t{40});
    }
};

NT_MAIN(HistoryEventBurstTest)
