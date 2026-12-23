#include "NativeTest.h"
#include "features/QualityRank.h"

#include <string>

class QualityRankTest final {
public:
    NT_SUITE(QualityRankTest)
        NT_CASE(ranksLosslessOverLossyAndHiResOverCd)
        NT_CASE(vinylPenaltyDropsHiResBelowCleanCd)
        NT_CASE(dsdBonusWins)
        NT_CASE(vorbisAndRareLosslessCodecsRankProperly)
        NT_CASE(pinOverridesScore)
    NT_END_SUITE()

    void ranksLosslessOverLossyAndHiResOverCd()
    {
        const QualityRank::Copy mp3{"/mp3", "mp3", 0, 44100, 320, {}};
        const QualityRank::Copy cd{"/cd", "flac", 16, 44100, 0, {}};
        const QualityRank::Copy hires{"/hires", "flac", 24, 96000, 0, {}};
        NT_VERIFY(QualityRank::score(cd) > QualityRank::score(mp3));
        NT_VERIFY(QualityRank::score(hires) > QualityRank::score(cd));
        NT_COMPARE(QualityRank::bestPath({mp3, cd, hires}), std::string("/hires"));
    }

    void vinylPenaltyDropsHiResBelowCleanCd()
    {
        const QualityRank::Copy cd{"/cd", "flac", 16, 44100, 0, {}};
        const QualityRank::Copy vinyl{"/vinyl", "flac", 24, 96000, 0, {"Vinyl"}};
        NT_VERIFY(QualityRank::score(vinyl) < QualityRank::score(cd));
        NT_COMPARE(QualityRank::bestPath({vinyl, cd}), std::string("/cd"));
    }

    void dsdBonusWins()
    {
        const QualityRank::Copy hires{"/hires", "flac", 24, 192000, 0, {}};
        const QualityRank::Copy dsd{"/dsd", "dsf", 1, 2822400, 0, {}};
        NT_VERIFY(QualityRank::score(dsd) > QualityRank::score(hires));
        NT_COMPARE(QualityRank::bestPath({hires, dsd}), std::string("/dsd"));
    }

    void vorbisAndRareLosslessCodecsRankProperly()
    {
        const QualityRank::Copy mp3{"/mp3", "mp3", 0, 44100, 320, {}};
        const QualityRank::Copy vorbis{"/vorbis", "vorbis", 0, 44100, 256, {}};
        const QualityRank::Copy tak{"/tak", "tak", 16, 44100, 0, {}};
        const QualityRank::Copy tta{"/tta", "tta", 16, 44100, 0, {}};
        const QualityRank::Copy shn{"/shn", "shn", 16, 44100, 0, {}};
        NT_VERIFY(QualityRank::score(vorbis) > QualityRank::score(mp3));
        NT_VERIFY(QualityRank::score(tak) > QualityRank::score(vorbis));
        NT_VERIFY(QualityRank::score(tta) > QualityRank::score(vorbis));
        NT_VERIFY(QualityRank::score(shn) > QualityRank::score(vorbis));
    }

    void pinOverridesScore()
    {
        const QualityRank::Copy mp3{"/mp3", "mp3", 0, 44100, 320, {}};
        const QualityRank::Copy hires{"/hires", "flac", 24, 96000, 0, {}};
        NT_COMPARE(QualityRank::bestPath({mp3, hires}, "/mp3"), std::string("/mp3"));
    }
};

NT_MAIN(QualityRankTest)
