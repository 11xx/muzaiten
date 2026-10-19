#include <QObject>
#include <QTest>

#include "scanner/ArtworkSizing.h"

using namespace ArtworkSizing;

class ArtworkSizingTest final : public QObject {
    Q_OBJECT
private slots:
    // Claim: a view's cover request rounds its drawn device pixels up to the
    // ladder, tolerating a 1/16 upscale. Rejects requests at the logical size
    // (blurry on HiDPI) and a jump to the next step for a one-pixel overshoot.
    void ladderSizeCoversDevicePixels()
    {
        QCOMPARE(ladderSize(96, 1.0), 128);
        QCOMPARE(ladderSize(176, 1.0), 192);
        QCOMPARE(ladderSize(221, 1.0), 256);
        QCOMPARE(ladderSize(260, 1.0), 256);
        QCOMPARE(ladderSize(273, 1.0), 384);
        QCOMPARE(ladderSize(176, 2.0), 384);
        QCOMPARE(ladderSize(260, 1.5), 384);
        QCOMPARE(ladderSize(176, 0.0), 192);
        QCOMPARE(ladderSize(9000, 1.0), 4096);
    }

    // Claim: below the sample minimum the per-cover size is estimated from
    // the pixel area, and the recommendation holds every album at the grid
    // size with headroom plus 64 now-playing covers, rounded up to a MiB.
    void recommendationEstimatesFromAreaWithoutSamples()
    {
        BudgetInputs inputs;
        inputs.albumCount = 8000;
        inputs.gridSize = 192;
        inputs.grid = {.covers = kMeasuredSampleMinimum - 1, .bytes = 49 * 1000};
        inputs.nowPlayingSize = 1024;
        inputs.nowPlaying = {.covers = 100, .bytes = 100LL * 1296384};
        const Recommendation result = recommendBudget(inputs);
        QVERIFY(!result.gridMeasured);
        QCOMPARE(result.gridCoverBytes, 55296);  // 1.5 bytes x 192 x 192
        // 8000 x 55,296 x 1.25 + 64 x 1,296,384 = 635,928,576 -> 607 MiB
        QCOMPARE(result.bytes, 607LL * kMiB);
        QCOMPARE(result.unboundedBytes, 607LL * kMiB);
        QVERIFY(!result.limitedByFreeSpace);
    }

    // Claim: with enough covers at the grid size their mean replaces the estimate.
    void recommendationUsesMeasuredMean()
    {
        BudgetInputs inputs;
        inputs.albumCount = 8000;
        inputs.gridSize = 192;
        inputs.grid = {.covers = kMeasuredSampleMinimum, .bytes = kMeasuredSampleMinimum * 40000};
        inputs.nowPlaying = {.covers = 100, .bytes = 100LL * 1296384};
        const Recommendation result = recommendBudget(inputs);
        QVERIFY(result.gridMeasured);
        QCOMPARE(result.gridCoverBytes, 40000);
        // 8000 x 40,000 x 1.25 + 64 x 1,296,384 = 482,968,576 -> 461 MiB
        QCOMPARE(result.bytes, 461LL * kMiB);
    }

    // Claim: the recommendation never exceeds a quarter of the space available
    // to the cache, and says when that bound applied.
    void recommendationIsBoundedByFreeSpace()
    {
        BudgetInputs inputs;
        inputs.albumCount = 8000;
        inputs.gridSize = 192;
        inputs.nowPlaying = {.covers = 100, .bytes = 100LL * 1296384};
        inputs.availableBytes = 1024LL * kMiB;
        const Recommendation bounded = recommendBudget(inputs);
        QVERIFY(bounded.limitedByFreeSpace);
        QCOMPARE(bounded.bytes, 256LL * kMiB);
        QCOMPARE(bounded.unboundedBytes, 607LL * kMiB);
        inputs.availableBytes = 4096LL * kMiB;
        const Recommendation roomy = recommendBudget(inputs);
        QVERIFY(!roomy.limitedByFreeSpace);
        QCOMPARE(roomy.bytes, 607LL * kMiB);
    }

    // Claim: an empty or tiny library still gets the minimum budget.
    void recommendationHasAFloor()
    {
        BudgetInputs inputs;
        inputs.albumCount = 0;
        inputs.nowPlayingSize = 128;
        QCOMPARE(recommendBudget(inputs).bytes, kMinimumBudgetBytes);
    }
};

QTEST_GUILESS_MAIN(ArtworkSizingTest)
#include "test_artwork_sizing.moc"
