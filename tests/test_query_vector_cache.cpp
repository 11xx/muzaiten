#include "features/QueryVectorCache.h"

#include <QTemporaryDir>
#include <QtTest>

namespace {

QueryVectorCache::Identity identity()
{
    return {"clap", "laion-clap-music-audioset",
            "fae3e9c0", "clap-htsat-base-audio-window-v1", 4};
}

std::vector<float> sampleVector()
{
    return {0.5F, -0.25F, 0.125F, 0.8125F};
}

} // namespace

class TestQueryVectorCache : public QObject
{
    Q_OBJECT

private slots:
    void missThenStoreThenHit();
    void normalizesWhitespace();
    void rejectsIdentityMismatch();
    void rejectsWrongDimension();
    void survivesReopen();
};

void TestQueryVectorCache::missThenStoreThenHit()
{
    QTemporaryDir dir;
    QueryVectorCache cache(dir.filePath(QStringLiteral("q.sqlite")).toStdString());
    QVERIFY(cache.isOpen());

    QVERIFY(cache.lookup(identity(), "melancholic shoegaze").empty());
    QVERIFY(cache.store(identity(), "melancholic shoegaze", sampleVector()));
    QCOMPARE(cache.lookup(identity(), "melancholic shoegaze"), sampleVector());
}

void TestQueryVectorCache::normalizesWhitespace()
{
    QTemporaryDir dir;
    QueryVectorCache cache(dir.filePath(QStringLiteral("q.sqlite")).toStdString());
    QVERIFY(cache.store(identity(), "  piano   jazz  ", sampleVector()));
    QCOMPARE(cache.lookup(identity(), "piano jazz"), sampleVector());
}

void TestQueryVectorCache::rejectsIdentityMismatch()
{
    QTemporaryDir dir;
    QueryVectorCache cache(dir.filePath(QStringLiteral("q.sqlite")).toStdString());
    QVERIFY(cache.store(identity(), "dark ambient", sampleVector()));

    QueryVectorCache::Identity revised = identity();
    revised.featureRevision = "clap-htsat-base-audio-window-v2";
    QVERIFY(cache.lookup(revised, "dark ambient").empty());

    QueryVectorCache::Identity otherModel = identity();
    otherModel.model = "other-model";
    QVERIFY(cache.lookup(otherModel, "dark ambient").empty());
}

void TestQueryVectorCache::rejectsWrongDimension()
{
    QTemporaryDir dir;
    QueryVectorCache cache(dir.filePath(QStringLiteral("q.sqlite")).toStdString());
    QVERIFY(!cache.store(identity(), "dark ambient", {0.5F, 0.5F}));

    QVERIFY(cache.store(identity(), "dark ambient", sampleVector()));
    QueryVectorCache::Identity wider = identity();
    wider.vectorDimension = 8;
    QVERIFY(cache.lookup(wider, "dark ambient").empty());
}

void TestQueryVectorCache::survivesReopen()
{
    QTemporaryDir dir;
    const std::string path = dir.filePath(QStringLiteral("q.sqlite")).toStdString();
    {
        QueryVectorCache cache(path);
        QVERIFY(cache.store(identity(), "rainy morning", sampleVector()));
    }
    QueryVectorCache cache(path);
    QCOMPARE(cache.lookup(identity(), "rainy morning"), sampleVector());
}

QTEST_MAIN(TestQueryVectorCache)
#include "test_query_vector_cache.moc"
