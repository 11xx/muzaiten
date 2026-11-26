#include "ui/TrackMenuSections.h"

#include <QAction>
#include <QMenu>
#include <QtTest/QtTest>

class TrackMenuSectionsTest final : public QObject {
    Q_OBJECT

private slots:
    void canonicalOrderSuffixesAndChecks()
    {
        QMenu menu;
        TrackMenuSections::Callbacks callbacks;
        callbacks.playNow = []() {};
        callbacks.playNext = []() {};
        callbacks.addToQueue = []() {};
        callbacks.playNextTemporary = []() {};
        callbacks.addToQueueTemporary = []() {};
        callbacks.addToPlaylist = []() {};
        callbacks.startRadio = []() {};
        callbacks.refreshRadioPicksBelow = []() {};
        callbacks.setNeverRadio = [](bool) {};
        callbacks.setNoLearn = [](bool) {};
        callbacks.findInLibrary = []() {};
        callbacks.openContainingDirectory = []() {};
        callbacks.copyPath = []() {};
        callbacks.properties = []() {};

        TrackMenuSections::appendTrackSections(menu, callbacks, {.trackCount = 3,
                                                                  .neverRadioChecked = true,
                                                                  .noLearnChecked = false});

        QStringList labels;
        for (QAction *action : menu.actions()) {
            labels << (action->isSeparator() ? QStringLiteral("|") : action->text());
        }
        QCOMPARE(labels, (QStringList{
                             QStringLiteral("Play now (3)"),
                             QStringLiteral("Play next (3)"),
                             QStringLiteral("Add to queue (3)"),
                             QStringLiteral("Play next (don't save to playlist) (3)"),
                             QStringLiteral("Add to queue (don't save to playlist) (3)"),
                             QStringLiteral("|"),
                             QStringLiteral("Add to playlist… (3)"),
                             QStringLiteral("|"),
                             QStringLiteral("Start Radio (3)"),
                             QStringLiteral("Refresh picks below"),
                             QStringLiteral("Never play on radio"),
                             QStringLiteral("Don't learn from this"),
                             QStringLiteral("|"),
                             QStringLiteral("Find in library"),
                             QStringLiteral("Open containing directory"),
                             QStringLiteral("Copy path"),
                             QStringLiteral("Properties"),
                         }));
        QVERIFY(menu.actions().at(10)->isCheckable());
        QVERIFY(menu.actions().at(10)->isChecked());
        QVERIFY(menu.actions().at(11)->isCheckable());
        QVERIFY(!menu.actions().at(11)->isChecked());
    }

    void omitsAbsentCallbacksAndUsesSingleTrackPlayLabel()
    {
        QMenu menu;
        TrackMenuSections::Callbacks callbacks;
        callbacks.playNow = []() {};
        callbacks.copyPath = []() {};

        TrackMenuSections::appendTrackSections(menu, callbacks, {});

        QStringList labels;
        for (QAction *action : menu.actions()) {
            labels << (action->isSeparator() ? QStringLiteral("|") : action->text());
        }
        QCOMPARE(labels, (QStringList{
                             QStringLiteral("Play"),
                             QStringLiteral("|"),
                             QStringLiteral("Copy path"),
                         }));
    }

    void unknownFlagsAreExplicitlyMarkedAndNotPresentedAsFalse()
    {
        QMenu menu;
        bool neverRadioCalled = false;
        bool neverRadioArg = false;
        TrackMenuSections::Callbacks callbacks;
        callbacks.playNow = []() {};
        callbacks.setNeverRadio = [&](bool on) {
            neverRadioCalled = true;
            neverRadioArg = on;
        };
        callbacks.setNoLearn = [](bool) {};

        TrackMenuSections::appendTrackSections(menu, callbacks, {
            .trackCount = 1,
            .neverRadioChecked = std::nullopt,
            .noLearnChecked = std::nullopt,
        });

        QAction *playAction = nullptr;
        QAction *neverRadio = nullptr;
        QAction *noLearn = nullptr;
        for (QAction *action : menu.actions()) {
            if (action->text() == QStringLiteral("Play")) playAction = action;
            if (action->text().startsWith(QStringLiteral("Never play on radio"))) neverRadio = action;
            if (action->text().startsWith(QStringLiteral("Don't learn from this"))) noLearn = action;
        }
        QVERIFY(playAction != nullptr);
        QVERIFY(playAction->isEnabled());
        QVERIFY(neverRadio != nullptr);
        QCOMPARE(neverRadio->text(), QStringLiteral("Never play on radio (unknown)"));
        QVERIFY(!neverRadio->isCheckable());
        QCOMPARE(neverRadio->property("flagState").toString(), QStringLiteral("unknown"));
        QVERIFY(noLearn != nullptr);
        QCOMPARE(noLearn->text(), QStringLiteral("Don't learn from this (unknown)"));
        QVERIFY(!noLearn->isCheckable());
        QCOMPARE(noLearn->property("flagState").toString(), QStringLiteral("unknown"));

        neverRadio->trigger();
        QVERIFY(neverRadioCalled);
        QVERIFY(neverRadioArg);
    }
};

QTEST_MAIN(TrackMenuSectionsTest)

#include "test_track_menu_sections.moc"
