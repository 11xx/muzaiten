#include "NativeTest.h"
#include "db/SqlUtil.h"

#include <string>

class SqlUtilTest final {
public:
    NT_SUITE(SqlUtilTest)
        NT_CASE(nestedSavepointCommitStillRollsBackWithOuter)
        NT_DATA_CASE(likeEscaped)
    NT_END_SUITE()

    void nestedSavepointCommitStillRollsBackWithOuter()
    {
        auto opened = muzaiten::native::SqliteDb::openMemory();
        NT_VERIFY(opened.has_value());
        auto &db = *opened;
        std::string error;
        {
            SqlUtil::Savepoint outer(db, &error);
            NT_VERIFY(outer.active());
            NT_VERIFY(SqlUtil::exec(db, "CREATE TABLE probe(value INTEGER)"));
            SqlUtil::Savepoint inner(db, &error);
            NT_VERIFY(inner.active());
            NT_VERIFY(SqlUtil::exec(db, "INSERT INTO probe VALUES(1)"));
            NT_VERIFY(inner.commit());
        }
        NT_VERIFY(!db.hasTable("probe"));
    }

    void likeEscaped_data();
    void likeEscaped();
};

void SqlUtilTest::likeEscaped_data()
{
    nt::addRow("backslash", std::string("a\\b"), std::string("a\\\\b"));
    nt::addRow("percent", std::string("a%b"), std::string("a\\%b"));
    nt::addRow("underscore", std::string("a_b"), std::string("a\\_b"));
    nt::addRow("plain", std::string("plain"), std::string("plain"));
}

void SqlUtilTest::likeEscaped()
{
    const auto &[input, expected] = nt::fetch<std::string, std::string>();

    NT_COMPARE(SqlUtil::likeEscaped(input), expected);
}

NT_MAIN(SqlUtilTest)
