#include "db/SqlUtilQt.h"

#include <QTest>

class SqlUtilTest : public QObject {
    Q_OBJECT

private slots:
    void nestedSavepointCommitStillRollsBackWithOuter()
    {
        auto opened = muzaiten::native::SqliteDb::openMemory();
        QVERIFY(opened.has_value());
        auto &db = *opened;
        QString error;
        {
            SqlUtil::SavepointQt outer(db, &error);
            QVERIFY(outer.active());
            QVERIFY(SqlUtil::exec(db, "CREATE TABLE probe(value INTEGER)"));
            SqlUtil::SavepointQt inner(db, &error);
            QVERIFY(inner.active());
            QVERIFY(SqlUtil::exec(db, "INSERT INTO probe VALUES(1)"));
            QVERIFY(inner.commit());
        }
        QVERIFY(!db.hasTable("probe"));
    }
    void likeEscaped_data();
    void likeEscaped();
};

void SqlUtilTest::likeEscaped_data()
{
    QTest::addColumn<QString>("input");
    QTest::addColumn<QString>("expected");

    QTest::newRow("backslash") << QStringLiteral("a\\b") << QStringLiteral("a\\\\b");
    QTest::newRow("percent") << QStringLiteral("a%b") << QStringLiteral("a\\%b");
    QTest::newRow("underscore") << QStringLiteral("a_b") << QStringLiteral("a\\_b");
    QTest::newRow("plain") << QStringLiteral("plain") << QStringLiteral("plain");
}

void SqlUtilTest::likeEscaped()
{
    QFETCH(QString, input);
    QFETCH(QString, expected);

    QCOMPARE(SqlUtil::likeEscaped(input), expected);
}

QTEST_GUILESS_MAIN(SqlUtilTest)

#include "test_sql_util.moc"
