#include "ui/ArtworkCacheDialog.h"

#include <QApplication>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QTest>

namespace {
constexpr qint64 kMiB = 1024 * 1024;

ArtworkCacheUsage usage(qint64 recommendedMiB, bool limited = false, bool measured = true)
{
    ArtworkCacheUsage result;
    result.persistent = true;
    result.covers = 7412;
    result.payloadBytes = 401 * kMiB;
    result.diskBytes = 418 * kMiB;
    result.budgetBytes = recommendedMiB * kMiB;
    result.inputs = {.albumCount = 8000, .gridSize = 192, .nowPlayingSize = 1024};
    result.recommendation = {.bytes = recommendedMiB * kMiB, .gridCoverBytes = 52000, .gridMeasured = measured,
                             .unboundedBytes = (limited ? 2 * recommendedMiB : recommendedMiB) * kMiB,
                             .limitedByFreeSpace = limited};
    return result;
}

QSpinBox *budget(ArtworkCacheDialog &dialog)
{
    return dialog.findChild<QSpinBox *>(QStringLiteral("ArtworkCacheBudget"));
}

QLabel *warning(ArtworkCacheDialog &dialog)
{
    return dialog.findChild<QLabel *>(QStringLiteral("ArtworkCacheWarning"));
}
} // namespace

class ArtworkCacheDialogTest final : public QObject {
    Q_OBJECT
private slots:
    // Claim: with no saved budget the dialog follows the recommendation and
    // tracks it as reports arrive; typing a smaller budget fixes it and warns;
    // "Use recommended" returns to following. Rejects a dialog that saves the
    // recommendation as a fixed number, or stays silent below it.
    void followsRecommendationUntilEdited()
    {
        ArtworkCacheDialog dialog(usage(650), 0);
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QVERIFY(dialog.followsRecommendation());
        QCOMPARE(budget(dialog)->value(), 650);
        QVERIFY(!warning(dialog)->isVisible());
        dialog.setUsage(usage(700));
        QCOMPARE(budget(dialog)->value(), 700);

        budget(dialog)->setValue(256);
        QVERIFY(!dialog.followsRecommendation());
        QCOMPARE(dialog.budgetBytes(), 256 * kMiB);
        QVERIFY(warning(dialog)->isVisible());
        dialog.setUsage(usage(720));
        QCOMPARE(budget(dialog)->value(), 256);

        dialog.findChild<QPushButton *>(QStringLiteral("ArtworkCacheUseRecommended"))->click();
        QVERIFY(dialog.followsRecommendation());
        QCOMPARE(budget(dialog)->value(), 720);
        QVERIFY(!warning(dialog)->isVisible());
    }

    // Claim: a saved budget opens as a fixed budget; one above the
    // recommendation carries no warning.
    void savedBudgetOpensFixed()
    {
        ArtworkCacheDialog dialog(usage(650), 2048 * kMiB);
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QVERIFY(!dialog.followsRecommendation());
        QCOMPARE(budget(dialog)->value(), 2048);
        QVERIFY(!warning(dialog)->isVisible());
    }

    // Claim: every text fits its label at the default font, including the
    // longest explanation, and no copy uses an em-dash.
    void copyFitsWithoutEmDashes()
    {
        ArtworkCacheDialog dialog(usage(650, true, false), 256 * kMiB);
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QVERIFY(warning(dialog)->isVisible());
        QVERIFY(!dialog.windowTitle().contains(QChar(0x2014)));
        for (QLabel *label : dialog.findChildren<QLabel *>()) {
            QVERIFY2(!label->text().contains(QChar(0x2014)), qPrintable(label->text()));
            if (!label->isVisible()) continue;
            const int needed = label->wordWrap() ? label->heightForWidth(label->width()) : label->sizeHint().height();
            QVERIFY2(needed <= label->height(), qPrintable(label->text()));
            if (!label->wordWrap()) QVERIFY2(label->sizeHint().width() <= label->width(), qPrintable(label->text()));
        }
        for (QPushButton *button : dialog.findChildren<QPushButton *>()) {
            QVERIFY(!button->text().contains(QChar(0x2014)));
            QVERIFY2(button->sizeHint().width() <= button->width(), qPrintable(button->text()));
        }
        if (const QString shot = qEnvironmentVariable("SHOT"); !shot.isEmpty()) {
            dialog.grab().save(shot + QStringLiteral("/artwork-cache-dialog-limited.png"));
            ArtworkCacheDialog following(usage(650), 0);
            following.show();
            QVERIFY(QTest::qWaitForWindowExposed(&following));
            following.grab().save(shot + QStringLiteral("/artwork-cache-dialog-following.png"));
        }
    }
};

QTEST_MAIN(ArtworkCacheDialogTest)
#include "test_artwork_cache_dialog.moc"
