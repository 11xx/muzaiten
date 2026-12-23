#include "features/QualityRank.h"

#include <QTest>

class QualityRankTest final : public QObject {
    Q_OBJECT

private slots:
    void ranksLosslessOverLossyAndHiResOverCd();
    void vinylPenaltyDropsHiResBelowCleanCd();
    void dsdBonusWins();
    void vorbisAndRareLosslessCodecsRankProperly();
    void pinOverridesScore();
};

void QualityRankTest::ranksLosslessOverLossyAndHiResOverCd()
{
    const QualityRank::Copy mp3{"/mp3", "mp3", 0, 44100, 320, {}};
    const QualityRank::Copy cd{"/cd", "flac", 16, 44100, 0, {}};
    const QualityRank::Copy hires{"/hires", "flac", 24, 96000, 0, {}};
    QVERIFY(QualityRank::score(cd) > QualityRank::score(mp3));
    QVERIFY(QualityRank::score(hires) > QualityRank::score(cd));
    QCOMPARE(QualityRank::bestPath({mp3, cd, hires}), std::string("/hires"));
}

void QualityRankTest::vinylPenaltyDropsHiResBelowCleanCd()
{
    const QualityRank::Copy cd{"/cd", "flac", 16, 44100, 0, {}};
    const QualityRank::Copy vinyl{"/vinyl", "flac", 24, 96000, 0, {"Vinyl"}};
    QVERIFY(QualityRank::score(vinyl) < QualityRank::score(cd));
    QCOMPARE(QualityRank::bestPath({vinyl, cd}), std::string("/cd"));
}

void QualityRankTest::dsdBonusWins()
{
    const QualityRank::Copy hires{"/hires", "flac", 24, 192000, 0, {}};
    const QualityRank::Copy dsd{"/dsd", "dsf", 1, 2822400, 0, {}};
    QVERIFY(QualityRank::score(dsd) > QualityRank::score(hires));
    QCOMPARE(QualityRank::bestPath({hires, dsd}), std::string("/dsd"));
}

void QualityRankTest::vorbisAndRareLosslessCodecsRankProperly()
{
    const QualityRank::Copy mp3{"/mp3", "mp3", 0, 44100, 320, {}};
    const QualityRank::Copy vorbis{"/vorbis", "vorbis", 0, 44100, 256, {}};
    const QualityRank::Copy tak{"/tak", "tak", 16, 44100, 0, {}};
    const QualityRank::Copy tta{"/tta", "tta", 16, 44100, 0, {}};
    const QualityRank::Copy shn{"/shn", "shn", 16, 44100, 0, {}};
    QVERIFY(QualityRank::score(vorbis) > QualityRank::score(mp3));
    QVERIFY(QualityRank::score(tak) > QualityRank::score(vorbis));
    QVERIFY(QualityRank::score(tta) > QualityRank::score(vorbis));
    QVERIFY(QualityRank::score(shn) > QualityRank::score(vorbis));
}

void QualityRankTest::pinOverridesScore()
{
    const QualityRank::Copy mp3{"/mp3", "mp3", 0, 44100, 320, {}};
    const QualityRank::Copy hires{"/hires", "flac", 24, 96000, 0, {}};
    QCOMPARE(QualityRank::bestPath({mp3, hires}, "/mp3"), std::string("/mp3"));
}

QTEST_MAIN(QualityRankTest)
#include "test_quality_rank.moc"
