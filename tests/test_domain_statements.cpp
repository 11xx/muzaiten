// Queries on the domain stores share prepared statements. Reuse must show in
// the number of prepared statements and nowhere else.

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "domain/CoreSql.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <sqlite3.h>

using namespace muzaiten::domain;
using detail::Database;
using detail::Query;
using detail::RowId;
using detail::Transaction;
using detail::write;

namespace {

int prepared(const Database &db)
{
    int count = 0;
    for (auto *next = sqlite3_next_stmt(db.get(), nullptr); next; next = sqlite3_next_stmt(db.get(), next)) ++count;
    return count;
}

// Counts how often the program text of any statement was compiled.
int compiled(const Database &db)
{
    int count = 0;
    for (auto *next = sqlite3_next_stmt(db.get(), nullptr); next; next = sqlite3_next_stmt(db.get(), next))
        count += 1 + sqlite3_stmt_status(next, SQLITE_STMTSTATUS_REPREPARE, 0);
    return count;
}

bool anyBusy(const Database &db)
{
    for (auto *next = sqlite3_next_stmt(db.get(), nullptr); next; next = sqlite3_next_stmt(db.get(), next))
        if (sqlite3_stmt_busy(next)) return true;
    return false;
}

RowId one(const Database &db, std::string_view sql)
{
    Query row(db, sql);
    return row.next() ? row.integer(0) : -1;
}

Database songs()
{
    Database db;
    db.exec("CREATE TABLE song(id INTEGER PRIMARY KEY, title TEXT UNIQUE, plays INTEGER)");
    for (RowId id = 1; id <= 20; ++id)
        write(db, "INSERT INTO song VALUES(?1,?2,?3)", id, "song " + std::to_string(id), id * 10);
    return db;
}

}

class DomainStatementsTest {
public:
    NT_SUITE(DomainStatementsTest)
        NT_CASE(sameTextIsPreparedOnce)
        NT_CASE(nestedQueriesKeepTheirPlace)
        NT_CASE(valuesDoNotReachTheNextQuery)
        NT_CASE(failedTransactionLeavesNothingBehind)
        NT_CASE(schemaChangeIsSeen)
        NT_CASE(detachedStoreIsNotReadAgain)
        NT_CASE(idleStatementsAreBounded)
        NT_CASE(closeReleasesTheFile)
    NT_END_SUITE()

    void sameTextIsPreparedOnce()
    {
        const auto db = songs();
        const auto before = compiled(db);
        for (RowId limit = 1; limit <= 20; ++limit) {
            Query rows(db, "SELECT id FROM song WHERE plays>?1 ORDER BY id LIMIT ?2", RowId(0), limit);
            RowId seen = 0;
            while (rows.next()) ++seen;
            NT_COMPARE(seen, limit);
        }
        NT_COMPARE(compiled(db) - before, 1);
    }

    void nestedQueriesKeepTheirPlace()
    {
        const auto db = songs();
        constexpr std::string_view sql = "SELECT id FROM song WHERE id>?1 ORDER BY id";
        for (int round = 0; round < 2; ++round) {
            Query outer(db, sql, RowId(17));
            RowId sum = 0;
            while (outer.next()) {
                Query inner(db, sql, outer.integer(0));
                while (inner.next()) sum += outer.integer(0) * 100 + inner.integer(0);
            }
            NT_COMPARE(sum, RowId(1819 + 1820 + 1920));
        }
    }

    void valuesDoNotReachTheNextQuery()
    {
        const auto db = songs();
        constexpr std::string_view sql = "SELECT ?1 IS NULL";
        {
            Query held(db, sql, std::string_view("kept"));
            NT_VERIFY(held.next());
            NT_COMPARE(held.integer(0), RowId(0));
        }
        NT_COMPARE(one(db, sql), RowId(1));
    }

    void failedTransactionLeavesNothingBehind()
    {
        const auto db = songs();
        constexpr std::string_view insert = "INSERT INTO song VALUES(?1,?2,0)";
        bool failed = false;
        try {
            Transaction tx(db);
            write(db, insert, RowId(21), std::string_view("new"));
            Query open(db, "SELECT id FROM song");
            NT_VERIFY(open.next());
            write(db, insert, RowId(22), std::string_view("song 1"));
            tx.commit();
        } catch (const detail::Failure &) {
            failed = true;
        }
        NT_VERIFY(failed);
        NT_VERIFY(!anyBusy(db));
        NT_COMPARE(one(db, "SELECT count(*) FROM song"), RowId(20));

        Transaction tx(db);
        write(db, insert, RowId(21), std::string_view("new"));
        tx.commit();
        NT_COMPARE(one(db, "SELECT count(*) FROM song"), RowId(21));
    }

    void schemaChangeIsSeen()
    {
        const auto db = songs();
        constexpr std::string_view sql = "SELECT * FROM song WHERE id=?1";
        { Query row(db, sql, RowId(1)); NT_VERIFY(row.next()); NT_COMPARE(row.integer(2), RowId(10)); }
        db.exec("ALTER TABLE song ADD COLUMN rating INTEGER DEFAULT 7");
        { Query row(db, sql, RowId(1)); NT_VERIFY(row.next()); NT_COMPARE(row.integer(3), RowId(7)); }
        db.exec("DROP TABLE song; CREATE TABLE song(rating INTEGER, id INTEGER); INSERT INTO song VALUES(3,1)");
        { Query row(db, sql, RowId(1)); NT_VERIFY(row.next()); NT_COMPARE(row.integer(0), RowId(3)); }
    }

    void detachedStoreIsNotReadAgain()
    {
        const auto db = songs();
        constexpr std::string_view sql = "SELECT count(*) FROM other.song";
        db.exec("ATTACH ':memory:' AS other; CREATE TABLE other.song(id INTEGER); INSERT INTO other.song VALUES(1)");
        NT_COMPARE(one(db, sql), RowId(1));
        db.exec("DETACH other");
        bool refused = false;
        try {
            (void)one(db, sql);
        } catch (const detail::Failure &) {
            refused = true;
        }
        NT_VERIFY(refused);
        db.exec("ATTACH ':memory:' AS other; CREATE TABLE other.song(title TEXT)");
        NT_COMPARE(one(db, sql), RowId(0));
    }

    void idleStatementsAreBounded()
    {
        const auto db = songs();
        constexpr std::string_view often = "SELECT plays FROM song WHERE id=1";
        (void)one(db, often);
        for (int i = 0; i < 1000; ++i) {
            NT_COMPARE(one(db, "SELECT " + std::to_string(i)), RowId(i));
            // A statement in regular use is not the one to go.
            if (i % 50 == 0) NT_COMPARE(one(db, often), RowId(10));
        }
        NT_VERIFY(prepared(db) <= 128);
        const auto before = prepared(db);
        (void)one(db, often);
        NT_COMPARE(prepared(db), before);
        db.shrinkMemory();
        NT_COMPARE(prepared(db), 0);
    }

    void closeReleasesTheFile()
    {
        nt::TempDir area("domain-statements-");
        const auto file = area.filePath("store.sqlite");
        NT_VERIFY(nt::writeFile(file, std::string{}));
        Database db(file, true);
        db.exec("PRAGMA journal_mode=WAL; CREATE TABLE song(id INTEGER)");
        for (RowId id = 0; id < 3; ++id) write(db, "INSERT INTO song VALUES(?1)", id);
        NT_VERIFY(std::filesystem::exists(area.filePath("store.sqlite-wal")));
        db.close();
        NT_VERIFY(!std::filesystem::exists(area.filePath("store.sqlite-wal")));
    }
};

NT_MAIN(DomainStatementsTest)
