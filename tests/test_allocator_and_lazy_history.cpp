#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/Cbor.h"
#include "musicdata/TypeId.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class StoreFixtureFile {
public:
    static StoreFile make(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

std::string canonicalPathString(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    return ec ? std::string{} : canon.string();
}

int countOpenFdsMatching(std::string_view canonicalPath)
{
    int count = 0;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        std::error_code linkEc;
        const auto target = std::filesystem::read_symlink(entry.path(), linkEc);
        if (!linkEc && target.string() == canonicalPath) {
            ++count;
        }
    }
    return count;
}

bool mapsContainPath(std::string_view canonicalPath)
{
    std::ifstream maps("/proc/self/maps");
    if (!maps) {
        return false;
    }
    std::string line;
    while (std::getline(maps, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.ends_with(canonicalPath)
            && (line.size() == canonicalPath.size()
                || line[line.size() - canonicalPath.size() - 1] == ' ')) {
            return true;
        }
    }
    return false;
}

} // namespace

class AllocatorAndLazyHistoryTest final {
public:
    NT_SUITE(AllocatorAndLazyHistoryTest)
        NT_CASE(allocatorConfiguredAndReclaims)
        NT_CASE(scrobbleDeliveryIsolatesSiblingTransactions)
        NT_CASE(historyStoreNoMmapAndLazyIdleCloseReopen)
    NT_END_SUITE()

    void allocatorConfiguredAndReclaims()
    {
        muzaiten::AllocatorTuning::configureProcess();
#if defined(MUZAITEN_HAVE_MIMALLOC)
        NT_COMPARE(muzaiten::AllocatorTuning::activeAllocatorName(), std::string_view("mimalloc"));
#elif defined(MUZAITEN_HAVE_JEMALLOC)
        NT_COMPARE(muzaiten::AllocatorTuning::activeAllocatorName(), std::string_view("jemalloc"));
#else
        NT_COMPARE(muzaiten::AllocatorTuning::activeAllocatorName(), std::string_view("system"));
#endif
        std::vector<std::string> chunks;
        chunks.reserve(64);
        for (int i = 0; i < 64; ++i) {
            chunks.emplace_back(256 * 1024, static_cast<char>(i));
        }
        chunks.clear();
        chunks.shrink_to_fit();
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    }

    void scrobbleDeliveryIsolatesSiblingTransactions()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        const auto dbPath = temp.filePath("scrobble-delivery.sqlite");
        const auto dbPath2 = temp.filePath("scrobble-delivery-other.sqlite");
        const StoreFile file = StoreFixtureFile::make(dbPath.string());
        const StoreFile file2 = StoreFixtureFile::make(dbPath2.string());
        std::string canonical;
        {
            ScrobbleDeliveryStore first({file, "gen-a", false});
            NT_VERIFY2(first.isOpen(), first.lastError());
            canonical = canonicalPathString(dbPath);
            NT_COMPARE(countOpenFdsMatching(canonical), 1);

            ScrobbleDeliveryStore second({file, "gen-b", false});
            NT_VERIFY2(second.isOpen(), second.lastError());
            ScrobbleDeliveryStore third({file, std::string(ScrobbleDeliveryStore::legacyGeneration), true});
            NT_VERIFY2(third.isOpen(), third.lastError());

            // Sibling stores pointing at the same file on the same thread must
            // hold isolated SQLite transactions: a readUnsentBatch (BEGIN DEFERRED
            // + ROLLBACK) on `second` must neither collide with nor roll back an
            // open BEGIN IMMEDIATE write transaction on `first`.
            NT_VERIFY2(first.beginBatch(), first.lastError());
            NT_VERIFY2(first.setMetaValue("k", "va"), first.lastError());
            const auto unsent = second.readUnsentBatch(ListenHistoryStore::ListenBrainz, 10);
            NT_VERIFY2(unsent.has_value(), unsent ? "" : unsent.error());
            NT_VERIFY2(first.commitBatch(), first.lastError());

            NT_VERIFY(second.setMetaValue("k", "vb"));
            NT_COMPARE(first.metaValue("k"), std::string("va"));
            NT_COMPARE(second.metaValue("k"), std::string("vb"));
            first.releaseCacheMemory();

            // Heap allocation/reuse churn must never collide connection names
            // or evict a live handle for another path.
            for (int i = 0; i < 16; ++i) {
                auto ephemeralA = std::make_unique<ScrobbleDeliveryStore>(
                    ScrobbleDeliveryPath{file, "gen-churn-a", false});
                NT_VERIFY(ephemeralA->isOpen());
                ephemeralA.reset();
                auto ephemeralB = std::make_unique<ScrobbleDeliveryStore>(
                    ScrobbleDeliveryPath{file2, "gen-churn-b", false});
                NT_VERIFY(ephemeralB->isOpen());
                NT_VERIFY(ephemeralB->setMetaValue("churn", std::to_string(i)));
                NT_COMPARE(first.metaValue("k"), std::string("va"));
            }
        }
        NT_COMPARE(countOpenFdsMatching(canonical), 0);
    }

    void historyStoreNoMmapAndLazyIdleCloseReopen()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        nt::ScopedEnv idleEnv("MZT_HISTORY_IDLE_CLOSE_MS", "60");

        using namespace muzaiten::domain;
        AppPaths::Profile profile;
        profile.root = temp.pathString();
        profile.data = temp.filePathString("data");
        profile.state = temp.filePathString("state");
        profile.cache = temp.filePathString("cache");
        profile.config = temp.filePathString("config");
        NT_VERIFY(temp.mkpath("data"));
        NT_VERIFY(temp.mkpath("state"));
        NT_VERIFY(temp.mkpath("cache"));
        NT_VERIFY(temp.mkpath("config"));

        const auto generation = GenerationId::mint();
        const auto historyPath = HistoryPath::checked(profile, generation);
        NT_VERIFY2(historyPath.has_value(), historyPath ? "" : historyPath.error().detail);

        bool ready = false;
        bool ok = false;
        DomainCoordinator coordinator(*historyPath, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        bool closed = false;
        const auto closeCoordinator = nt::makeScopeGuard([&] {
            if (!closed) {
                coordinator.close([&] { closed = true; });
                (void)nt::waitFor([&] { return closed; }, 10000);
            }
        });
        NT_VERIFY(nt::waitFor([&] { return ready; }, 10000));
        NT_VERIFY(ok);

        const auto historyFile = std::filesystem::path(profile.data) / "generations" / generation.text() / "history.sqlite";
        const std::string canonicalHistory = canonicalPathString(historyFile);
        NT_VERIFY(!canonicalHistory.empty());
        NT_VERIFY2(!mapsContainPath(canonicalHistory), "history.sqlite should not be memory-mapped");

        // After idle timeout, the History writer lane closes history.sqlite cleanly.
        NT_VERIFY(nt::waitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        // Subsequent History write lazily reopens history.sqlite and succeeds.
        HistoryRuntimeRecord event{
            muzaiten::musicdata::TypeId::mint("play").format(),
            "play-event/1",
            std::string("{\"path\":\"/synthetic/a.flac\",\"outcome\":\"finished\",\"started\":1700000000,\"played_ms\":180000,\"duration_ms\":180000}")
        };
        bool wrote = false;
        bool writeOk = false;
        std::string writeErr;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(event), [&](CoreResult<void> res) {
            wrote = true;
            writeOk = res.has_value();
            if (!res) {
                writeErr = res.error().detail;
            }
        });
        NT_VERIFY(req.has_value());
        NT_VERIFY(nt::waitFor([&] { return wrote; }, 10000));
        NT_VERIFY2(writeOk, writeErr);
        NT_VERIFY(!mapsContainPath(canonicalHistory));

        // And closes idle again after the write settles.
        NT_VERIFY(nt::waitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        // ListenCommand (scrobble + native listen history) must also lazily reopen
        // HistoryStore after idle-close AND after explicit releaseIdleMemory().
        const auto submitListenAfterClose = [&](const char *title) {
            using namespace muzaiten::musicdata;
            Value::Map at;
            at.emplace_back(Value{std::string("anchor")}, Value{std::string("start")});
            at.emplace_back(Value{std::string("precision")}, Value{std::string("second")});
            at.emplace_back(Value{std::string("utc")}, Value{static_cast<std::uint64_t>(1700000123000ULL)});
            Value::Map display;
            display.emplace_back(Value{std::string("artist")}, Value{std::string("Test Artist")});
            display.emplace_back(Value{std::string("duration_ms")}, Value{static_cast<std::uint64_t>(180000ULL)});
            display.emplace_back(Value{std::string("title")}, Value{std::string(title)});
            ListenCommand listen;
            listen.id = TypeId::mint("listen").format();
            listen.at = encodeRecord(Value{std::move(at)});
            listen.display = encodeRecord(Value{std::move(display)});
            listen.snapshot = "{\"title\":\"Lazy Listen\",\"artist\":\"Test Artist\",\"durationMs\":180000}";
            bool done = false;
            bool okListen = false;
            std::string errListen;
            auto reqListen = coordinator.submit(coordinator.aliveToken(), std::move(listen), [&](CoreResult<NativeListenOutcome> res) {
                done = true;
                okListen = res.has_value();
                if (!res) {
                    errListen = res.error().detail;
                }
            });
            NT_VERIFY(reqListen.has_value());
            NT_VERIFY(nt::waitFor([&] { return done; }, 10000));
            NT_VERIFY2(okListen, errListen);
        };
        submitListenAfterClose("After Idle Timeout");
        NT_VERIFY(nt::waitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));
        coordinator.releaseIdleMemory();
        submitListenAfterClose("After Release Idle Memory");
        NT_VERIFY(nt::waitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        coordinator.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 10000));
        NT_COMPARE(countOpenFdsMatching(canonicalHistory), 0);
    }
};

NT_MAIN(AllocatorAndLazyHistoryTest)
