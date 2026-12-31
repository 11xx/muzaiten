#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "db/StoreSnapshot.h"
#include "native/SqliteDb.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <latch>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using muzaiten::native::SqliteDb;
using namespace std::chrono_literals;

class StoreSnapshotTest {
public:
    NT_SUITE(StoreSnapshotTest)
        NT_CASE(waitsForAWriteThatHasReachedOneStoreOnly)
        NT_CASE(neverSplitsWritesOfABusyWriter)
        NT_CASE(writersContinueWhilePagesAreCopied)
        NT_CASE(refusesAnExistingDestination)
        NT_CASE(removesCopiesAfterCancelAndDamage)
    NT_END_SUITE()

    // The writer commits the first store, pauses, then commits the second.
    void waitsForAWriteThatHasReachedOneStoreOnly()
    {
        const auto live = stores("paused", 10);
        std::latch halfway(1);
        std::thread writer([&] {
            auto first = open(live[0]);
            auto second = open(live[1]);
            exec(first, "BEGIN IMMEDIATE; INSERT INTO t(body) VALUES('new')");
            exec(second, "BEGIN IMMEDIATE; INSERT INTO t(body) VALUES('new')");
            exec(first, "COMMIT");
            halfway.count_down();
            std::this_thread::sleep_for(200ms);
            exec(second, "COMMIT");
        });
        halfway.wait();
        const auto copies = plan(live, "paused-copy");
        const auto result = StoreSnapshot::copyTogether(copies);
        writer.join();
        NT_VERIFY2(result.has_value(), result ? "" : result.error().c_str());
        NT_COMPARE(rows(copies[0].destination), rows(copies[1].destination));
        NT_COMPARE(rows(copies[0].destination), 11);
    }

    void neverSplitsWritesOfABusyWriter()
    {
        const auto live = stores("busy", 2000);
        std::atomic_bool stop = false;
        std::jthread writer([&] {
            auto first = open(live[0]);
            auto second = open(live[1]);
            while (!stop) {
                exec(first, "BEGIN IMMEDIATE; INSERT INTO t(body) VALUES('x')");
                exec(second, "BEGIN IMMEDIATE; INSERT INTO t(body) VALUES('x')");
                exec(first, "COMMIT");
                exec(second, "COMMIT");
            }
        });
        for (int round = 0; round < 25; ++round) {
            const auto copies = plan(live, "busy-copy-" + std::to_string(round));
            const auto result = StoreSnapshot::copyTogether(copies);
            stop = stop || !result.has_value();
            NT_VERIFY2(result.has_value(), result ? "" : result.error().c_str());
            const auto first = rows(copies[0].destination);
            const auto second = rows(copies[1].destination);
            if (first != second) stop = true;
            NT_COMPARE(first, second);
        }
        stop = true;
    }

    void writersContinueWhilePagesAreCopied()
    {
        const auto live = stores("continue", 20000);
        auto first = open(live[0]);
        int writes = 0;
        StoreSnapshot::Options options;
        options.cancelled = [&] {
            exec(first, "INSERT INTO t(body) VALUES('during')");
            ++writes;
            return false;
        };
        const auto copies = plan(live, "continue-copy");
        const auto result = StoreSnapshot::copyTogether(copies, options);
        NT_VERIFY2(result.has_value(), result ? "" : result.error().c_str());
        NT_VERIFY(writes > 2);
        NT_COMPARE(rows(copies[0].destination), 20000);
        NT_COMPARE(rows(live[0]), 20000 + writes);
        for (const auto *suffix : {"-wal", "-shm", "-journal"})
            NT_VERIFY(!fs::exists(copies[0].destination.string() + suffix));
        NT_VERIFY(StoreSnapshot::check(copies[0].destination).has_value());
    }

    void refusesAnExistingDestination()
    {
        const auto live = stores("existing", 5);
        const auto copies = plan(live, "existing-copy");
        std::ofstream(copies[1].destination) << "keep";
        NT_VERIFY(!StoreSnapshot::copyTogether(copies).has_value());
        NT_VERIFY(!fs::exists(copies[0].destination));
        NT_COMPARE(fs::file_size(copies[1].destination), std::uintmax_t{4});
    }

    void removesCopiesAfterCancelAndDamage()
    {
        const auto live = stores("cancel", 20000);
        const auto copies = plan(live, "cancel-copy");
        int polls = 0;
        StoreSnapshot::Options options;
        options.cancelled = [&] { return ++polls > 2; };
        NT_VERIFY(!StoreSnapshot::copyTogether(copies, options).has_value());
        NT_VERIFY(!fs::exists(copies[0].destination));

        // Overwrite pages in the middle of a closed store.
        std::fstream damaged(live[1], std::ios::in | std::ios::out | std::ios::binary);
        damaged.seekp(static_cast<std::streamoff>(fs::file_size(live[1]) / 2));
        damaged << std::string(16384, '\x5a');
        damaged.close();
        const auto result = StoreSnapshot::copyTogether(copies);
        NT_VERIFY(!result.has_value());
        NT_VERIFY(!fs::exists(copies[0].destination));
        NT_VERIFY(!fs::exists(copies[1].destination));
    }

private:
    static SqliteDb open(const fs::path &path)
    {
        auto db = SqliteDb::open(path);
        NT_VERIFY2(db.has_value(), db ? "" : db.error().c_str());
        return std::move(*db);
    }

    static void exec(SqliteDb &db, std::string_view sql)
    {
        const auto done = db.exec(sql);
        NT_VERIFY2(done.has_value(), done ? "" : done.error().c_str());
    }

    static std::int64_t rows(const fs::path &path)
    {
        muzaiten::native::SqliteOpenOptions options;
        options.readOnly = true;
        auto db = SqliteDb::open(path, options);
        NT_VERIFY2(db.has_value(), db ? "" : db.error().c_str());
        auto count = db->prepare("SELECT COUNT(*) FROM t");
        NT_VERIFY(count.has_value());
        NT_VERIFY(*count->step());
        return count->columnInt64(0);
    }

    std::vector<fs::path> stores(const std::string &name, int count) const
    {
        std::vector<fs::path> live;
        for (const auto *store : {"-first.sqlite", "-second.sqlite"}) {
            live.push_back(m_temp.filePath(name + store));
            auto db = open(live.back());
            exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, body TEXT)");
            exec(db, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < " + std::to_string(count)
                + ") INSERT INTO t(body) SELECT hex(randomblob(60)) FROM n");
        }
        return live;
    }

    std::vector<StoreSnapshot::Copy> plan(const std::vector<fs::path> &live, const std::string &name) const
    {
        std::vector<StoreSnapshot::Copy> copies;
        for (std::size_t i = 0; i < live.size(); ++i)
            copies.push_back({live[i], m_temp.filePath(name + std::to_string(i) + ".sqlite")});
        return copies;
    }

    nt::TempDir m_temp{"store-snapshot-"};
};

NT_MAIN(StoreSnapshotTest)
