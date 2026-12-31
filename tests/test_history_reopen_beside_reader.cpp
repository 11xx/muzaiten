#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <filesystem>
#include <optional>
#include <string>

using namespace muzaiten::domain;

namespace {

bool writerOpen(const std::filesystem::path &file)
{
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd", error)) {
        std::error_code gone;
        if (std::filesystem::read_symlink(entry.path(), gone) == file && !gone) return true;
    }
    return false;
}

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
        const auto generation = GenerationId::mint();
        path.emplace(*HistoryPath::checked(profile, generation));
        std::optional<CoreResult<void>> ready;
        owner = std::make_unique<DomainCoordinator>(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { ready.emplace(std::move(result)); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->error().detail);
        file = std::filesystem::canonical(path->filePath());
    }

    ~Fixture()
    {
        bool closed = false;
        owner->close([&] { closed = true; });
        (void)nt::waitFor([&] { return closed; }, 10000);
    }

    bool closesIdle()
    {
        return nt::waitFor([&] { return !writerOpen(file); }, 5000);
    }

    // Empty means the write was acknowledged.
    std::string listen()
    {
        using namespace muzaiten::musicdata;
        auto at = object();
        setMember(at, "utc", Value{std::uint64_t{1700000123000}});
        setMember(at, "precision", stringValue("second"));
        setMember(at, "anchor", stringValue("start"));
        ListenCommand command;
        command.id = TypeId::mint("listen").format();
        command.at = encodeRecord(at);
        return outcome<NativeListenOutcome>(std::move(command));
    }

    std::string event()
    {
        return outcome<void>(HistoryRuntimeRecord{
            muzaiten::musicdata::TypeId::mint("evidence").format(), "play-event/1", "{}"});
    }

    template<class Outcome>
    std::string outcome(auto command)
    {
        std::optional<std::string> reply;
        const auto sent = owner->submit(owner->aliveToken(), std::move(command), [&](CoreResult<Outcome> result) {
            reply.emplace(result ? std::string() : result.error().detail);
        });
        if (!sent) return sent.error().detail;
        if (!nt::waitFor([&] { return reply.has_value(); }, 10000)) return "No reply";
        return *reply;
    }

    nt::ScopedEnv idle{"MZT_HISTORY_IDLE_CLOSE_MS", "50"};
    nt::TempDir directory;
    std::optional<HistoryPath> path;
    std::filesystem::path file;
    std::unique_ptr<DomainCoordinator> owner;
};

}

class HistoryReopenBesideReaderTest final {
public:
    NT_SUITE(HistoryReopenBesideReaderTest)
        NT_CASE(idleWriterReopensWhileASnapshotIsHeld)
        NT_CASE(snapshotStaysPinnedAcrossTheReopenedWriter)
        NT_CASE(eventThatCouldNotOpenTheStoreIsNotWrittenLater)
    NT_END_SUITE()

    // Without a writable WAL index the listen is refused, and so is every
    // write until the writer next closes.
    void idleWriterReopensWhileASnapshotIsHeld()
    {
        Fixture fixture;
        NT_VERIFY(fixture.closesIdle());
        {
            const auto snapshot = HistoryStore::open(*fixture.path);
            NT_VERIFY2(snapshot.has_value(), snapshot ? "" : snapshot.error().detail);
            NT_COMPARE(fixture.listen(), std::string());
        }
        NT_COMPARE(fixture.event(), std::string());
        NT_VERIFY(fixture.closesIdle());

        const auto stored = HistoryStore::open(*fixture.path);
        NT_VERIFY2(stored.has_value(), stored ? "" : stored.error().detail);
        NT_COMPARE(stored->nativeListenCount().value_or(0), std::uint64_t{1});
        NT_COMPARE(stored->recentRuntimeRecords("play-event/1", 10)->size(), std::size_t{1});
    }

    void snapshotStaysPinnedAcrossTheReopenedWriter()
    {
        Fixture fixture;
        NT_COMPARE(fixture.listen(), std::string());
        NT_VERIFY(fixture.closesIdle());
        const auto pinned = HistoryStore::open(*fixture.path);
        NT_VERIFY2(pinned.has_value(), pinned ? "" : pinned.error().detail);
        NT_COMPARE(pinned->nativeListenCount().value_or(0), std::uint64_t{1});
        NT_COMPARE(fixture.listen(), std::string());
        NT_COMPARE(pinned->nativeListenCount().value_or(0), std::uint64_t{1});
        const auto current = HistoryStore::open(*fixture.path);
        NT_VERIFY2(current.has_value(), current ? "" : current.error().detail);
        NT_COMPARE(current->nativeListenCount().value_or(0), std::uint64_t{2});
    }

    // An event is over once its task has run, so nothing behind the flush may
    // still write it.
    void eventThatCouldNotOpenTheStoreIsNotWrittenLater()
    {
        Fixture fixture;
        NT_COMPARE(fixture.event(), std::string());
        NT_VERIFY(fixture.closesIdle());
        std::optional<std::string> first, second;
        std::optional<bool> flushed;
        const auto send = [&](std::optional<std::string> &reply) {
            return fixture.owner->submit(fixture.owner->aliveToken(),
                HistoryRuntimeRecord{muzaiten::musicdata::TypeId::mint("evidence").format(), "play-event/1", "{}"},
                [&reply](CoreResult<void> result) { reply.emplace(result ? "saved" : "refused"); }).has_value();
        };
        std::filesystem::permissions(fixture.file, std::filesystem::perms::none);
        const bool sent = send(first);
        // The worker tries to open the store while this thread takes no replies.
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::filesystem::permissions(fixture.file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
        NT_VERIFY(sent);
        fixture.owner->flush(fixture.owner->aliveToken(), [&](bool ok) { flushed = ok; });
        NT_VERIFY(send(second));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        NT_VERIFY(nt::waitFor([&] { return first && second && flushed; }, 10000));
        NT_COMPARE(*first, std::string("refused"));
        NT_COMPARE(*second, std::string("saved"));
        const auto stored = HistoryStore::open(*fixture.path);
        NT_VERIFY2(stored.has_value(), stored ? "" : stored.error().detail);
        NT_COMPARE(stored->recentRuntimeRecords("play-event/1", 10)->size(), std::size_t{2});
    }
};

NT_MAIN(HistoryReopenBesideReaderTest)
