#include "StoreFixtureFile.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "scrobble/ScrobbleDestination.h"
#include "ui/ListeningHistoryPanel.h"
#include "ui/MenuHighlightStyle.h"
#include "ui/StickyMenu.h"

#include <QAction>
#include <QApplication>
#include <QLabel>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QScopeGuard>
#include <QStyle>
#include <QStyleOptionMenuItem>
#include <QPushButton>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QUuid>
#include <memory>
#include <optional>

#include <array>
#include <cstdlib>

namespace {

QPushButton *button(QWidget *parent, const QString &text)
{
    for (QPushButton *candidate : parent->findChildren<QPushButton *>()) {
        if (candidate->text() == text) {
            return candidate;
        }
    }
    return nullptr;
}

QString summaryText(QWidget *parent)
{
    // The summary is the first label that actually says something about counts.
    for (QLabel *label : parent->findChildren<QLabel *>()) {
        if (label->text().contains(QLatin1String("listens"))) {
            return label->text();
        }
    }
    return {};
}

// Picking a destination is a click on its entry, which toggles it.
QAction *destinationAction(QWidget *panel, const QString &destinationId)
{
    auto *menu = panel->findChild<StickyMenu *>();
    if (menu == nullptr) {
        return nullptr;
    }
    for (QAction *action : menu->actions()) {
        if (action->data().toString() == destinationId) {
            return action;
        }
    }
    return nullptr;
}

Track makeTrack(const QString &title)
{
    Track track;
    track.title = title;
    track.artistName = QStringLiteral("Artist");
    track.path = QStringLiteral("/music/%1.flac").arg(title);
    track.durationMs = 200000;
    return track;
}

}   // namespace

class ListeningHistoryPanelTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void offersEveryDestinationAndAnOverview();
    void theOverviewSummarizesAndDisablesMutations();
    void oneDestinationScopesCountsAndActions();
    void severalDestinationsAreScopedTogether();
    void theOverviewReportsDeliveryPerListen();
    void queueingSeveralDestinationsMarksEachOne();
    void clearingSeveralBacklogsClearsEachOne();
    void adoptingAChangedSetKeepsSurvivingPicks();
    void togglingADestinationDoesNotDismissTheMenu();
    void theEntryUnderTheCursorIsWashedInTheHighlight();
    void rolledBackBridgedClearAndQueueSelectedRestoresBoth();
    void rolledBackBridgedMultiDestinationClearRollsBackAllOnFailure();
    void themeSwitchRefreshesHistoryTablePalette();

private:
    std::unique_ptr<QTemporaryDir> m_dir;
    std::unique_ptr<LibraryReader> m_reader;
    std::unique_ptr<LibraryWriter> m_writer;
    QString m_readError;
    quint64 m_readRevision = 0;
    int pendingCount(const QString &destinationId);
    ScrobbleDestinationSet m_destinations;
    QString m_koitoId;

    std::unique_ptr<ListeningHistoryPanel> makePanel()
    {
        auto panel = std::make_unique<ListeningHistoryPanel>(m_reader.get(), m_writer.get(), m_destinations);
        const bool loaded = QTest::qWaitFor([&] {
            auto *view = panel->findChild<QTableView *>();
            return !m_readError.isEmpty() || (view && view->model()->rowCount() == 2
                && summaryText(panel.get()).contains(QStringLiteral("1/4 sent")));
        }, 10000);
        if (!loaded || !m_readError.isEmpty())
            QTest::qFail(qPrintable(m_readError.isEmpty() ? QStringLiteral("The panel did not load its listening history") : m_readError), __FILE__, __LINE__);
        return panel;
    }
};

void ListeningHistoryPanelTest::init()
{
    m_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_dir->isValid());
    const LibraryReader::Paths paths{
        StoreFixtureFile::at(m_dir->filePath(QStringLiteral("library.sqlite"))), StoreFixtureFile::at(m_dir->filePath(QStringLiteral("playlists.sqlite"))),
        StoreFixtureFile::at(m_dir->filePath(QStringLiteral("history.sqlite"))), m_dir->filePath(QStringLiteral("features.sqlite"))};
    m_destinations = ScrobbleDestinationConfig::defaults();
    m_koitoId = m_destinations.addCustom(QStringLiteral("Koito"), QStringLiteral("https://koito.example/1"), true);
    {
        Database library(QUuid::createUuid().toString());
        QVERIFY2(library.open(paths.library.path()), qPrintable(library.lastError()));
        PlaylistDatabase playlists(QUuid::createUuid().toString());
        QVERIFY2(playlists.open(paths.playlists.path()), qPrintable(playlists.lastError()));
        ListenHistoryStore history(paths.history.path());
        QVERIFY2(history.isOpen(), qPrintable(history.lastError()));
        // Two listens owed to Last.fm and Koito, with one delivered to Koito.
        const qint64 first = history.recordListen(makeTrack(QStringLiteral("One")), 1000,
                                                  {ListenHistoryStore::LastFm, m_koitoId});
        QVERIFY(first > 0);
        QVERIFY(history.recordListen(makeTrack(QStringLiteral("Two")), 2000,
                                     {ListenHistoryStore::LastFm, m_koitoId}) > 0);
        history.markSent(m_koitoId, {first});
        QCOMPARE(history.sentCount(m_koitoId), 1);
    }
    m_readError.clear();
    m_readRevision = 0;
    m_reader = std::make_unique<LibraryReader>(paths);
    m_writer = std::make_unique<LibraryWriter>(paths);
    connect(m_reader.get(), &LibraryReader::readFailed, this, [this](quint64, const QString &error) { m_readError = error; });
}

void ListeningHistoryPanelTest::cleanup()
{
    if (m_reader && m_writer) {
        QSignalSpy readerStopped(m_reader.get(), &LibraryReader::stopped);
        QSignalSpy writerStopped(m_writer.get(), &LibraryWriter::stopped);
        m_reader->stop();
        m_writer->stop();
        QVERIFY(QTest::qWaitFor([&] { return !readerStopped.isEmpty() && !writerStopped.isEmpty(); }, 10000));
    }
    m_reader.reset();
    m_writer.reset();
    m_dir.reset();
}

int ListeningHistoryPanelTest::pendingCount(const QString &destinationId)
{
    struct Reply { bool done = false; std::optional<int> count; };
    const auto reply = std::make_shared<Reply>();
    m_reader->read(this, ++m_readRevision, [destinationId](LibraryReader::Stores &stores) {
        return stores.history.pendingCount(destinationId);
    }, [reply](Async::Result<int> result) {
        if (result.ok()) reply->count = *result.value;
        reply->done = true;
    });
    if (!QTest::qWaitFor([reply] { return reply->done; }, 10000) || !reply->count) {
        QTest::qFail("The history reader did not return its pending count", __FILE__, __LINE__);
        return -1;
    }
    return *reply->count;
}

void ListeningHistoryPanelTest::offersEveryDestinationAndAnOverview()
{
    const auto panel = makePanel();
    auto *menu = panel->findChild<StickyMenu *>();
    QVERIFY(menu != nullptr);

    QStringList ids;
    for (QAction *action : menu->actions()) {
        if (action->isCheckable()) {
            ids << action->data().toString();
        }
    }
    QCOMPARE(ids.size(), m_destinations.items.size());
    QVERIFY(ids.contains(ScrobbleDestinationConfig::lastFmId()));
    QVERIFY(ids.contains(ScrobbleDestinationConfig::listenBrainzId()));
    QVERIFY(ids.contains(m_koitoId));

    // Nothing picked is the overview, and it is what the panel opens on.
    QVERIFY(button(panel.get(), QStringLiteral("All destinations")) != nullptr);
}

void ListeningHistoryPanelTest::theOverviewSummarizesAndDisablesMutations()
{
    const auto panel = makePanel();

    // Four obligations exist (Last.fm twice, Koito twice) and one has been
    // delivered, so the overview reads 1 of 4.
    QVERIFY(summaryText(panel.get()).contains(QStringLiteral("1/4 sent")));

    // The overview is read-only: no destination is named, so there is no
    // backlog to act on.
    QVERIFY(!button(panel.get(), QStringLiteral("Clear backlog"))->isEnabled());
    QVERIFY(!button(panel.get(), QStringLiteral("Retry pending"))->isEnabled());
    QVERIFY(!button(panel.get(), QStringLiteral("Scrobble selected"))->isEnabled());
}

void ListeningHistoryPanelTest::oneDestinationScopesCountsAndActions()
{
    const auto panel = makePanel();

    destinationAction(panel.get(), m_koitoId)->trigger();
    QCOMPARE(pendingCount(m_koitoId), 1);
    QTRY_VERIFY(summaryText(panel.get()).contains(QStringLiteral("Koito")));
    const QString koito = summaryText(panel.get());
    QVERIFY(koito.contains(QStringLiteral("Koito")));
    QVERIFY(koito.contains(QStringLiteral("1 pending")));
    QVERIFY(koito.contains(QStringLiteral("1 sent")));
    QVERIFY(button(panel.get(), QStringLiteral("Clear backlog"))->isEnabled());
    QVERIFY(button(panel.get(), QStringLiteral("Retry pending"))->isEnabled());

    // Official ListenBrainz was never owed these listens, so it has nothing to
    // clear or retry even though the history is full.
    destinationAction(panel.get(), m_koitoId)->trigger();
    destinationAction(panel.get(), ScrobbleDestinationConfig::listenBrainzId())->trigger();
    QTRY_VERIFY(summaryText(panel.get()).contains(QStringLiteral("0 pending")));
    QVERIFY(!button(panel.get(), QStringLiteral("Clear backlog"))->isEnabled());
    QVERIFY(!button(panel.get(), QStringLiteral("Retry pending"))->isEnabled());
}

void ListeningHistoryPanelTest::severalDestinationsAreScopedTogether()
{
    const auto panel = makePanel();

    destinationAction(panel.get(), m_koitoId)->trigger();
    destinationAction(panel.get(), ScrobbleDestinationConfig::lastFmId())->trigger();

    // Koito owes one and Last.fm owes two, so the pair owes three; only Koito's
    // single delivery has landed.
    QTRY_VERIFY(summaryText(panel.get()).contains(QStringLiteral("2 destinations")));
    const QString summary = summaryText(panel.get());
    QVERIFY(summary.contains(QStringLiteral("2 destinations")));
    QVERIFY(summary.contains(QStringLiteral("3 pending")));
    QVERIFY(summary.contains(QStringLiteral("1 sent")));
    QVERIFY(button(panel.get(), QStringLiteral("Clear backlog"))->isEnabled());
    QVERIFY(button(panel.get(), QStringLiteral("2 of 3 destinations")) != nullptr);
}

// The overview answers for every destination, so a listen owed to two and
// delivered to one reads as a ratio rather than as an empty cell.
void ListeningHistoryPanelTest::theOverviewReportsDeliveryPerListen()
{
    const auto panel = makePanel();
    auto *view = panel->findChild<QTableView *>();
    QVERIFY(view != nullptr);

    const int scrobbled = 5;
    QCOMPARE(view->model()->headerData(scrobbled, Qt::Horizontal).toString(), QStringLiteral("Scrobbled"));

    QStringList cells;
    for (int row = 0; row < view->model()->rowCount(); ++row) {
        cells << view->model()->index(row, scrobbled).data().toString();
    }
    QCOMPARE(cells.size(), 2);
    // "One" is owed to Last.fm and Koito and has reached Koito; "Two" is owed
    // to both and has reached neither.
    QVERIFY(cells.contains(QStringLiteral("1/2 sent")));
    QVERIFY(cells.contains(QStringLiteral("0/2 sent")));
}

void ListeningHistoryPanelTest::queueingSeveralDestinationsMarksEachOne()
{
    const auto panel = makePanel();

    // ListenBrainz was owed nothing; picking it beside Koito must queue the
    // listens it is missing without touching what Koito already has. Picking
    // reloads the table, which drops any selection, so the rows are chosen
    // after the destinations are.
    destinationAction(panel.get(), m_koitoId)->trigger();
    destinationAction(panel.get(), ScrobbleDestinationConfig::listenBrainzId())->trigger();
    QTRY_VERIFY(summaryText(panel.get()).contains(QStringLiteral("2 destinations")));
    panel->findChild<QTableView *>()->selectAll();

    QVERIFY(button(panel.get(), QStringLiteral("Scrobble selected"))->isEnabled());

    QList<QPair<QString, int>> changes;
    connect(panel.get(), &ListeningHistoryPanel::backlogChanged, panel.get(),
            [&changes](const QString &service, int count) { changes.append({service, count}); });
    button(panel.get(), QStringLiteral("Scrobble selected"))->click();

    QTRY_COMPARE(pendingCount(ScrobbleDestinationConfig::listenBrainzId()), 2);
    // Koito already owed both, so nothing there was queueable a second time.
    QCOMPARE(pendingCount(m_koitoId), 1);
    QTRY_COMPARE(changes.size(), 2);
}

void ListeningHistoryPanelTest::clearingSeveralBacklogsClearsEachOne()
{
    const auto panel = makePanel();
    destinationAction(panel.get(), m_koitoId)->trigger();
    destinationAction(panel.get(), ScrobbleDestinationConfig::lastFmId())->trigger();

    QCOMPARE(pendingCount(m_koitoId), 1);
    QCOMPARE(pendingCount(ScrobbleDestinationConfig::lastFmId()), 2);
    QTRY_VERIFY(summaryText(panel.get()).contains(QStringLiteral("3 pending")));
    button(panel.get(), QStringLiteral("Clear backlog"))->click();

    QTRY_COMPARE(pendingCount(m_koitoId), 0);
    QTRY_COMPARE(pendingCount(ScrobbleDestinationConfig::lastFmId()), 0);
}

void ListeningHistoryPanelTest::adoptingAChangedSetKeepsSurvivingPicks()
{
    const auto panel = makePanel();
    destinationAction(panel.get(), m_koitoId)->trigger();
    destinationAction(panel.get(), ScrobbleDestinationConfig::lastFmId())->trigger();

    // Koito is removed in the other tab; Last.fm keeps the pick it had, and
    // Koito is no longer offered or acted on.
    panel->setDestinations(ScrobbleDestinationConfig::defaults());

    QVERIFY(destinationAction(panel.get(), m_koitoId) == nullptr);
    QAction *lastFm = destinationAction(panel.get(), ScrobbleDestinationConfig::lastFmId());
    QVERIFY(lastFm != nullptr);
    QVERIFY(lastFm->isChecked());
    QVERIFY(button(panel.get(), QStringLiteral("Last.fm")) != nullptr);
}

void ListeningHistoryPanelTest::togglingADestinationDoesNotDismissTheMenu()
{
    StickyMenu menu;
    QAction *checkable = menu.addAction(QStringLiteral("Koito"));
    checkable->setCheckable(true);
    QAction *plain = menu.addAction(QStringLiteral("Show all destinations"));
    menu.show();
    QCoreApplication::processEvents();

    // A click, as the menu sees one: the press is what arms the release.
    const auto click = [&menu](QAction *action) {
        const QPoint at = menu.actionGeometry(action).center();
        for (const QEvent::Type type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            QMouseEvent event(type, QPointF(at), QPointF(menu.mapToGlobal(at)), Qt::LeftButton, Qt::LeftButton, {});
            QCoreApplication::sendEvent(&menu, &event);
        }
    };

    click(checkable);
    QVERIFY(checkable->isChecked());
    QVERIFY(menu.isVisible());

    click(checkable);
    QVERIFY(!checkable->isChecked());
    QVERIFY(menu.isVisible());

    // An entry that is not a toggle still acts and closes, as any menu entry does.
    bool acted = false;
    connect(plain, &QAction::triggered, this, [&acted]() { acted = true; });
    click(plain);
    QVERIFY(acted);
    QVERIFY(!menu.isVisible());
}

// The theme marks the entry under the cursor with a flat grey card of its own,
// which matches nothing else in the app. Painting the entry through the menu's
// style must put the palette's highlight there instead.
void ListeningHistoryPanelTest::theEntryUnderTheCursorIsWashedInTheHighlight()
{
    StickyMenu menu;
    QAction *entry = menu.addAction(QStringLiteral("Koito"));
    entry->setCheckable(true);

    QStyleOptionMenuItem option;
    option.rect = QRect(0, 0, 120, 24);
    option.state = QStyle::State_Enabled | QStyle::State_Selected;
    option.palette = QApplication::palette(&menu);
    option.text = entry->text();
    option.menuItemType = QStyleOptionMenuItem::Normal;

    QImage canvas(option.rect.size(), QImage::Format_ARGB32);
    canvas.fill(Qt::black);
    {
        QPainter painter(&canvas);
        menu.style()->drawControl(QStyle::CE_MenuItem, &option, &painter, &menu);
    }

    // The corner is fill, clear of the checkmark and the label.
    const QColor painted = canvas.pixelColor(2, 2);
    const QColor window = option.palette.color(QPalette::Window);
    const QColor accent = option.palette.color(QPalette::Highlight);

    // Checked against the palette rather than against the blend that produced
    // it: each channel has left the window colour, moved towards the accent,
    // and stopped short of it. That is what "a wash of the highlight" means,
    // and it fails for a grey card, for a full-strength fill, and for a blend
    // computed the wrong way round.
    const auto channels = [](const QColor &color) {
        return std::array<int, 3>{color.red(), color.green(), color.blue()};
    };
    const std::array<int, 3> from = channels(window);
    const std::array<int, 3> towards = channels(accent);
    const std::array<int, 3> got = channels(painted);
    bool moved = false;
    for (int index = 0; index < 3; ++index) {
        QVERIFY(got.at(index) >= std::min(from.at(index), towards.at(index)));
        QVERIFY(got.at(index) <= std::max(from.at(index), towards.at(index)));
        if (from.at(index) != towards.at(index)) {
            QVERIFY(std::abs(got.at(index) - from.at(index)) < std::abs(towards.at(index) - from.at(index)));
            moved = moved || got.at(index) != from.at(index);
        }
    }
    QVERIFY(moved);
}

void ListeningHistoryPanelTest::rolledBackBridgedClearAndQueueSelectedRestoresBoth()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const LibraryReader::Paths paths{
        StoreFixtureFile::at(dir.filePath(QStringLiteral("library.sqlite"))),
        StoreFixtureFile::at(dir.filePath(QStringLiteral("playlists.sqlite"))),
        StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite"))),
        dir.filePath(QStringLiteral("features.sqlite")),
        {},
        {StoreFixtureFile::at(deliveryPath), {}, /*legacyBridge=*/true}};
    const QString lastFm = ScrobbleDestinationConfig::lastFmId();
    const ScrobbleDestinationSet destinations = ScrobbleDestinationConfig::defaults();
    {
        Database library(QUuid::createUuid().toString());
        QVERIFY2(library.open(paths.library.path()), qPrintable(library.lastError()));
        PlaylistDatabase playlists(QUuid::createUuid().toString());
        QVERIFY2(playlists.open(paths.playlists.path()), qPrintable(playlists.lastError()));
        ListenHistoryStore history(paths.history.path());
        QVERIFY2(history.isOpen(), qPrintable(history.lastError()));
        const qint64 bridgedPending = history.recordListen(makeTrack(QStringLiteral("Bridged Pending")), 1000, {lastFm});
        const qint64 bridgedSent = history.recordListen(makeTrack(QStringLiteral("Bridged Sent")), 2000, {lastFm});
        const qint64 nativePending = history.recordListen(makeTrack(QStringLiteral("Native Pending")), 3000, {lastFm});
        QVERIFY(bridgedPending > 0 && bridgedSent > 0 && nativePending > 0);
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(bridgedPending, 1000, makeTrack(QStringLiteral("Bridged Pending")), lastFm, false));
        QVERIFY(delivery.seedLegacy(bridgedSent, 2000, makeTrack(QStringLiteral("Bridged Sent")), lastFm, true));
    }

    LibraryReader reader(paths);
    LibraryWriter writer(paths);
    auto stopWorkers = qScopeGuard([&] {
        QSignalSpy readerStopped(&reader, &LibraryReader::stopped);
        QSignalSpy writerStopped(&writer, &LibraryWriter::stopped);
        reader.stop();
        writer.stop();
        QVERIFY(QTest::qWaitFor([&] { return !readerStopped.isEmpty() && !writerStopped.isEmpty(); }, 10000));
    });

    ListeningHistoryPanel panel(&reader, &writer, destinations);
    QTRY_VERIFY(panel.findChild<QTableView *>()->model()->rowCount() == 3);
    destinationAction(&panel, lastFm)->trigger();
    QTRY_VERIFY(summaryText(&panel).contains(QStringLiteral("2 pending, 1 sent")));

    QString lastStatus;
    connect(&panel, &ListeningHistoryPanel::statusMessageRequested, &panel,
            [&lastStatus](const QString &msg, int) { lastStatus = msg; });

    button(&panel, QStringLiteral("Clear backlog"))->click();
    QTRY_VERIFY(summaryText(&panel).contains(QStringLiteral("0 pending, 1 sent")));

    panel.findChild<QTableView *>()->selectAll();
    auto *queueBtn = button(&panel, QStringLiteral("Scrobble selected"));
    QVERIFY(queueBtn != nullptr);
    QTRY_VERIFY(queueBtn->isEnabled());
    queueBtn->click();

    QTRY_VERIFY(summaryText(&panel).contains(QStringLiteral("2 pending, 1 sent")));
    QVERIFY2(lastStatus.contains(QStringLiteral("Marked 2 history listens")), qPrintable(lastStatus));
}

void ListeningHistoryPanelTest::rolledBackBridgedMultiDestinationClearRollsBackAllOnFailure()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
    const LibraryReader::Paths paths{
        StoreFixtureFile::at(dir.filePath(QStringLiteral("library.sqlite"))),
        StoreFixtureFile::at(dir.filePath(QStringLiteral("playlists.sqlite"))),
        StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite"))),
        dir.filePath(QStringLiteral("features.sqlite")),
        {},
        {StoreFixtureFile::at(deliveryPath), {}, /*legacyBridge=*/true}};
    const QString lastFm = ScrobbleDestinationConfig::lastFmId();
    const QString lb = ScrobbleDestinationConfig::listenBrainzId();
    const ScrobbleDestinationSet destinations = ScrobbleDestinationConfig::defaults();
    {
        Database library(QUuid::createUuid().toString());
        QVERIFY2(library.open(paths.library.path()), qPrintable(library.lastError()));
        PlaylistDatabase playlists(QUuid::createUuid().toString());
        QVERIFY2(playlists.open(paths.playlists.path()), qPrintable(playlists.lastError()));
        ListenHistoryStore history(paths.history.path());
        QVERIFY2(history.isOpen(), qPrintable(history.lastError()));
        const qint64 first = history.recordListen(makeTrack(QStringLiteral("First")), 1000, {lastFm, lb});
        const qint64 second = history.recordListen(makeTrack(QStringLiteral("Second")), 2000, {lastFm, lb});
        QVERIFY(first > 0 && second > 0);
        history.markSent(lb, {first});
        ScrobbleDeliveryStore delivery({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.seedLegacy(first, 1000, makeTrack(QStringLiteral("First")), lastFm, false));
        QVERIFY(delivery.seedLegacy(first, 1000, makeTrack(QStringLiteral("First")), lb, true));
        QVERIFY(delivery.seedLegacy(second, 2000, makeTrack(QStringLiteral("Second")), lb, false));
    }

    auto execDelivery = [&](const QString &sql) {
        const QString conn = QStringLiteral("panel-multi-clear-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(deliveryPath);
            if (db.open()) {
                QSqlQuery q(db);
                ok = q.exec(sql);
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        return ok;
    };

    LibraryReader reader(paths);
    LibraryWriter writer(paths);
    auto stopWorkers = qScopeGuard([&] {
        QSignalSpy readerStopped(&reader, &LibraryReader::stopped);
        QSignalSpy writerStopped(&writer, &LibraryWriter::stopped);
        reader.stop();
        writer.stop();
        QVERIFY(QTest::qWaitFor([&] { return !readerStopped.isEmpty() && !writerStopped.isEmpty(); }, 10000));
    });

    ListeningHistoryPanel panel(&reader, &writer, destinations);
    QTRY_VERIFY(panel.findChild<QTableView *>()->model()->rowCount() == 2);
    destinationAction(&panel, lastFm)->trigger();
    destinationAction(&panel, lb)->trigger();
    QTRY_VERIFY(summaryText(&panel).contains(QStringLiteral("3 pending, 1 sent")));

    QVERIFY(execDelivery(QStringLiteral(
        "CREATE TRIGGER reject_panel_lb_clear BEFORE UPDATE ON scrobble_delivery "
        "WHEN OLD.destination_id = 'listenbrainz' "
        "BEGIN SELECT RAISE(ABORT, 'simulated second destination failure'); END")));

    QSignalSpy writeFailed(&writer, &LibraryWriter::writeFailed);
    button(&panel, QStringLiteral("Clear backlog"))->click();
    QTRY_COMPARE(writeFailed.count(), 1);

    // Neither Last.fm nor ListenBrainz may have been partially cleared.
    {
        ListenHistoryStore inspect(paths.history.path(), ListenHistoryStore::Access::ReadOnly);
        QVERIFY(inspect.isOpen());
        QVERIFY(inspect.bindBridgedDeliveries(deliveryPath));
        QCOMPARE(inspect.pendingCount(lastFm), 2);
        QCOMPARE(inspect.pendingCount(lb), 1);
        QCOMPARE(inspect.sentCount(lb), 1);
    }

    QVERIFY(execDelivery(QStringLiteral("DROP TRIGGER reject_panel_lb_clear")));
    button(&panel, QStringLiteral("Clear backlog"))->click();
    QTRY_VERIFY(summaryText(&panel).contains(QStringLiteral("0 pending, 1 sent")));
}

void ListeningHistoryPanelTest::themeSwitchRefreshesHistoryTablePalette()
{
    const QPalette savedPalette = QApplication::palette();
    const auto restorePalette = qScopeGuard([&savedPalette]() {
        QApplication::setPalette(savedPalette);
    });

    QPalette darkPalette = savedPalette;
    darkPalette.setColor(QPalette::Window, QColor(28, 30, 34));
    darkPalette.setColor(QPalette::Base, QColor(22, 24, 28));
    darkPalette.setColor(QPalette::AlternateBase, QColor(32, 35, 40));
    darkPalette.setColor(QPalette::Text, QColor(235, 238, 242));
    darkPalette.setColor(QPalette::WindowText, QColor(235, 238, 242));
    darkPalette.setColor(QPalette::Highlight, QColor(62, 132, 224));
    QApplication::setPalette(darkPalette);

    auto panel = makePanel();
    QVERIFY(panel != nullptr);
    auto *view = panel->findChild<QTableView *>();
    QVERIFY(view != nullptr);
    QCOMPARE(view->palette().color(QPalette::Base), darkPalette.color(QPalette::Base));

    QPalette lightPalette = savedPalette;
    lightPalette.setColor(QPalette::Window, QColor(244, 245, 247));
    lightPalette.setColor(QPalette::Base, QColor(255, 255, 255));
    lightPalette.setColor(QPalette::AlternateBase, QColor(240, 242, 245));
    lightPalette.setColor(QPalette::Text, QColor(24, 26, 30));
    lightPalette.setColor(QPalette::WindowText, QColor(24, 26, 30));
    lightPalette.setColor(QPalette::Highlight, QColor(42, 114, 214));
    QApplication::setPalette(lightPalette);
    QEvent themeEvt(QEvent::ThemeChange);
    QApplication::sendEvent(panel.get(), &themeEvt);
    QCoreApplication::processEvents();

    QCOMPARE(view->palette().color(QPalette::Base), lightPalette.color(QPalette::Base));
    QCOMPARE(view->palette().color(QPalette::Text), lightPalette.color(QPalette::Text));
    QCOMPARE(view->palette().color(QPalette::Inactive, QPalette::Highlight),
             lightPalette.color(QPalette::Active, QPalette::Highlight));
}

// The menus take their hover treatment from the application style, installed
// here exactly as the application installs it.
int main(int argc, char **argv)
{
    QApplication application(argc, argv);
    MenuHighlightStyle::installAsApplicationStyle(MenuHighlightStyle::Emphasis::Soft);
    ListeningHistoryPanelTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_listening_history_panel.moc"
