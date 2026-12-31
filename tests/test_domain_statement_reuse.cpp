#include "NativeTest.h"
#include "domain/CoreSql.h"

#include <string>

using namespace muzaiten::domain;
using namespace muzaiten::domain::detail;

namespace {

int openStatements(const Database &db)
{
    int count = 0;
    for (auto *held = sqlite3_next_stmt(db.get(), nullptr); held; held = sqlite3_next_stmt(db.get(), held)) ++count;
    return count;
}

int compiled(const Database &db, std::string_view sql)
{
    int count = 0;
    for (auto *held = sqlite3_next_stmt(db.get(), nullptr); held; held = sqlite3_next_stmt(db.get(), held))
        count += sqlite3_sql(held) == sql;
    return count;
}

}

class StatementReuseTest {
public:
    NT_SUITE(StatementReuseTest)
        NT_CASE(repeatedTextCompilesOnce)
        NT_CASE(aBoundLimitDoesNotCompileAgain)
        NT_CASE(nestedQueriesWithEqualTextStaySeparate)
        NT_CASE(aReusedStatementHoldsNoEarlierValues)
        NT_CASE(aFailedStatementDoesNotPoisonTheNext)
        NT_CASE(schemaChangesAndDetachReachReusedStatements)
        NT_CASE(anUnfinishedReadReleasesItsTransaction)
        NT_CASE(pragmasAreCompiledEachTime)
        NT_CASE(idleStatementsAreBounded)
        NT_CASE(aQueryMayOutliveItsConnection)
    NT_END_SUITE()

    void repeatedTextCompilesOnce()
    {
        const Database db;
        db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT)");
        constexpr std::string_view insert = "INSERT INTO t(name) VALUES(?1)";
        for (int i = 0; i < 100; ++i) write(db, insert, std::to_string(i));
        NT_COMPARE(compiled(db, insert), 1);
        NT_COMPARE(pragma(db, "SELECT count(DISTINCT name) FROM t"), RowId(100));
    }

    void aBoundLimitDoesNotCompileAgain()
    {
        const Database db;
        db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); INSERT INTO t VALUES(1),(2),(3)");
        constexpr std::string_view sql = "SELECT id FROM t ORDER BY id LIMIT ?1";
        for (RowId limit = 1; limit <= 3; ++limit) {
            Query rows(db, sql, limit);
            RowId seen = 0;
            while (rows.next()) ++seen;
            NT_COMPARE(seen, limit);
        }
        int again = 0;
        for (auto *held = sqlite3_next_stmt(db.get(), nullptr); held; held = sqlite3_next_stmt(db.get(), held))
            again += sqlite3_stmt_status(held, SQLITE_STMTSTATUS_REPREPARE, 0);
        NT_COMPARE(again, 0);
    }

    void nestedQueriesWithEqualTextStaySeparate()
    {
        const Database db;
        db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); INSERT INTO t VALUES(1),(2),(3)");
        constexpr std::string_view sql = "SELECT id FROM t WHERE id>=?1 ORDER BY id";
        for (int round = 0; round < 2; ++round) {
            Query outer(db, sql, RowId(1));
            RowId expected = 1;
            while (outer.next()) {
                Query inner(db, sql, RowId(3));
                NT_VERIFY(inner.next());
                NT_COMPARE(inner.integer(0), RowId(3));
                NT_COMPARE(outer.integer(0), expected++);
            }
            NT_COMPARE(expected, RowId(4));
        }
        NT_COMPARE(compiled(db, sql), 2);
    }

    void aReusedStatementHoldsNoEarlierValues()
    {
        const Database db;
        constexpr std::string_view sql = "SELECT ?1 IS NULL";
        {
            Query bound(db, sql, std::string_view("kept"));
            NT_VERIFY(bound.next());
            NT_COMPARE(bound.integer(0), RowId(0));
        }
        Query unbound(db, sql);
        NT_VERIFY(unbound.next());
        NT_COMPARE(unbound.integer(0), RowId(1));
    }

    void aFailedStatementDoesNotPoisonTheNext()
    {
        const Database db;
        db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY)");
        constexpr std::string_view sql = "INSERT INTO t VALUES(?1)";
        write(db, sql, RowId(1));
        const auto refused = storeResult([&] { write(db, sql, RowId(1)); });
        NT_VERIFY(!refused.has_value());
        NT_COMPARE(refused.error().sqliteResult, SQLITE_CONSTRAINT_PRIMARYKEY);
        write(db, sql, RowId(2));
        NT_COMPARE(pragma(db, "SELECT count(*) FROM t"), RowId(2));
    }

    void schemaChangesAndDetachReachReusedStatements()
    {
        const Database db;
        db.exec("ATTACH ':memory:' AS other; CREATE TABLE other.t(a); INSERT INTO other.t VALUES(1)");
        constexpr std::string_view sql = "SELECT * FROM other.t";
        NT_COMPARE(pragma(db, "SELECT * FROM other.t"), RowId(1));
        db.exec("ALTER TABLE other.t ADD COLUMN b DEFAULT 7");
        {
            Query widened(db, sql);
            NT_VERIFY(widened.next());
            NT_COMPARE(widened.integer(1), RowId(7));
        }
        db.exec("DETACH other");
        NT_VERIFY(!storeResult([&] { Query(db, sql).next(); }).has_value());
    }

    void anUnfinishedReadReleasesItsTransaction()
    {
        const Database db;
        db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); INSERT INTO t VALUES(1),(2)");
        NT_VERIFY(Query(db, "SELECT id FROM t").next());
        NT_COMPARE(sqlite3_txn_state(db.get(), "main"), SQLITE_TXN_NONE);
        db.exec("DROP TABLE t");
    }

    void pragmasAreCompiledEachTime()
    {
        const Database db;
        const int before = openStatements(db);
        pragma(db, "PRAGMA user_version");
        NT_COMPARE(openStatements(db), before);
    }

    void idleStatementsAreBounded()
    {
        Database db;
        for (std::size_t i = 0; i < StatementCache::maxIdle * 2; ++i)
            (void)Query(db, "SELECT " + std::to_string(i)).next();
        NT_COMPARE(openStatements(db), int(StatementCache::maxIdle));
        NT_COMPARE(compiled(db, "SELECT 0"), 0);
        NT_COMPARE(compiled(db, "SELECT " + std::to_string(StatementCache::maxIdle * 2 - 1)), 1);
        db.shrinkMemory();
        NT_COMPARE(openStatements(db), 0);
    }

    void aQueryMayOutliveItsConnection()
    {
        Database db;
        Query held(db, "SELECT 1");
        NT_VERIFY(held.next());
        db.close();
    }
};

NT_MAIN(StatementReuseTest)
