#include "core/TrackDisplay.h"
#include "ui/ExtensionCoverRegistry.h"
#include "ui/HeaderLabelStyle.h"
#include "ui/OverlayScrollBar.h"
#include "ui/SmoothScroller.h"
#include "ui/PanelSearchBar.h"
#include "ui/QueueStore.h"
#include "ui/QueueTable.h"
#include "ui/QueueKeybindings.h"
#include "ui/TrackClipboard.h"
#include "ui/TrackTable.h"
#include "ui/ResponsiveColumnLayout.h"
#include "ui/StarRatingDelegate.h"

#include <QAbstractItemModel>
#include <QApplication>
#include <QBrush>
#include <QCheckBox>
#include <QHeaderView>
#include <QLineEdit>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTableView>
#include <QTest>
#include <QTimer>
#include <QWheelEvent>

#include <utility>

namespace {

bool hasSearchStatus(const QWidget &widget, const QString &status)
{
    for (const auto *label : widget.findChildren<QLabel *>())
        if (label->text() == status) return true;
    return false;
}

QVector<Track> tracksNamed(std::initializer_list<const char *> names)
{
    QVector<Track> tracks;
    for (const char *name : names) {
        Track track;
        track.path = QStringLiteral("/%1.flac").arg(QLatin1String(name));
        track.title = QString::fromLatin1(name);
        tracks.push_back(track);
    }
    return tracks;
}

QString titles(const QueueStore &store)
{
    QString text;
    for (const Track &track : store.tracks()) {
        text += track.title;
    }
    return text;
}

// Reorders the store the way PlayerCore::moveRows reorders the queue.
void applyMovesLikePlayerCore(QueueTable &table, QueueStore &store)
{
    QObject::connect(&table, &QueueTable::rowsMoveRequested, &store,
                     [&store](const QVector<int> &rows, int destination) {
        QVector<Track> queue = store.tracks();
        QVector<Track> moving;
        int before = 0;
        for (int row : rows) {
            moving.push_back(queue.at(row));
            before += row < destination ? 1 : 0;
        }
        for (auto it = rows.crbegin(); it != rows.crend(); ++it) {
            queue.removeAt(*it);
        }
        for (int offset = 0; offset < moving.size(); ++offset) {
            queue.insert(destination - before + offset, moving.at(offset));
        }
        store.setTracks(queue);
    });
}

} // namespace

class QueueTableTest : public QObject {
    Q_OBJECT

private slots:
    void defaultBindingsTreatCtrlGAsEscape()
    {
        const KeyBindingMap bindings = queueBindingMapForProfile(QStringLiteral("dired_hjkl"));

        QCOMPARE(bindings.value(QKeySequence(Qt::Key_Escape)), QString::fromLatin1(QueueAction::Escape));
        QCOMPARE(bindings.value(QKeySequence(Qt::ControlModifier | Qt::Key_G)), QString::fromLatin1(QueueAction::Escape));
    }

    void fullScreenDefaultsUseNcmpcppOrderWithRatingLast()
    {
        QueueTable table(QueueTablePreset::FullScreen);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        QVector<int> visible;
        for (int visual = 0; visual < view->horizontalHeader()->count(); ++visual) {
            const int logical = view->horizontalHeader()->logicalIndex(visual);
            if (!view->isColumnHidden(logical)) {
                visible.push_back(logical);
            }
        }
        QCOMPARE(visible, (QVector<int>{4, 8, 9, 1, 5, 6, 2}));
    }

    void fullScreenDefaultsUseScreenshotProportions()
    {
        QueueTable table(QueueTablePreset::FullScreen);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        const QVector<int> visible{4, 8, 1, 5, 6, 2};
        QVector<int> widths;
        for (int column : visible) {
            widths.push_back(view->columnWidth(column));
        }

        // Screenshot-derived defaults: Artist medium, Track small, Title widest,
        // Album broad, Duration tiny, Rating last and slightly wider than Duration.
        QVERIFY(widths.at(2) > widths.at(3));
        QVERIFY(widths.at(3) > widths.at(0));
        QVERIFY(widths.at(0) > widths.at(4));
        QVERIFY(widths.at(5) > widths.at(4));
    }

    void headerLabelsUseMutedThemeRoles()
    {
        QueueTable table(QueueTablePreset::FullScreen);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        static constexpr HeaderViewStyle kHeaderStyle{
            HeaderLabelStyle{QFont::Normal, true, HeaderLabelTone::Muted, 0.20},
            false,
        };

        const QVariant fontValue = view->model()->headerData(1, Qt::Horizontal, Qt::FontRole);
        QVERIFY(fontValue.isValid());
        QCOMPARE(fontValue.value<QFont>().weight(), QFont::Normal);

        const QVariant brushValue = view->model()->headerData(1, Qt::Horizontal, Qt::ForegroundRole);
        QVERIFY(brushValue.isValid());
        QCOMPARE(brushValue.value<QBrush>().color(), headerLabelBrush(QApplication::palette(), kHeaderStyle.labels).color());
        QCOMPARE(view->horizontalHeader()->styleSheet(), headerViewStyleSheet(kHeaderStyle, view->horizontalHeader()));
        QVERIFY(view->horizontalHeader()->styleSheet().contains(QStringLiteral("border-width: 0 1px 0 0")));
        QVERIFY(view->horizontalHeader()->styleSheet().contains(QStringLiteral("QHeaderView::section:last")));
    }

    void displayDataUsesQueueColumnSemantics()
    {
        QueueStore store;
        Track track;
        track.path = QStringLiteral("/music/Artist/Album/01-file-title.flac");
        track.filename = QStringLiteral("01-file-title.flac");
        track.artistName = QStringLiteral("Track Artist");
        track.albumArtistName = QStringLiteral("Album Artist");
        track.albumTitle = QStringLiteral("Album");
        track.durationMs = 185000;
        track.trackNumber = 7;
        track.effectiveRating0To100 = 80;
        store.setSnapshot({track}, 0, -1, -1);

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        auto *model = view->model();
        QVERIFY(model != nullptr);

        QCOMPARE(model->index(0, 4).data().toString(), QStringLiteral("Album Artist"));
        QCOMPARE(model->index(0, 1).data().toString(), QStringLiteral("01-file-title"));
        QCOMPARE(model->index(0, 6).data().toString(), QStringLiteral("3:05"));
        QCOMPARE(model->index(0, 8).data().toString(), QStringLiteral("7"));

        track.albumArtistName.clear();
        track.title = QStringLiteral("Tagged Title");
        store.setSnapshot({track}, 0, -1, -1);
        QCOMPARE(model->index(0, 4).data().toString(), QStringLiteral("Track Artist"));
        QCOMPARE(model->index(0, 1).data().toString(), QStringLiteral("Tagged Title"));
    }

    void settingsRoundTripVisibleColumns()
    {
        QueueTable first(QueueTablePreset::FullScreen);
        auto *firstLayout = first.findChild<ResponsiveColumnLayout *>();
        QVERIFY(firstLayout != nullptr);
        QSet<QString> visible = firstLayout->userVisibleColumns();
        visible.insert(QStringLiteral("year"));
        firstLayout->setUserVisibleColumns(visible);
        const QString json = first.viewSettingsJson();

        QueueTable second(QueueTablePreset::FullScreen);
        second.applyViewSettingsJson(json);
        auto *secondView = second.findChild<QTableView *>();
        QVERIFY(secondView != nullptr);
        QVERIFY(!secondView->isColumnHidden(7));
        QVERIFY(!secondView->isColumnHidden(2));
    }

    void defaultResponsivePriorities()
    {
        QueueTable table(QueueTablePreset::FullScreen);
        auto *layout = table.findChild<ResponsiveColumnLayout *>();
        QVERIFY(layout != nullptr);

        QCOMPARE(layout->columnPriority(QStringLiteral("title")), ResponsiveColumnPriority::Keep);
        QCOMPARE(layout->columnPriority(QStringLiteral("duration")), ResponsiveColumnPriority::HideEarly);
        QCOMPARE(layout->columnPriority(QStringLiteral("track")), ResponsiveColumnPriority::HideEarly);
        QCOMPARE(layout->columnPriority(QStringLiteral("year")), ResponsiveColumnPriority::HideEarly);
        QCOMPARE(layout->columnPriority(QStringLiteral("position")), ResponsiveColumnPriority::HideEarly);
    }

    void emptyAreaMenuKeepsQueueWideActions()
    {
        QueueStore store;
        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        table.setQueueIsPlaylistSourced(true);
        table.resize(640, 260);
        table.show();
        QVERIFY(QTest::qWaitForWindowExposed(&table));

        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        QStringList actions;
        bool sawMenu = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            sawMenu = true;
            for (QAction *action : menu->actions()) {
                if (!action->isSeparator()) {
                    actions << action->text();
                }
            }
            menu->close();
        });

        QVERIFY(QMetaObject::invokeMethod(view, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, QPoint(12, 120))));
        QVERIFY(sawMenu);
        QCOMPARE(actions, (QStringList{
                              QStringLiteral("Clear play next priority"),
                              QStringLiteral("Clear queue"),
                              QStringLiteral("Save queue as…"),
                              QStringLiteral("Restore saved queue…"),
                              QStringLiteral("Detach queue from playlist"),
                          }));
    }

    void radioRowMenuEmitsSelectedTracksInRowOrder()
    {
        QueueStore store;
        Track first;
        first.path = QStringLiteral("/first.flac");
        Track second;
        second.path = QStringLiteral("/second.flac");
        Track third;
        third.path = QStringLiteral("/third.flac");
        store.setSnapshot({first, second, third}, 0, -1, -1);

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        table.resize(640, 260);
        table.show();
        QVERIFY(QTest::qWaitForWindowExposed(&table));
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        view->selectionModel()->clearSelection();
        for (const int row : {2, 0, 1}) {
            view->selectionModel()->select(view->model()->index(row, 0),
                                           QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
        view->selectionModel()->setCurrentIndex(view->model()->index(1, 0), QItemSelectionModel::NoUpdate);

        QVector<CoreCommand> playCommands;
        connect(&table, &QueueTable::queueCommandRequested, &table,
                [&playCommands](CoreCommand command) { playCommands.push_back(std::move(command)); });
        QSignalSpy startSpy(&table, &QueueTable::startRadioRequested);
        bool sawPlay = false;
        bool sawCountedPlay = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("Play")) {
                    sawPlay = true;
                    action->trigger();
                } else if (action->text() == QStringLiteral("Play now (3)")) {
                    sawCountedPlay = true;
                }
            }
            menu->close();
        });

        int clickedY = -1;
        for (int y = 0; y < view->height(); ++y) {
            if (view->rowAt(y) == 1) {
                clickedY = y;
                break;
            }
        }
        QVERIFY(clickedY >= 0);
        const QPoint clickedPoint(1, clickedY);
        QVERIFY(QMetaObject::invokeMethod(view, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, clickedPoint)));
        QVERIFY(sawPlay);
        QVERIFY(!sawCountedPlay);
        QCOMPARE(playCommands.size(), 1);
        const CoreCommand &play = playCommands.first();
        QCOMPARE(play.kind, CoreCommand::Kind::PlayAt);
        QCOMPARE(play.row.queueRevision, store.revision());
        QCOMPARE(play.row.row, 1);
        QCOMPARE(play.row.path, second.path);
        QVERIFY(play.explicitJump);

        bool sawStartRadio = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("Start Radio (3)")) {
                    sawStartRadio = true;
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });
        QVERIFY(QMetaObject::invokeMethod(view, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, clickedPoint)));
        QVERIFY(sawStartRadio);
        QCOMPARE(startSpy.count(), 1);
        const QVector<Track> tracks = qvariant_cast<QVector<Track>>(startSpy.first().at(0));
        QCOMPARE(tracks.size(), 3);
        QCOMPARE(tracks.at(0).path, first.path);
        QCOMPARE(tracks.at(1).path, second.path);
        QCOMPARE(tracks.at(2).path, third.path);
    }

    void radioRowMenuOffersExplicitRefresh()
    {
        QueueStore store;
        Track first;
        first.path = QStringLiteral("/a.flac");
        Track second;
        second.path = QStringLiteral("/b.flac");
        store.setSnapshot({first, second}, 0, -1, -1);

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        table.setRadioActive(true);
        table.resize(640, 260);
        table.show();
        QVERIFY(QTest::qWaitForWindowExposed(&table));
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        QVector<CoreCommand> refreshCommands;
        connect(&table, &QueueTable::queueCommandRequested, &table,
                [&refreshCommands](CoreCommand command) { refreshCommands.push_back(std::move(command)); });
        bool sawAction = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("Refresh picks below")) {
                    sawAction = true;
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });

        const QRect rowRect = view->visualRect(view->model()->index(0, 0));
        QVERIFY(QMetaObject::invokeMethod(view, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, rowRect.center())));
        QVERIFY(sawAction);
        QCOMPARE(refreshCommands.size(), 1);
        const CoreCommand &refresh = refreshCommands.first();
        QCOMPARE(refresh.kind, CoreCommand::Kind::RefreshRadioPicks);
        QCOMPARE(refresh.row.queueRevision, store.revision());
        QCOMPARE(refresh.row.row, 0);
        QCOMPARE(refresh.row.path, first.path);
    }

    void currentPlayingDoesNotStealSelection()
    {
        QueueStore store;
        Track first;
        first.path = QStringLiteral("/a.flac");
        first.title = QStringLiteral("A");
        Track second;
        second.path = QStringLiteral("/b.flac");
        second.title = QStringLiteral("B");
        store.setSnapshot({first, second}, 0, -1, -1);

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        view->setCurrentIndex(view->model()->index(1, 0));
        view->selectRow(1);

        store.setCurrentIndex(0);
        QCOMPARE(view->currentIndex().row(), 1);
    }

    void currentPlayingUpdatesRatingDelegate()
    {
        QueueStore store;
        Track first;
        first.path = QStringLiteral("/a.flac");
        Track second;
        second.path = QStringLiteral("/b.flac");
        store.setSnapshot({first, second}, 0, -1, -1);

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        auto *delegate = qobject_cast<StarRatingDelegate *>(view->itemDelegateForColumn(2));
        QVERIFY(delegate != nullptr);
        QCOMPARE(delegate->playingRow(), 0);

        store.setCurrentIndex(1);
        QCOMPARE(delegate->playingRow(), 1);
    }

    void playNextOrdinalRoleUpdatesFromStore()
    {
        QueueStore store;
        Track first;
        first.path = QStringLiteral("/a.flac");
        Track second;
        second.path = QStringLiteral("/b.flac");
        Track third;
        third.path = QStringLiteral("/c.flac");
        store.setSnapshot({first, second, third}, 0, 1, 3);

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        QCOMPARE(view->model()->index(1, 0).data(Qt::UserRole + 3).toInt(), 1);
        QCOMPARE(view->model()->index(2, 0).data(Qt::UserRole + 3).toInt(), 2);
        store.setPlayNextRange(-1, -1);
        QCOMPARE(view->model()->index(1, 0).data(Qt::UserRole + 3).toInt(), 0);
    }

    void slashSearchJumpsToFirstMatchingRow()
    {
        QueueStore store;
        Track a; a.path = QStringLiteral("/a.flac"); a.title = QStringLiteral("Alpha");
        Track b; b.path = QStringLiteral("/b.flac"); b.title = QStringLiteral("Beta");
        Track c; c.path = QStringLiteral("/c.flac"); c.title = QStringLiteral("Gamma");
        Track d; d.path = QStringLiteral("/d.flac"); d.title = QStringLiteral("Gamma II");
        store.setTracks({a, b, c, d});

        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);

        // The inline search bar exists for the full-screen queue.
        auto *edit = table.findChild<QLineEdit *>();
        QVERIFY(edit != nullptr);

        // Typing drives the same matcher the main panels use; two rows match
        // "gamma" and the cursor jumps to the first (row 2).
        edit->setText(QStringLiteral("gamma"));
        QTRY_COMPARE(table.currentRow(), 2);

        edit->setText(QStringLiteral("beta"));
        QTRY_COMPARE(table.currentRow(), 1);

        // A query with no matches leaves the cursor where it was.
        edit->setText(QStringLiteral("zzz-no-such-track"));
        QTRY_VERIFY(hasSearchStatus(table, QStringLiteral("No matches · exact")));
        QCOMPARE(table.currentRow(), 1);
    }

    void shiftNAndShiftPMoveQueueRows()
    {
        QueueStore store;
        store.setTracks(tracksNamed({"a", "b", "c", "d", "e"}));
        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        applyMovesLikePlayerCore(table, store);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        QSignalSpy moves(&table, &QueueTable::rowsMoveRequested);

        table.setCurrentRow(1);
        QTest::keyClick(view, Qt::Key_N, Qt::ShiftModifier);
        QCOMPARE(titles(store), QStringLiteral("acbde"));
        QCOMPARE(table.currentRow(), 2);

        QTest::keyClick(view, Qt::Key_P, Qt::ShiftModifier);
        QTest::keyClick(view, Qt::Key_P, Qt::ShiftModifier);
        QCOMPARE(titles(store), QStringLiteral("bacde"));
        QCOMPARE(table.currentRow(), 0);

        // The first row cannot move up; nothing is requested.
        const int requested = moves.count();
        QTest::keyClick(view, Qt::Key_P, Qt::ShiftModifier);
        QCOMPARE(moves.count(), requested);
        QCOMPARE(titles(store), QStringLiteral("bacde"));

        // A contiguous selection moves as a block and stays selected.
        table.setCurrentRow(1);
        view->selectionModel()->select(QItemSelection(view->model()->index(1, 0), view->model()->index(2, 0)),
                                       QItemSelectionModel::Select | QItemSelectionModel::Rows);
        QTest::keyClick(view, Qt::Key_N, Qt::ShiftModifier);
        QCOMPARE(titles(store), QStringLiteral("bdace"));
        QCOMPARE(table.currentRow(), 2);
        QCOMPARE(view->selectionModel()->selectedRows().size(), 2);
        QVERIFY(view->selectionModel()->isRowSelected(2, {}));
        QVERIFY(view->selectionModel()->isRowSelected(3, {}));

        // A discontiguous selection gathers into an ordered block and moves together.
        table.setCurrentRow(0);
        view->selectionModel()->select(view->model()->index(4, 0),
                                       QItemSelectionModel::Select | QItemSelectionModel::Rows);
        QTest::keyClick(view, Qt::Key_N, Qt::ShiftModifier);
        QCOMPARE(titles(store), QStringLiteral("dacbe"));
        QCOMPARE(table.currentRow(), 3);
        QCOMPARE(view->selectionModel()->selectedRows().size(), 2);
        QVERIFY(view->selectionModel()->isRowSelected(3, {}));
        QVERIFY(view->selectionModel()->isRowSelected(4, {}));
    }

    void moveToTopBottomPromoteClipboardDedupeAndUndoRedo()
    {
        TrackClipboard::instance().clear();
        QueueStore store;
        store.setSnapshot(tracksNamed({"a", "b", "c", "d", "e"}), 1, -1, -1);
        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        applyMovesLikePlayerCore(table, store);
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        QVector<CoreCommand> commands;
        connect(&table, &QueueTable::queueCommandRequested, &table,
                [&commands](CoreCommand command) { commands.push_back(std::move(command)); });
        QSignalSpy removeSpy(&table, &QueueTable::rowsRemoveRequested);

        // Discontiguous selection [1, 3] ("b", "d") -> Move to top (<)
        table.setCurrentRow(1);
        view->selectionModel()->select(view->model()->index(3, 0),
                                       QItemSelectionModel::Select | QItemSelectionModel::Rows);
        QTest::keyClick(view, Qt::Key_Less);
        QCOMPARE(titles(store), QStringLiteral("bdace"));
        QVERIFY(view->selectionModel()->isRowSelected(0, {}));
        QVERIFY(view->selectionModel()->isRowSelected(1, {}));

        // Move to bottom (>)
        QTest::keyClick(view, Qt::Key_Greater);
        QCOMPARE(titles(store), QStringLiteral("acebd"));

        // Promote after playing (m): currentIndex is 1 ("c"), select row 4 ("d") -> lands at row 2
        table.setCurrentRow(4);
        QTest::keyClick(view, Qt::Key_M);
        QCOMPARE(titles(store), QStringLiteral("acdeb"));

        // Copy (Alt+W) and Paste (y) right after cursor
        table.setCurrentRow(0);
        QTest::keyClick(view, Qt::Key_W, Qt::AltModifier);
        QCOMPARE(TrackClipboard::instance().tracks().size(), 1);
        QCOMPARE(TrackClipboard::instance().tracks().first().title, QStringLiteral("a"));

        QTest::keyClick(view, Qt::Key_Y);
        QCOMPARE(commands.size(), 1);
        QCOMPARE(commands.last().kind, CoreCommand::Kind::InsertTracksAt);
        QCOMPARE(commands.last().destination, 1);
        QCOMPARE(commands.last().tracks.size(), 1);

        // Cut (Ctrl+W) captures tracks and emits remove
        table.setCurrentRow(2);
        QTest::keyClick(view, Qt::Key_W, Qt::ControlModifier);
        QVERIFY(TrackClipboard::instance().wasCut());
        QCOMPARE(TrackClipboard::instance().tracks().first().title, QStringLiteral("d"));
        QCOMPARE(removeSpy.count(), 1);

        // Deduplicate (Shift+D), Undo (u), Redo (Ctrl+R)
        QTest::keyClick(view, Qt::Key_D, Qt::ShiftModifier);
        QCOMPARE(commands.last().kind, CoreCommand::Kind::DeduplicateQueue);
        QTest::keyClick(view, Qt::Key_U);
        QCOMPARE(commands.last().kind, CoreCommand::Kind::UndoQueueEdit);
        QTest::keyClick(view, Qt::Key_R, Qt::ControlModifier);
        QCOMPARE(commands.last().kind, CoreCommand::Kind::RedoQueueEdit);
        TrackClipboard::instance().clear();
    }

    void customKeysReplaceAnActionsPresetKeys()
    {
        QueueStore store;
        store.setTracks(tracksNamed({"a", "b", "c"}));
        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        applyMovesLikePlayerCore(table, store);
        table.setKeyBindingOverrides({{QString::fromLatin1(QueueAction::MoveItemDown),
                                       {QKeySequence(Qt::ControlModifier | Qt::Key_J)}}});
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        table.setCurrentRow(0);
        QTest::keyClick(view, Qt::Key_N, Qt::ShiftModifier);
        QCOMPARE(titles(store), QStringLiteral("abc"));
        QTest::keyClick(view, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(titles(store), QStringLiteral("bac"));

        // The preset's other keys keep working, and a profile change keeps the
        // user's keys.
        table.setKeyBindingProfileName(defaultQueueKeyBindingProfileName());
        QTest::keyClick(view, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(titles(store), QStringLiteral("bca"));
        QTest::keyClick(view, Qt::Key_P, Qt::ShiftModifier);
        QCOMPARE(titles(store), QStringLiteral("bac"));
    }

    void removedKeysDoNothingAndSearchUsesTheQueueKeys()
    {
        QueueStore store;
        QVector<Track> tracks;
        for (int i = 0; i < 40; ++i) {
            Track track;
            track.path = QStringLiteral("/%1.flac").arg(i);
            track.title = QString::number(i);
            tracks.push_back(track);
        }
        store.setTracks(tracks);
        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        table.resize(600, 300);
        table.show();
        QVERIFY(QTest::qWaitForWindowExposed(&table));
        table.setKeyBindingOverrides({{QString::fromLatin1(QueueAction::PageDown), {}},
                                      {QString::fromLatin1(QueueAction::MoveDown), {}},
                                      {QString::fromLatin1(QueueAction::Escape),
                                       {QKeySequence(Qt::ControlModifier | Qt::Key_X)}}});
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);

        // Keys taken off an action do nothing, including the table's own
        // navigation they used to stand for.
        table.setCurrentRow(5);
        QTest::keyClick(view, Qt::Key_V, Qt::ControlModifier);
        QCOMPARE(table.currentRow(), 5);
        QTest::keyClick(view, Qt::Key_Down);
        QCOMPARE(table.currentRow(), 5);
        QTest::keyClick(view, Qt::Key_J);
        QCOMPARE(table.currentRow(), 5);
        QTest::keyClick(view, Qt::Key_K);
        QCOMPARE(table.currentRow(), 4);

        auto *bar = table.findChild<PanelSearchBar *>();
        QVERIFY(bar != nullptr);
        auto *edit = bar->findChild<QLineEdit *>();
        QVERIFY(edit != nullptr);
        QTest::keyClick(view, Qt::Key_Slash);
        QVERIFY(bar->isSearchVisible());
        QTest::keyClick(edit, Qt::Key_Escape);
        QVERIFY(bar->isSearchVisible());
        QTest::keyClick(edit, Qt::Key_X, Qt::ControlModifier);
        QVERIFY(!bar->isSearchVisible());

        // A command key that types text stays text in the search field.
        table.setKeyBindingOverrides({{QString::fromLatin1(QueueAction::SearchNext), {QKeySequence(Qt::Key_X)}}});
        QTest::keyClick(view, Qt::Key_Slash);
        QTest::keyClicks(edit, QStringLiteral("1x"));
        QCOMPARE(edit->text(), QStringLiteral("1x"));
        QTest::keyClick(edit, Qt::Key_Escape);
        QTest::keyClick(edit, Qt::Key_Escape);
        QVERIFY(!bar->isSearchVisible());

        // Return given to a search command runs it instead of confirming.
        table.setKeyBindingOverrides({{QString::fromLatin1(QueueAction::SearchNext), {QKeySequence(Qt::Key_Return)}}});
        table.setCurrentRow(0);
        QTest::keyClick(view, Qt::Key_Slash);
        QTest::keyClicks(edit, QStringLiteral("1"));
        QTRY_VERIFY(hasSearchStatus(*bar, QStringLiteral("1/13 · exact")));
        const int firstMatch = table.currentRow();
        QTest::keyClick(edit, Qt::Key_Return);
        QVERIFY(bar->isSearchVisible());
        QTRY_VERIFY(table.currentRow() != firstMatch);
    }

    void followingThePlayingRowKeepsAVisibleRowInPlace()
    {
        QueueStore store;
        QVector<Track> tracks;
        for (int i = 0; i < 200; ++i) {
            Track track;
            track.path = QStringLiteral("/%1.flac").arg(i);
            track.title = QString::number(i);
            tracks.push_back(track);
        }
        store.setTracks(tracks);
        QueueTable table(QueueTablePreset::FullScreen);
        table.setQueueStore(&store);
        table.resize(600, 300);
        table.show();
        QVERIFY(QTest::qWaitForWindowExposed(&table));
        auto *view = table.findChild<QTableView *>();
        QVERIFY(view != nullptr);
        QScrollBar *bar = view->verticalScrollBar();

        // A visible playing row: the cursor moves to it and the view stays put.
        bar->setValue(50);
        const int top = bar->value();
        const int visibleRow = view->rowAt(view->viewport()->height() / 2);
        QVERIFY(visibleRow > top + 1);
        store.setCurrentIndex(visibleRow);
        table.followCurrentPlaying();
        QCOMPARE(bar->value(), top);
        QCOMPARE(table.currentRow(), visibleRow);

        // An off-screen playing row is scrolled into view without centering.
        store.setCurrentIndex(150);
        table.followCurrentPlaying();
        QCOMPARE(table.currentRow(), 150);
        QVERIFY(view->rowAt(0) <= 150);
        QVERIFY(view->rowAt(view->viewport()->height() - 1) >= 150 || view->rowAt(view->viewport()->height() - 1) < 0);
        QVERIFY(view->rowAt(view->viewport()->height() / 2) < 150);
        const int followedTop = bar->value();

        // An explicit reveal centers the playing row.
        table.revealCurrentPlaying();
        QVERIFY(bar->value() != followedTop);
    }

    void sidebarQueueHasNoInlineSearchBar()
    {
        // The sidebar queue gets its search from PanelSearchController instead,
        // so it must not build its own inline search bar.
        QueueTable table(QueueTablePreset::Sidebar);
        QVERIFY(table.findChild<QLineEdit *>() == nullptr);
    }

    void sidebarArtColumnIsSecondAndLoadMoreFooterAnd18PxWork()
    {
        QueueTable sidebar(QueueTablePreset::Sidebar);
        auto *sidebarView = sidebar.findChild<QTableView *>();
        QVERIFY(sidebarView != nullptr);
        QVector<int> sidebarVisible;
        for (int v = 0; v < sidebarView->horizontalHeader()->count(); ++v) {
            const int logical = sidebarView->horizontalHeader()->logicalIndex(v);
            if (!sidebarView->isColumnHidden(logical)) sidebarVisible.push_back(logical);
        }
        QCOMPARE(sidebarVisible, (QVector<int>{0, 9, 1, 3}));

        QueueTable full(QueueTablePreset::FullScreen);
        auto *fullView = full.findChild<QTableView *>();
        QVERIFY(fullView != nullptr);
        QCOMPARE(fullView->verticalHeader()->minimumSectionSize(), 18);
        fullView->verticalHeader()->setDefaultSectionSize(18);
        full.setArtworkFitMode(ArtworkFitMode::FillCell, false);
        const QString saved = full.viewSettingsJson();

        QueueTable restored(QueueTablePreset::FullScreen);
        restored.applyViewSettingsJson(saved);
        auto *restoredView = restored.findChild<QTableView *>();
        QVERIFY(restoredView != nullptr);
        QCOMPARE(restoredView->verticalHeader()->defaultSectionSize(), 18);
        QCOMPARE(restored.artworkFitMode(), ArtworkFitMode::FillCell);

        auto *footer = full.findChild<QWidget *>(QStringLiteral("QueueLoadMoreFooter"));
        auto *btn = full.findChild<QPushButton *>(QStringLiteral("QueueLoadMoreButton"));
        QVERIFY(footer != nullptr);
        QVERIFY(btn != nullptr);
        QVERIFY(footer->isHidden());

        full.setLoadMoreState(true, false);
        QVERIFY(!footer->isHidden());
        QVERIFY(btn->isEnabled());
        QCOMPARE(btn->text(), QStringLiteral("Load more tracks"));
        QSignalSpy loadMoreSpy(&full, &QueueTable::loadMoreRequested);
        btn->click();
        QCOMPARE(loadMoreSpy.count(), 1);

        full.setLoadMoreState(true, true);
        QVERIFY(!btn->isEnabled());
        QCOMPARE(btn->text(), QStringLiteral("Loading more tracks..."));

        full.setLoadMoreState(true, false, true);
        QVERIFY(!footer->isHidden());
        QVERIFY(btn->isEnabled());
        QCOMPARE(btn->text(), QStringLiteral("Get more tracks"));

        full.setLoadMoreState(true, true, true);
        QVERIFY(!btn->isEnabled());
        QCOMPARE(btn->text(), QStringLiteral("Getting more tracks..."));

        full.setLoadMoreState(false, false);
        QVERIFY(footer->isHidden());
    }

    void autoplayCheckboxTogglesAndSyncsWithoutLoop()
    {
        for (const QueueTablePreset preset : {QueueTablePreset::FullScreen, QueueTablePreset::Sidebar}) {
            QueueTable table(preset);
            auto *bar = table.findChild<QWidget *>(QStringLiteral("QueueAutoplayBar"));
            auto *check = table.findChild<QCheckBox *>(QStringLiteral("QueueAutoplayCheckBox"));
            QVERIFY(bar != nullptr);
            QVERIFY(check != nullptr);
            QVERIFY(!bar->isHidden());
            QVERIFY(!table.autoplayEnabled());
            QVERIFY(!check->isChecked());

            QSignalSpy toggleSpy(&table, &QueueTable::autoplayToggled);
            check->click();
            QCOMPARE(toggleSpy.count(), 1);
            QCOMPARE(toggleSpy.last().first().toBool(), true);
            QVERIFY(table.autoplayEnabled());

            check->click();
            QCOMPARE(toggleSpy.count(), 2);
            QCOMPARE(toggleSpy.last().first().toBool(), false);
            QVERIFY(!table.autoplayEnabled());

            table.setAutoplayEnabled(true);
            QVERIFY(table.autoplayEnabled());
            QVERIFY(check->isChecked());
            QCOMPARE(toggleSpy.count(), 2);
        }
    }

    void isoDateNormalizationAndDateColumnsInQueueAndTrackTables()
    {
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("2026-05-19")), QStringLiteral("2026-05-19"));
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("2026-05-19T12:00:00Z")), QStringLiteral("2026-05-19"));
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("2026/5/9")), QStringLiteral("2026-05-09"));
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("20260519")), QStringLiteral("2026-05-19"));
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("2026-05")), QStringLiteral("2026-05"));
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("2026-00-00")), QStringLiteral("2026"));
        QCOMPARE(trackdisplay::isoDate(QStringLiteral("2026")), QStringLiteral("2026"));

        Track a;
        a.path = QStringLiteral("/a.flac");
        a.title = QStringLiteral("Early");
        a.originalDate = QStringLiteral("2024");
        a.date = QStringLiteral("2024-03-15");

        Track b;
        b.path = QStringLiteral("/b.flac");
        b.title = QStringLiteral("Later");
        b.originalDate = QStringLiteral("2026-05-19");
        b.date = QStringLiteral("2026-05-19");

        Track c;
        c.path = QStringLiteral("/c.flac");
        c.title = QStringLiteral("Remaster");
        c.originalDate = QStringLiteral("1994");
        c.date = QStringLiteral("2025-11-01");

        Track d;
        d.path = QStringLiteral("/d.flac");
        d.title = QStringLiteral("Undated");

        QCOMPARE(trackdisplay::date(a), QStringLiteral("2024-03-15"));
        QCOMPARE(trackdisplay::year(a), QStringLiteral("2024"));
        QCOMPARE(trackdisplay::date(b), QStringLiteral("2026-05-19"));
        QCOMPARE(trackdisplay::date(c), QStringLiteral("1994"));
        QCOMPARE(trackdisplay::date(d), QString());

        // QueueTable Date column (index 10) sits alongside Year (index 7) and round-trips in settings.
        QueueStore store;
        store.setSnapshot({a, b, c, d}, 0, -1, -1);
        QueueTable queue(QueueTablePreset::FullScreen);
        queue.setQueueStore(&store);
        auto *qView = queue.findChild<QTableView *>();
        QVERIFY(qView != nullptr);
        QCOMPARE(qView->model()->columnCount(), 11);
        QCOMPARE(qView->model()->headerData(7, Qt::Horizontal).toString(), QStringLiteral("Year"));
        QCOMPARE(qView->model()->headerData(10, Qt::Horizontal).toString(), QStringLiteral("Date"));
        QCOMPARE(qView->model()->index(0, 7).data().toString(), QStringLiteral("2024"));
        QCOMPARE(qView->model()->index(0, 10).data().toString(), QStringLiteral("2024-03-15"));
        QCOMPARE(qView->model()->index(1, 10).data().toString(), QStringLiteral("2026-05-19"));
        QCOMPARE(qView->model()->index(2, 10).data().toString(), QStringLiteral("1994"));

        auto *qLayout = queue.findChild<ResponsiveColumnLayout *>();
        QVERIFY(qLayout != nullptr);
        QSet<QString> qVisible = qLayout->userVisibleColumns();
        qVisible.insert(QStringLiteral("date"));
        qLayout->setUserVisibleColumns(qVisible);
        QueueTable queueRestored(QueueTablePreset::FullScreen);
        queueRestored.applyViewSettingsJson(queue.viewSettingsJson());
        auto *qRestoredView = queueRestored.findChild<QTableView *>();
        QVERIFY(qRestoredView != nullptr);
        QVERIFY(!qRestoredView->isColumnHidden(10));

        // TrackTable Date column (index 8) sits alongside Year (index 6) and sorts chronologically.
        TrackTable trackTable;
        trackTable.setTracks({d, b, a, c});
        QCOMPARE(trackTable.model()->columnCount(), 9);
        QCOMPARE(trackTable.model()->headerData(6, Qt::Horizontal).toString(), QStringLiteral("Year"));
        QCOMPARE(trackTable.model()->headerData(8, Qt::Horizontal).toString(), QStringLiteral("Date"));
        trackTable.sortByColumn(8, Qt::AscendingOrder);
        QCOMPARE(trackTable.model()->index(0, 8).data().toString(), QStringLiteral("1994"));
        QCOMPARE(trackTable.model()->index(1, 8).data().toString(), QStringLiteral("2024-03-15"));
        QCOMPARE(trackTable.model()->index(2, 8).data().toString(), QStringLiteral("2026-05-19"));
        QCOMPARE(trackTable.model()->index(3, 8).data().toString(), QString());
    }

    void extensionCoverRegistrySharesCoversByAlbumKeyAndClearsPerExtension()
    {
        auto &reg = ExtensionCoverRegistry::instance();
        reg.clear();

        QPixmap red(16, 16);
        red.fill(Qt::red);
        QPixmap blue(16, 16);
        blue.fill(Qt::blue);

        QString seenMedia;
        QString seenRef;
        QString seenAlbum;
        QObject owner;
        reg.subscribe(&owner, [&](const QString &m, const QString &r, const QString &a) {
            seenMedia = m;
            seenRef = r;
            seenAlbum = a;
        });

        reg.remember(QStringLiteral("muzaiten-ext://org.muzaiten.ytm/v1"),
                     QStringLiteral("org.muzaiten.ytm"), QStringLiteral("art-1"),
                     red, QStringLiteral("alb-42"));
        reg.remember(QStringLiteral("muzaiten-ext://org.muzaiten.other/o1"),
                     QStringLiteral("org.muzaiten.other"), QStringLiteral("art-o1"),
                     blue, QStringLiteral("alb-99"));

        QCOMPARE(seenMedia, QStringLiteral("muzaiten-ext://org.muzaiten.other/o1"));
        QCOMPARE(seenRef, ExtensionCoverRegistry::refKey(QStringLiteral("org.muzaiten.other"), QStringLiteral("art-o1")));
        QCOMPARE(seenAlbum, ExtensionCoverRegistry::albumKey(QStringLiteral("org.muzaiten.other"), QStringLiteral("alb-99")));

        // A sibling track on the same release hits the shared album cover without its own mediaPath or artRef cached.
        const QPixmap shared = reg.lookup(QStringLiteral("muzaiten-ext://org.muzaiten.ytm/v2"),
                                          QStringLiteral("org.muzaiten.ytm"), QStringLiteral("art-unseen"),
                                          QStringLiteral("alb-42"));
        QVERIFY(!shared.isNull());
        QCOMPARE(shared.size(), QSize(16, 16));

        // Clearing one extension preserves covers cached for other extensions.
        reg.clearExtension(QStringLiteral("org.muzaiten.ytm"));
        QVERIFY(reg.lookup(QStringLiteral("muzaiten-ext://org.muzaiten.ytm/v2"),
                           QStringLiteral("org.muzaiten.ytm"), {}, QStringLiteral("alb-42")).isNull());
        QVERIFY(!reg.lookup(QStringLiteral("muzaiten-ext://org.muzaiten.other/o1"),
                            QStringLiteral("org.muzaiten.other"), QStringLiteral("art-o1"),
                            QStringLiteral("alb-99")).isNull());
        reg.clear();
    }

    void smoothScrollDriverUsesMahafFiniteStopAndSuperposesNotches()
    {
        QCOMPARE(SmoothScrollDriver::stepProgress(10.0, 0.30, 0.0), 0.0);
        const double mid = SmoothScrollDriver::stepProgress(10.0, 0.30, 0.15);
        QVERIFY(mid > 0.5 && mid < 0.99);
        QCOMPARE(SmoothScrollDriver::stepProgress(10.0, 0.30, 0.30), 1.0);
        QCOMPARE(SmoothScrollDriver::stepProgress(10.0, 0.30, 0.50), 1.0);

        const int prevLines = QApplication::wheelScrollLines();
        QApplication::setWheelScrollLines(3);
        QCOMPARE(SmoothScrollDriver::defaultWheelStepPixels(), 192);
        QApplication::setWheelScrollLines(prevLines);

        int value = 0;
        int maxVal = 1000;
        SmoothScrollDriver::Hooks hooks;
        hooks.range = [&]() -> std::pair<int, int> { return {0, maxVal}; };
        hooks.value = [&]() { return value; };
        hooks.setValue = [&](int v) { value = v; };

        SmoothScrollDriver driver(std::move(hooks));
        QVERIFY(driver.applyWheelDelta(192.0));
        QVERIFY(value > 0);
        QVERIFY(value < 192);
        QVERIFY(driver.isActive());

        // Advancing by 0.30s finishes the finite-stop glide cleanly at 192px.
        for (int i = 0; i < 20; ++i) {
            driver.advanceBy(0.016);
        }
        QCOMPARE(value, 192);
        QVERIFY(!driver.isActive());

        // Two superposed notches mid-glide sum to 384px total travel from 192 -> 576.
        QVERIFY(driver.applyWheelDelta(192.0));
        driver.advanceBy(0.05);
        QVERIFY(driver.applyWheelDelta(192.0));
        for (int i = 0; i < 25; ++i) {
            driver.advanceBy(0.016);
        }
        QCOMPARE(value, 576);
        QVERIFY(!driver.isActive());

        // Clamping against maximum range stops cleanly at maxVal.
        maxVal = 650;
        QVERIFY(driver.applyWheelDelta(192.0));
        for (int i = 0; i < 25; ++i) {
            driver.advanceBy(0.016);
        }
        QCOMPARE(value, 650);
        QVERIFY(!driver.isActive());
    }

    void smoothScrollIgnoresWaylandMousePixelDeltaAndKeepsTouchpadImmediate()
    {
        const int prevLines = QApplication::wheelScrollLines();
        QApplication::setWheelScrollLines(3);

        // Wayland discrete mouse wheel supplies pixelDelta (-15) alongside angleDelta (-120)
        // with NoScrollPhase and MouseEventNotSynthesized; it must scale angleDelta by
        // defaultWheelStepPixels() rather than moving only 15px.
        QWheelEvent waylandMouse(QPointF(10, 10), QPointF(10, 10),
                                 QPoint(0, -15), QPoint(0, -120),
                                 Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                                 false, Qt::MouseEventNotSynthesized);
        const auto mouseDelta = SmoothScrollDriver::wheelEventDelta(&waylandMouse, -15, -120);
        QCOMPARE(mouseDelta.pixels, 192.0);
        QVERIFY(!mouseDelta.immediate);

        // Compositor scroll_factor scales angleDelta proportionally (1.5x -> -180 -> 288px).
        QWheelEvent scaledMouse(QPointF(10, 10), QPointF(10, 10),
                                QPoint(0, -23), QPoint(0, -180),
                                Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                                false, Qt::MouseEventNotSynthesized);
        const auto scaledDelta = SmoothScrollDriver::wheelEventDelta(&scaledMouse, -23, -180);
        QCOMPARE(scaledDelta.pixels, 288.0);
        QVERIFY(!scaledDelta.immediate);

        // System wheelScrollLines scales the smooth step proportionally (4 lines -> 256px).
        QApplication::setWheelScrollLines(4);
        const auto fourLineDelta = SmoothScrollDriver::wheelEventDelta(&waylandMouse, -15, -120);
        QCOMPARE(fourLineDelta.pixels, 256.0);
        QVERIFY(!fourLineDelta.immediate);
        QApplication::setWheelScrollLines(3);

        // Wayland precision touchpad carries ScrollUpdate and MouseEventSynthesizedBySystem;
        // it must pass pixelDelta through 1:1 immediately.
        QWheelEvent waylandTouchpad(QPointF(10, 10), QPointF(10, 10),
                                    QPoint(0, -18), QPoint(0, -144),
                                    Qt::NoButton, Qt::NoModifier, Qt::ScrollUpdate,
                                    false, Qt::MouseEventSynthesizedBySystem);
        const auto padDelta = SmoothScrollDriver::wheelEventDelta(&waylandTouchpad, -18, -144);
        QCOMPARE(padDelta.pixels, 18.0);
        QVERIFY(padDelta.immediate);

        // End-to-end SmoothScroller filter on a QScrollArea: Wayland mouse wheel glides to 192px.
        QScrollArea area;
        area.resize(200, 200);
        auto *content = new QWidget;
        content->resize(200, 1200);
        area.setWidget(content);
        area.show();
        QVERIFY(QTest::qWaitForWindowExposed(&area));
        SmoothScroller::install(&area, Qt::Vertical);
        QCOMPARE(area.verticalScrollBar()->value(), 0);

        QWheelEvent liveMouse(QPointF(20, 20), area.viewport()->mapToGlobal(QPointF(20, 20)),
                              QPoint(0, -15), QPoint(0, -120),
                              Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                              false, Qt::MouseEventNotSynthesized);
        QCoreApplication::sendEvent(area.viewport(), &liveMouse);
        QVERIFY(liveMouse.isAccepted());
        QTRY_COMPARE_WITH_TIMEOUT(area.verticalScrollBar()->value(), 192, 1000);

        // Touchpad pixelDelta applies immediately 1:1 on top of the current scroll position.
        QWheelEvent livePad(QPointF(20, 20), area.viewport()->mapToGlobal(QPointF(20, 20)),
                            QPoint(0, -18), QPoint(0, -144),
                            Qt::NoButton, Qt::NoModifier, Qt::ScrollUpdate,
                            false, Qt::MouseEventSynthesizedBySystem);
        QCoreApplication::sendEvent(area.viewport(), &livePad);
        QVERIFY(livePad.isAccepted());
        QCOMPARE(area.verticalScrollBar()->value(), 210);

        QApplication::setWheelScrollLines(prevLines);
    }
};

QTEST_MAIN(QueueTableTest)

#include "test_queue_table.moc"
