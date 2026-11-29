#include "StoreFixtureFile.h"
#include "db/PlaylistDatabase.h"
#include "db/Database.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "scrobble/ListenHistoryStore.h"
#include "ui/HeaderLabelStyle.h"
#include "ui/PlaylistView.h"
#include "ui/TrackClipboard.h"
#include "ui/TableViewState.h"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <algorithm>
#include <QBrush>
#include <QDateTime>
#include <functional>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QListWidget>
#include <QMenu>
#include <QMetaObject>
#include <QSignalSpy>
#include <QScrollBar>
#include <QSplitter>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTableView>
#include <QHeaderView>
#include <QHash>
#include <QSet>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUuid>

namespace {

class PlaylistServices final {
public:
    PlaylistServices(const QString &root, const PlaylistDatabase &playlists)
        : m_paths{StoreFixtureFile::at(QDir(root).filePath(QStringLiteral("library.sqlite"))),
                  StoreFixtureFile::at(QDir(root).filePath(QStringLiteral("playlists.sqlite"))),
                  StoreFixtureFile::at(QDir(root).filePath(QStringLiteral("history.sqlite"))),
                  QDir(root).filePath(QStringLiteral("features.sqlite"))},
          m_library(QUuid::createUuid().toString()), m_history(m_paths.history.path()),
          m_reader(m_paths), m_writer(m_paths)
    {
        m_open = m_library.open(m_paths.library.path()) && m_history.isOpen();
        if (!m_open) return;
        for (const auto &playlist : playlists.playlists()) {
            for (const auto &item : playlists.items(playlist.id)) {
                if (item.trackPath.isEmpty()) continue;
                Track track;
                track.path = item.trackPath;
                track.parentDir = QFileInfo(item.trackPath).absolutePath();
                track.filename = QFileInfo(item.trackPath).fileName();
                track.title = item.titleSnapshot.isNull() ? QStringLiteral("") : item.titleSnapshot;
                track.artistName = item.artistSnapshot.isNull() ? QStringLiteral("") : item.artistSnapshot;
                track.albumArtistName = track.artistName;
                track.albumTitle = item.albumSnapshot.isNull() ? QStringLiteral("") : item.albumSnapshot;
                track.durationMs = item.durationMs;
                m_open = m_library.upsertTrack(track) && m_open;
            }
        }
    }
    ~PlaylistServices()
    {
        bool readerStopped = false;
        bool writerStopped = false;
        QObject::connect(&m_reader, &LibraryReader::stopped, &m_context, [&readerStopped] { readerStopped = true; });
        QObject::connect(&m_writer, &LibraryWriter::stopped, &m_context, [&writerStopped] { writerStopped = true; });
        m_reader.stop(); m_writer.stop();
        if (!QTest::qWaitFor([&] { return readerStopped && writerStopped; }, 10000))
            QTest::qFail("Playlist workers did not stop", __FILE__, __LINE__);
    }
    bool isOpen() const { return m_open; }
    bool attach(PlaylistView &view)
    {
        if (!m_open) return false;
        view.setLibraryServices(&m_reader, &m_writer);
        return waitForSelector(view);
    }
    bool waitForSelector(PlaylistView &view) const
    {
        auto *header = view.findChild<QLabel *>(QStringLiteral("PlaylistHeader"));
        return header && QTest::qWaitFor([header] { return header->toolTip().isEmpty(); }, 10000);
    }
private:
    LibraryReader::Paths m_paths;
    Database m_library;
    ListenHistoryStore m_history;
    LibraryReader m_reader;
    LibraryWriter m_writer;
    QObject m_context;
    bool m_open = false;
};

QTableView *itemTable(PlaylistView &view)
{
    return view.findChild<QTableView *>(QStringLiteral("PlaylistItemTable"));
}

QString identityAt(const QTableView &table, int row)
{
    return row >= 0 && row < table.model()->rowCount()
        ? table.model()->index(row, 0).data(TableViewState::IdentityRole).toString()
        : QString();
}

QSet<QString> selectedIdentities(const QTableView &table)
{
    QSet<QString> identities;
    if (const QItemSelectionModel *selection = table.selectionModel(); selection != nullptr) {
        for (const QModelIndex &index : selection->selectedRows(0)) {
            const QString identity = identityAt(table, index.row());
            if (!identity.isEmpty()) {
                identities.insert(identity);
            }
        }
    }
    return identities;
}

QString currentIdentity(const QTableView &table)
{
    return table.currentIndex().isValid() ? identityAt(table, table.currentIndex().row()) : QString();
}

QPair<QString, int> topAnchor(const QTableView &table)
{
    if (table.viewport() == nullptr || table.viewport()->rect().isEmpty()) {
        return {};
    }
    const QModelIndex top = table.indexAt(table.viewport()->rect().topLeft());
    return top.isValid() ? qMakePair(identityAt(table, top.row()), table.visualRect(top).top()) : QPair<QString, int>();
}

QHash<QString, int> rowsByIdentity(const QTableView &table)
{
    QHash<QString, int> rows;
    for (int row = 0; row < table.model()->rowCount(); ++row) {
        const QString identity = identityAt(table, row);
        if (!identity.isEmpty()) {
            rows.insert(identity, row);
        }
    }
    return rows;
}

void establishState(QTableView &table, const QVector<int> &selectedRows, int currentRow, int anchorRow)
{
    table.setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    QItemSelectionModel *selection = table.selectionModel();
    QVERIFY(selection != nullptr);
    selection->clearSelection();
    for (const int row : selectedRows) {
        selection->select(table.model()->index(row, 0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
    }
    selection->setCurrentIndex(table.model()->index(currentRow, 0), QItemSelectionModel::NoUpdate);
    table.scrollTo(table.model()->index(anchorRow, 0), QAbstractItemView::PositionAtTop);
    table.verticalScrollBar()->setValue(table.verticalScrollBar()->value() + 7);
    QCoreApplication::processEvents();
}

QVector<qint64> addItems(PlaylistDatabase &db, qint64 playlistId, int count,
                         const std::function<QString(int)> &titleFor)
{
    QVector<qint64> ids;
    ids.reserve(count);
    for (int i = 0; i < count; ++i) {
        PlaylistItem item;
        item.titleSnapshot = titleFor(i);
        item.artistSnapshot = QStringLiteral("Artist %1").arg(i);
        ids.push_back(db.addItem(playlistId, item));
    }
    return ids;
}

} // namespace

class PlaylistViewTest : public QObject {
    Q_OBJECT

private slots:
    void demoTrackMatchesArtistAndTitleAcrossFields()
    {
        QTemporaryDir temporary;
        PlaylistDatabase db(QStringLiteral("demo-match"));
        QVERIFY(db.open(temporary.filePath(QStringLiteral("playlists.sqlite"))));
        const auto id = db.createPlaylist(QStringLiteral("Forza"));
        PlaylistItem item;
        item.titleSnapshot = QStringLiteral("Hurricane");
        item.artistSnapshot = QStringLiteral("Another Artist");
        QVERIFY(db.addItem(id, item) > 0);
        item.artistSnapshot = QStringLiteral("The Asteroids Galaxy Tour");
        QVERIFY(db.addItem(id, item) > 0);
        PlaylistServices services(temporary.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        QVERIFY(services.attach(view));
        view.selectForDemo(QStringLiteral("Forza"), QStringLiteral("the asteroids galaxy tour hurricane"));
        QTRY_COMPARE(itemTable(view)->currentIndex().row(), 1);
    }

    void inactivePlaylistSelectionUsesReadableText()
    {
        QTemporaryDir temporary;
        PlaylistDatabase db(QStringLiteral("demo-selection-colors"));
        QVERIFY(db.open(temporary.filePath(QStringLiteral("playlists.sqlite"))));
        const auto id = db.createPlaylist(QStringLiteral("Selected playlist"));
        PlaylistItem item;
        item.titleSnapshot = QStringLiteral("Track");
        QVERIFY(db.addItem(id, item) > 0);
        PlaylistServices services(temporary.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        QVERIFY(services.attach(view));
        view.resize(800, 400);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectForDemo(QStringLiteral("Selected playlist"), QStringLiteral("Track"));
        QCoreApplication::processEvents();
        auto *list = view.findChild<QListWidget *>(QStringLiteral("PlaylistList"));
        QVERIFY(list != nullptr);
        QTRY_VERIFY(itemTable(view)->hasFocus());
        QStyleOptionViewItem option;
        option.initFrom(list);
        option.widget = list;
        option.rect = QRect(0, 0, 240, 44);
        option.state |= QStyle::State_Selected;
        option.palette.setColor(QPalette::Base, Qt::white);
        option.palette.setColor(QPalette::Text, Qt::black);
        option.palette.setColor(QPalette::Highlight, QColor(40, 100, 200));
        option.palette.setColor(QPalette::HighlightedText, Qt::white);
        QImage rendered(option.rect.size(), QImage::Format_ARGB32_Premultiplied);
        rendered.fill(Qt::white);
        QPainter painter(&rendered);
        list->itemDelegate()->paint(&painter, option, list->model()->index(0, 0));
        painter.end();
        int darkPixels = 0;
        for (int y = 0; y < rendered.height(); ++y) {
            for (int x = 0; x < rendered.width(); ++x) {
                if (rendered.pixelColor(x, y).lightness() < 80) ++darkPixels;
            }
        }
        QVERIFY2(darkPixels > 20, "Inactive playlist names must use dark text on the pale selected fill");
    }

    void splitterSizesRoundTripThroughViewSettings()
    {
        PlaylistView first;
        first.resize(900, 420);
        first.show();
        QVERIFY(QTest::qWaitForWindowExposed(&first));

        auto *firstSplitter = first.findChild<QSplitter *>();
        QVERIFY(firstSplitter != nullptr);
        // Simulate a real user drag: splitterMoved is the only path that updates
        // the persisted sizes. A bare setSizes() must NOT persist (that's how
        // programmatic redistributions stay out of settings).
        firstSplitter->setSizes({210, 690});
        QVERIFY(QMetaObject::invokeMethod(firstSplitter, "splitterMoved",
                                          Q_ARG(int, 210),
                                          Q_ARG(int, 1)));
        QCoreApplication::processEvents();
        const QList<int> draggedSizes = firstSplitter->sizes();
        QVERIFY(draggedSizes.size() == 2);
        QVERIFY(draggedSizes.at(0) >= 180);

        const QJsonObject saved = QJsonDocument::fromJson(first.viewSettingsJson().toUtf8()).object();
        const QJsonArray savedSizes = saved.value(QStringLiteral("splitter")).toArray();
        QCOMPARE(savedSizes.size(), 2);
        QCOMPARE(savedSizes.at(0).toInt(), draggedSizes.at(0));
        QCOMPARE(savedSizes.at(1).toInt(), draggedSizes.at(1));

        PlaylistView second;
        second.resize(900, 420);
        second.show();
        QVERIFY(QTest::qWaitForWindowExposed(&second));
        second.applyViewSettingsJson(first.viewSettingsJson());
        QCoreApplication::processEvents();

        auto *secondSplitter = second.findChild<QSplitter *>();
        QVERIFY(secondSplitter != nullptr);
        QCOMPARE(secondSplitter->sizes(), draggedSizes);
    }

    void programmaticSetSizesDoesNotPersist()
    {
        PlaylistView view;
        view.resize(900, 420);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));

        auto *splitter = view.findChild<QSplitter *>();
        QVERIFY(splitter != nullptr);

        // A bare setSizes() (no splitterMoved) must leave the persisted sizes
        // untouched — only a real user drag updates them. The persisted value
        // stays at the constructor default (269 / remainder).
        splitter->setSizes({500, 400});
        QCoreApplication::processEvents();

        const QJsonObject saved = QJsonDocument::fromJson(view.viewSettingsJson().toUtf8()).object();
        const QJsonArray savedSizes = saved.value(QStringLiteral("splitter")).toArray();
        QCOMPARE(savedSizes.size(), 2);
        QCOMPARE(savedSizes.at(0).toInt(), 269);
    }

    void unstableSplitterSizesAreIgnoredOnRestore()
    {
        // A degenerate stored distribution (one pane below its minimum) must
        // never be restored — it would shrink the playlist list to a sliver.
        const QJsonObject root{{QStringLiteral("splitter"),
                                QJsonArray{10, 2000}}};
        PlaylistView view;
        view.resize(900, 420);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.applyViewSettingsJson(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
        QCoreApplication::processEvents();

        auto *splitter = view.findChild<QSplitter *>();
        QVERIFY(splitter != nullptr);
        QVERIFY(splitter->sizes().at(0) >= 180);
    }

    void defaultPlaylistListWidthIs269Pixels()
    {
        PlaylistView view;
        const QJsonObject saved = QJsonDocument::fromJson(view.viewSettingsJson().toUtf8()).object();
        const QJsonArray savedSizes = saved.value(QStringLiteral("splitter")).toArray();
        QCOMPARE(savedSizes.size(), 2);
        QCOMPARE(savedSizes.at(0).toInt(), 269);
    }

    void movingSplitterEmitsViewSettingsChanged()
    {
        PlaylistView view;
        view.resize(900, 420);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));

        auto *splitter = view.findChild<QSplitter *>();
        QVERIFY(splitter != nullptr);
        QSignalSpy spy(&view, &PlaylistView::viewSettingsChanged);

        QVERIFY(QMetaObject::invokeMethod(splitter, "splitterMoved",
                                          Q_ARG(int, 320),
                                          Q_ARG(int, 1)));
        QCoreApplication::processEvents();

        QVERIFY(spy.count() > 0);
    }

    void savedQueuesSitBelowFlexibleSpacer()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        QVERIFY(db.createPlaylist(QStringLiteral("Daily")) > 0);
        QVERIFY(db.createPlaylist(QStringLiteral("Archive")) > 0);

        SavedQueuePlaylistEntry queue;
        queue.id = QStringLiteral("queue:one");
        queue.name = QStringLiteral("saved queue 1");
        queue.savedAt = 1781460895;
        const QString expectedMeta = QDateTime::fromSecsSinceEpoch(queue.savedAt)
                                         .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss"));

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(320, 420);
        QVERIFY(services.attach(view));
        view.setSavedQueueEntries({queue});
        QVERIFY(services.waitForSelector(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QCoreApplication::processEvents();

        auto *list = view.findChild<QListWidget *>();
        QVERIFY(list != nullptr);
        QCOMPARE(list->item(0)->text(), QStringLiteral("Archive"));
        QCOMPARE(list->item(1)->text(), QStringLiteral("Daily"));
        QCOMPARE(list->item(2)->text(), QString());
        QVERIFY(list->item(2)->sizeHint().height() > 100);
        QCOMPARE(list->item(3)->text(), QStringLiteral("Saved queues"));
        QCOMPARE(list->item(4)->text(), QStringLiteral("saved queue 1"));
        QCOMPARE(list->item(4)->data(Qt::UserRole + 8).toString(), expectedMeta);
    }

    void savedQueueGroupsAreOrderedAndFoldedByDefault()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-groups-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        QVERIFY(db.createPlaylist(QStringLiteral("Daily")) > 0);

        const auto makeQueue = [](const QString &id, SavedQueuePlaylistEntry::Kind kind) {
            SavedQueuePlaylistEntry queue;
            queue.id = id;
            queue.name = id;
            queue.savedAt = 1781460895;
            queue.kind = kind;
            return queue;
        };
        // Deliberately scrambled input order: the view groups and orders them
        // manual → auto → radio regardless.
        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(320, 420);
        QVERIFY(services.attach(view));
        view.setSavedQueueEntries({
            makeQueue(QStringLiteral("radio-1"), SavedQueuePlaylistEntry::Kind::Radio),
            makeQueue(QStringLiteral("manual-1"), SavedQueuePlaylistEntry::Kind::Manual),
            makeQueue(QStringLiteral("auto-1"), SavedQueuePlaylistEntry::Kind::Auto),
        });
        QVERIFY(services.waitForSelector(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));

        auto *list = view.findChild<QListWidget *>();
        QVERIFY(list != nullptr);
        // 0: playlist, 1: spacer, then three headers each followed by their entry.
        QCOMPARE(list->item(0)->text(), QStringLiteral("Daily"));
        QCOMPARE(list->item(2)->text(), QStringLiteral("Saved queues"));
        QCOMPARE(list->item(3)->text(), QStringLiteral("manual-1"));
        QCOMPARE(list->item(4)->text(), QStringLiteral("Auto-saved"));
        QCOMPARE(list->item(5)->text(), QStringLiteral("auto-1"));
        QCOMPARE(list->item(6)->text(), QStringLiteral("Radio sessions"));
        QCOMPARE(list->item(7)->text(), QStringLiteral("radio-1"));
        // Entries are folded away by default; the headers stay visible and
        // paint a folded chevron plus the group size.
        QVERIFY(list->item(3)->isHidden());
        QVERIFY(list->item(5)->isHidden());
        QVERIFY(list->item(7)->isHidden());
        QVERIFY(!list->item(2)->isHidden());
        QCOMPARE(list->item(2)->data(Qt::UserRole + 1).toString(), QStringLiteral("▸ Saved queues (1)"));
    }

    void unfoldedQueueGroupsPersistInViewSettings()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-unfold-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        QVERIFY(db.createPlaylist(QStringLiteral("Daily")) > 0);

        SavedQueuePlaylistEntry queue;
        queue.id = QStringLiteral("manual-1");
        queue.name = queue.id;
        queue.kind = SavedQueuePlaylistEntry::Kind::Manual;

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        const QJsonObject root{{QStringLiteral("unfoldedQueueGroups"),
                                QJsonArray{QStringLiteral("manual")}}};
        view.applyViewSettingsJson(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
        QVERIFY(services.attach(view));
        view.setSavedQueueEntries({queue});
        QVERIFY(services.waitForSelector(view));

        auto *list = view.findChild<QListWidget *>();
        QVERIFY(list != nullptr);
        QCOMPARE(list->item(3)->text(), QStringLiteral("manual-1"));
        QVERIFY(!list->item(3)->isHidden());

        const QJsonObject saved = QJsonDocument::fromJson(view.viewSettingsJson().toUtf8()).object();
        const QJsonArray unfolded = saved.value(QStringLiteral("unfoldedQueueGroups")).toArray();
        QCOMPARE(unfolded.size(), 1);
        QCOMPARE(unfolded.first().toString(), QStringLiteral("manual"));
    }

    void headerShowsOnlyWhenSelectedNameOverflowsSidebar()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-header-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 shortId = db.createPlaylist(QStringLiteral("Short"));
        const QString longName = QStringLiteral("A very long playlist name that cannot possibly fit the sidebar width");
        const qint64 longId = db.createPlaylist(longName);
        QVERIFY(shortId > 0 && longId > 0);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 420);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));

        auto *header = view.findChild<QLabel *>(QStringLiteral("PlaylistHeader"));
        QVERIFY(header != nullptr);

        view.selectPlaylist(shortId);
        QTRY_COMPARE(view.currentPlaylistId(), shortId);
        QTRY_VERIFY(header->isHidden());

        view.selectPlaylist(longId);
        QTRY_COMPARE(view.currentPlaylistId(), longId);
        QTRY_VERIFY(!header->isHidden());
        QVERIFY(header->text().contains(longName));
    }

    void tracklistScrollAndSelectionSurvivePlaylistRefresh()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-state-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Long list"));
        QVERIFY(playlistId > 0);
        qint64 selectedId = 0;
        for (int i = 0; i < 80; ++i) {
            PlaylistItem item;
            item.titleSnapshot = QStringLiteral("Track %1").arg(i);
            const qint64 id = db.addItem(playlistId, item);
            QVERIFY(id > 0);
            if (i == 50) {
                selectedId = id;
            }
        }

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 220);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectItemById(selectedId);
        auto *table = view.findChild<QTableView *>();
        QVERIFY(table != nullptr);
        table->verticalScrollBar()->setValue(35);
        const int scrollBefore = table->verticalScrollBar()->value();
        QVERIFY(scrollBefore > 0);

        // MainWindow refreshes the selector whenever returning to key-5.
        view.reloadPlaylists();
        QVERIFY(services.waitForSelector(view));
        QCoreApplication::processEvents();

        QCOMPARE(table->verticalScrollBar()->value(), scrollBefore);
        QVERIFY(table->currentIndex().isValid());
        QCOMPARE(table->currentIndex().row(), 50);
    }

    void searchUsesTheShownPlaylistsRows()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-search-switch-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 firstId = db.createPlaylist(QStringLiteral("First"));
        const qint64 secondId = db.createPlaylist(QStringLiteral("Second"));
        QVERIFY(firstId > 0 && secondId > 0);
        PlaylistItem firstItem;
        firstItem.titleSnapshot = QStringLiteral("Alpha");
        QVERIFY(db.addItem(firstId, firstItem) > 0);
        PlaylistItem otherItem;
        otherItem.titleSnapshot = QStringLiteral("Beta");
        QVERIFY(db.addItem(secondId, otherItem) > 0);
        PlaylistItem secondMatch;
        secondMatch.titleSnapshot = QStringLiteral("Alpha");
        const qint64 secondMatchId = db.addItem(secondId, secondMatch);
        QVERIFY(secondMatchId > 0);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 320);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(firstId);
        QTRY_COMPARE(view.currentPlaylistId(), firstId);
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        QTRY_COMPARE(table->model()->rowCount(), 1);
        auto *edit = view.findChild<QLineEdit *>();
        QVERIFY(edit != nullptr);

        table->setFocus(Qt::OtherFocusReason);
        QTest::keyClick(table, Qt::Key_Slash);
        QTest::keyClicks(edit, QStringLiteral("Alpha"));
        QTRY_COMPARE(table->currentIndex().row(), 0);

        view.selectPlaylist(secondId);
        QTRY_COMPARE(view.currentPlaylistId(), secondId);
        QTRY_COMPARE(identityAt(*table, 1), QStringLiteral("item:%1").arg(secondMatchId));

        QTest::keyClick(edit, Qt::Key_Escape); // clears the query
        QTest::keyClick(edit, Qt::Key_Escape); // dismisses the bar
        QVERIFY(!edit->isVisible());
        table->setFocus(Qt::OtherFocusReason);
        QTest::keyClick(table, Qt::Key_Slash);
        QTest::keyClicks(edit, QStringLiteral("Alpha"));
        QTRY_COMPARE(table->currentIndex().row(), 1);
    }

    void tracklistIdentityStateSurvivesDatabaseReorder()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-reorder-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Reordered"));
        QVERIFY(playlistId > 0);
        const QVector<qint64> ids = addItems(db, playlistId, 80, [](int i) {
            return QStringLiteral("Track %1").arg(i, 3, 10, QLatin1Char('0'));
        });
        QCOMPARE(ids.size(), 80);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 220);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(playlistId);
        QCoreApplication::processEvents();
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        establishState(*table, {10, 30, 60}, 45, 25);

        const QSet<QString> selectedBefore = selectedIdentities(*table);
        const QString currentBefore = currentIdentity(*table);
        const QPair<QString, int> anchorBefore = topAnchor(*table);
        const QHash<QString, int> rowsBefore = rowsByIdentity(*table);
        QVERIFY(selectedBefore.size() >= 3);
        QVERIFY(!currentBefore.isEmpty());
        QVERIFY(!anchorBefore.first.isEmpty());

        QVector<qint64> reversed = ids;
        std::reverse(reversed.begin(), reversed.end());
        QVERIFY(db.reorderItems(playlistId, reversed));
        QSignalSpy reloaded(&view, &PlaylistView::viewSettingsChanged);
        view.reloadItems();
        QVERIFY(QTest::qWaitFor([&reloaded] { return !reloaded.isEmpty(); }, 10000));
        // The cached rows paint immediately; wait for the refreshed order.
        QTRY_VERIFY(rowsByIdentity(*table).value(currentBefore) != rowsBefore.value(currentBefore));
        QCoreApplication::processEvents();

        const QHash<QString, int> rowsAfter = rowsByIdentity(*table);
        QCOMPARE(selectedIdentities(*table), selectedBefore);
        QCOMPARE(currentIdentity(*table), currentBefore);
        QCOMPARE(topAnchor(*table), anchorBefore);
        for (const QString &identity : selectedBefore) {
            QVERIFY(rowsAfter.value(identity) != rowsBefore.value(identity));
        }
        QVERIFY(rowsAfter.value(currentBefore) != rowsBefore.value(currentBefore));
        QVERIFY(rowsAfter.value(anchorBefore.first) != rowsBefore.value(anchorBefore.first));
    }

    void tracklistSortResetPreservesIdentityState()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-sort-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Sorted"));
        QVERIFY(playlistId > 0);
        const QVector<qint64> ids = addItems(db, playlistId, 60, [](int i) {
            return QStringLiteral("Title %1").arg(59 - i, 3, 10, QLatin1Char('0'));
        });
        QCOMPARE(ids.size(), 60);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 220);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(playlistId);
        QCoreApplication::processEvents();
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        establishState(*table, {5, 20, 50}, 35, 12);
        const QSet<QString> selectedBefore = selectedIdentities(*table);
        const QString currentBefore = currentIdentity(*table);
        const QPair<QString, int> anchorBefore = topAnchor(*table);
        const QHash<QString, int> rowsBefore = rowsByIdentity(*table);

        QVERIFY(QMetaObject::invokeMethod(table->horizontalHeader(), "sectionClicked",
                                          Qt::DirectConnection, Q_ARG(int, 1)));
        QCoreApplication::processEvents();

        const QHash<QString, int> rowsAfter = rowsByIdentity(*table);
        QCOMPARE(selectedIdentities(*table), selectedBefore);
        QCOMPARE(currentIdentity(*table), currentBefore);
        QCOMPARE(topAnchor(*table), anchorBefore);
        for (const QString &identity : selectedBefore) {
            QVERIFY(rowsAfter.value(identity) != rowsBefore.value(identity));
        }
        QVERIFY(rowsAfter.value(currentBefore) != rowsBefore.value(currentBefore));
        QVERIFY(rowsAfter.value(anchorBefore.first) != rowsBefore.value(anchorBefore.first));
    }

    void streamingImportRefreshPreservesIdentityState()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-stream-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Streaming"));
        QVERIFY(playlistId > 0);
        const QVector<qint64> ids = addItems(db, playlistId, 60, [](int i) {
            return QStringLiteral("Item %1").arg(i, 3, 10, QLatin1Char('0'));
        });
        QCOMPARE(ids.size(), 60);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 220);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(playlistId);
        QCoreApplication::processEvents();
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        QVERIFY(QMetaObject::invokeMethod(table->horizontalHeader(), "sectionClicked",
                                          Qt::DirectConnection, Q_ARG(int, 1)));
        QCoreApplication::processEvents();
        establishState(*table, {15, 40}, 30, 20);
        const QSet<QString> selectedBefore = selectedIdentities(*table);
        const QString currentBefore = currentIdentity(*table);
        const QPair<QString, int> anchorBefore = topAnchor(*table);
        const QHash<QString, int> rowsBefore = rowsByIdentity(*table);

        PlaylistItem item;
        item.titleSnapshot = QStringLiteral("Aardvark");
        const auto appended = db.appendItemsWithRows(playlistId, {item});
        QCOMPARE(appended.size(), 1);
        view.appendImportedItems(playlistId, appended);
        QCoreApplication::processEvents();

        const QHash<QString, int> rowsAfter = rowsByIdentity(*table);
        QCOMPARE(selectedIdentities(*table), selectedBefore);
        QCOMPARE(currentIdentity(*table), currentBefore);
        QCOMPARE(topAnchor(*table), anchorBefore);
        for (const QString &identity : selectedBefore) {
            QVERIFY(rowsAfter.value(identity) != rowsBefore.value(identity));
        }
        QVERIFY(rowsAfter.value(currentBefore) != rowsBefore.value(currentBefore));
        QVERIFY(rowsAfter.value(anchorBefore.first) != rowsBefore.value(anchorBefore.first));
    }

    void reorderKeysKeepFocusSoTheyChain()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-reorder-focus-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Reorderable"));
        QVERIFY(playlistId > 0);
        QCOMPARE(addItems(db, playlistId, 4, [](int i) { return QStringLiteral("Track %1").arg(i); }).size(), 4);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 260);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(playlistId);
        QTRY_COMPARE(view.currentPlaylistId(), playlistId);
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        QTRY_COMPARE(table->model()->rowCount(), 4);
        table->setFocus(Qt::OtherFocusReason);
        QTRY_VERIFY(table->hasFocus());
        establishState(*table, {0}, 0, 0);

        const QString moving = identityAt(*table, 0);
        QTest::keyClick(table, Qt::Key_N, Qt::ShiftModifier);
        QTRY_COMPARE(identityAt(*table, 1), moving);
        QTRY_VERIFY(table->hasFocus());

        // The second press must reach the table again, not whatever widget the
        // disabled table handed focus to.
        QTest::keyClick(table, Qt::Key_N, Qt::ShiftModifier);
        QTRY_COMPARE(identityAt(*table, 2), moving);
        QVERIFY(table->hasFocus());
    }

    void switchingPlaylistsKeepsDeletionOnTheShownPlaylist()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-switch-delete-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 firstId = db.createPlaylist(QStringLiteral("First"));
        const qint64 secondId = db.createPlaylist(QStringLiteral("Second"));
        QVERIFY(firstId > 0 && secondId > 0);
        QCOMPARE(addItems(db, firstId, 2, [](int i) { return QStringLiteral("First %1").arg(i); }).size(), 2);
        const QVector<qint64> secondIds = addItems(db, secondId, 2, [](int i) { return QStringLiteral("Second %1").arg(i); });
        QCOMPARE(secondIds.size(), 2);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 260);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(firstId);
        QTRY_COMPARE(view.currentPlaylistId(), firstId);
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        QTRY_COMPARE(identityAt(*table, 0), QStringLiteral("item:%1").arg(db.items(firstId).first().id));

        // No event processing: the selector snapshot already holds Second's rows.
        view.selectPlaylist(secondId);
        QCOMPARE(identityAt(*table, 0), QStringLiteral("item:%1").arg(secondIds.first()));

        establishState(*table, {0}, 0, 0);
        QTest::keyClick(table, Qt::Key_D, Qt::ControlModifier);
        QTRY_COMPARE(db.items(secondId).size(), 1);
        QCOMPARE(db.items(firstId).size(), 2);
    }

    void playlistAndHistoryWritesDoNotWaitForALibraryLock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const LibraryReader::Paths paths{
            StoreFixtureFile::at(dir.filePath(QStringLiteral("library.sqlite"))),
            StoreFixtureFile::at(dir.filePath(QStringLiteral("playlists.sqlite"))),
            StoreFixtureFile::at(dir.filePath(QStringLiteral("history.sqlite"))),
            dir.filePath(QStringLiteral("features.sqlite"))};
        LibraryWriter writer(paths);
        QSignalSpy stopped(&writer, &LibraryWriter::stopped);

        struct Completion { bool done = false; bool ok = false; QString error; };
        const auto run = [&writer](LibraryWriter::StoreMask stores,
                                   std::function<bool(LibraryWriter::Stores &, QString &)> batch) {
            auto result = std::make_shared<Completion>();
            writer.write(&writer, 0, stores, std::move(batch),
                         [result](Async::Result<bool> reply) {
                             result->ok = reply.ok();
                             if (!reply.ok()) result->error = reply.error.message;
                             result->done = true;
                         });
            if (!QTest::qWaitFor([&result] { return result->done; }, 20000)) {
                result->error = QStringLiteral("The writer did not complete");
            }
            return *result;
        };

        // Open and migrate all three stores before another connection pins the
        // library's write lock.
        const Completion seeded = run(
            LibraryWriter::Store::Playlists | LibraryWriter::Store::History,
            [](LibraryWriter::Stores &stores, QString &) {
                return stores.playlists.createPlaylist(QStringLiteral("Seeded")) > 0
                    && stores.history.clearPending(QStringLiteral("lastfm")) >= 0;
            });
        QVERIFY2(seeded.ok, qPrintable(seeded.error));

        Database locker(QUuid::createUuid().toString());
        QVERIFY2(locker.open(paths.library.path()), qPrintable(locker.lastError()));
        QVERIFY(locker.beginImmediateTransaction());

        const Completion playlistWrite = run(LibraryWriter::Store::Playlists,
            [](LibraryWriter::Stores &stores, QString &) {
                return stores.playlists.createPlaylist(QStringLiteral("While locked")) > 0;
            });
        const Completion historyWrite = run(LibraryWriter::Store::History,
            [](LibraryWriter::Stores &stores, QString &) {
                return stores.history.clearPending(QStringLiteral("lastfm")) >= 0;
            });
        QVERIFY(locker.rollbackTransaction());

        QVERIFY2(playlistWrite.ok, qPrintable(playlistWrite.error));
        QVERIFY2(historyWrite.ok, qPrintable(historyWrite.error));

        writer.stop();
        QVERIFY(QTest::qWaitFor([&stopped] { return !stopped.isEmpty(); }, 10000));
    }

    void tracklistStateIsKeyedByPlaylist()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-keyed-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 firstId = db.createPlaylist(QStringLiteral("First"));
        const qint64 secondId = db.createPlaylist(QStringLiteral("Second"));
        QVERIFY(firstId > 0 && secondId > 0);
        QCOMPARE(addItems(db, firstId, 30, [](int i) { return QStringLiteral("First %1").arg(i); }).size(), 30);
        QCOMPARE(addItems(db, secondId, 30, [](int i) { return QStringLiteral("Second %1").arg(i); }).size(), 30);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 220);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.selectPlaylist(firstId);
        QTRY_COMPARE(view.currentPlaylistId(), firstId);
        QTRY_COMPARE(identityAt(*itemTable(view), 0),
                     QStringLiteral("item:%1").arg(db.items(firstId).first().id));
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        establishState(*table, {2, 9}, 6, 4);
        const QSet<QString> firstSelected = selectedIdentities(*table);
        const QString firstCurrent = currentIdentity(*table);
        const QPair<QString, int> firstAnchor = topAnchor(*table);

        view.selectPlaylist(secondId);
        QTRY_COMPARE(view.currentPlaylistId(), secondId);
        QTRY_COMPARE(identityAt(*itemTable(view), 0),
                     QStringLiteral("item:%1").arg(db.items(secondId).first().id));
        establishState(*table, {3, 14}, 10, 8);
        const QSet<QString> secondSelected = selectedIdentities(*table);
        const QString secondCurrent = currentIdentity(*table);
        const QPair<QString, int> secondAnchor = topAnchor(*table);

        view.selectPlaylist(firstId);
        QTRY_COMPARE(view.currentPlaylistId(), firstId);
        QTRY_COMPARE(identityAt(*itemTable(view), 0),
                     QStringLiteral("item:%1").arg(db.items(firstId).first().id));
        QCOMPARE(selectedIdentities(*table), firstSelected);
        QCOMPARE(currentIdentity(*table), firstCurrent);
        QCOMPARE(topAnchor(*table), firstAnchor);

        view.selectPlaylist(secondId);
        QTRY_COMPARE(view.currentPlaylistId(), secondId);
        QTRY_COMPARE(identityAt(*itemTable(view), 0),
                     QStringLiteral("item:%1").arg(db.items(secondId).first().id));
        QCOMPARE(selectedIdentities(*table), secondSelected);
        QCOMPARE(currentIdentity(*table), secondCurrent);
        QCOMPARE(topAnchor(*table), secondAnchor);
    }

    void selectorMetadataModePersistsInViewSettings()
    {
        PlaylistView view;
        const QJsonObject root{{QStringLiteral("selectorMetadata"), QStringLiteral("comment")}};
        view.applyViewSettingsJson(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));

        const QJsonObject saved = QJsonDocument::fromJson(view.viewSettingsJson().toUtf8()).object();
        QCOMPARE(saved.value(QStringLiteral("selectorMetadata")).toString(), QStringLiteral("comment"));
    }

    void selectorDateFormatPersistsInViewSettings()
    {
        PlaylistView view;
        const QJsonObject root{{QStringLiteral("selectorDateFormat"), QStringLiteral("yyyy/MM/dd HH:mm")}};
        view.applyViewSettingsJson(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));

        const QJsonObject saved = QJsonDocument::fromJson(view.viewSettingsJson().toUtf8()).object();
        QCOMPARE(saved.value(QStringLiteral("selectorDateFormat")).toString(), QStringLiteral("yyyy/MM/dd HH:mm"));
    }

    void ratingColumnIsHiddenByDefault()
    {
        PlaylistView view;
        auto *table = view.findChild<QTableView *>();
        QVERIFY(table != nullptr);
        auto *header = table->horizontalHeader();
        QVERIFY(header != nullptr);

        QCOMPARE(table->model()->headerData(5, Qt::Horizontal, Qt::DisplayRole).toString(), QStringLiteral("Rating"));
        QVERIFY(header->isSectionHidden(5));
        QCOMPARE(header->visualIndex(5), header->count() - 1);
    }

    void itemRadioMenuEmitsSelectedPathsInDisplayOrder()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-radio-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Radio seeds"));
        QVERIFY(playlistId > 0);
        const QStringList paths{QStringLiteral("/first.flac"), QStringLiteral("/second.flac"), QStringLiteral("/third.flac")};
        for (const QString &path : paths) {
            PlaylistItem item;
            item.trackPath = path;
            item.titleSnapshot = path;
            item.status = PlaylistItemStatus::Matched;
            QVERIFY(db.addItem(playlistId, item) > 0);
        }

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        QVERIFY(services.attach(view));
        view.selectPlaylist(playlistId);
        view.resize(900, 420);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        QCoreApplication::processEvents();
        QVERIFY(table->model()->rowCount() == paths.size());
        table->selectionModel()->clearSelection();
        for (const int row : {2, 0, 1}) {
            table->selectionModel()->select(table->model()->index(row, 0),
                                           QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
        table->selectionModel()->setCurrentIndex(table->model()->index(1, 0), QItemSelectionModel::NoUpdate);

        QSignalSpy startSpy(&view, &PlaylistView::startRadioRequested);
        bool sawAction = false;
        QTimer::singleShot(0, [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("Start Radio (3)")) {
                    sawAction = true;
                    action->trigger();
                    break;
                }
            }
            menu->close();
        });

        const QRect rowRect = table->visualRect(table->model()->index(1, 0));
        QVERIFY(QMetaObject::invokeMethod(table, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, rowRect.center())));
        QVERIFY(sawAction);
        QCOMPARE(startSpy.count(), 1);
        QCOMPARE(qvariant_cast<QStringList>(startSpy.first().at(0)), paths);
    }

    void emptyItemMenuOffersPlaylistActions()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-empty-menu-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Empty"));
        QVERIFY(playlistId > 0);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 260);
        QVERIFY(services.attach(view));
        view.selectPlaylist(playlistId);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));

        auto *table = view.findChild<QTableView *>();
        QVERIFY(table != nullptr);

        QStringList actions;
        QList<bool> enabled;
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
                    enabled << action->isEnabled();
                }
            }
            menu->close();
        });

        QVERIFY(QMetaObject::invokeMethod(table, "customContextMenuRequested",
                                          Qt::DirectConnection,
                                          Q_ARG(QPoint, QPoint(12, 80))));
        QVERIFY(sawMenu);
        QCOMPARE(actions, (QStringList{
                              QStringLiteral("Add song…"),
                              QStringLiteral("Import into this playlist…"),
                              QStringLiteral("Play playlist"),
                              QStringLiteral("New playlist…"),
                          }));
        QCOMPARE(enabled, (QList<bool>{true, true, true, true}));
    }

    void nowPlayingRowPaintsLeftMarker()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-marker-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Now playing"));
        QVERIFY(playlistId > 0);

        PlaylistItem item;
        item.trackPath = QStringLiteral("/music/current.flac");
        item.titleSnapshot = QStringLiteral("Current");
        QVERIFY(db.addItem(playlistId, item) > 0);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 260);
        QVERIFY(services.attach(view));
        view.selectPlaylist(playlistId);
        view.setNowPlaying(item.trackPath, playlistId);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QCoreApplication::processEvents();

        auto *table = view.findChild<QTableView *>();
        QVERIFY(table != nullptr);
        const QRect rowRect = table->visualRect(table->model()->index(0, 0));
        QVERIFY(rowRect.isValid());

        const QImage image = table->viewport()->grab().toImage();
        const QColor marker = QColor::fromRgba(image.pixel(1, rowRect.center().y()));
        QCOMPARE(marker, table->palette().color(QPalette::Highlight));
    }

    void tracklistHeaderUsesMutedFlatStyle()
    {
        PlaylistView view;
        auto *table = view.findChild<QTableView *>();
        QVERIFY(table != nullptr);
        auto *header = table->horizontalHeader();
        QVERIFY(header != nullptr);
        static constexpr HeaderViewStyle kHeaderStyle{
            HeaderLabelStyle{QFont::Normal, true, HeaderLabelTone::Muted, 0.20},
            false,
        };

        const QVariant fontValue = table->model()->headerData(1, Qt::Horizontal, Qt::FontRole);
        QVERIFY(fontValue.isValid());
        QCOMPARE(fontValue.value<QFont>().weight(), QFont::Normal);

        const QVariant brushValue = table->model()->headerData(1, Qt::Horizontal, Qt::ForegroundRole);
        QVERIFY(brushValue.isValid());
        QCOMPARE(brushValue.value<QBrush>().color(), headerLabelBrush(QApplication::palette(), kHeaderStyle.labels).color());
        QCOMPARE(header->styleSheet(), headerViewStyleSheet(kHeaderStyle, header));
    }

    void reloadFailuresShowVisibleHeaderErrorAndNotice()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("playlists.sqlite"));
        PlaylistDatabase db(QStringLiteral("playlist-view-errors-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dbPath));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Short"));
        QVERIFY(playlistId > 0);
        PlaylistItem item;
        item.titleSnapshot = QStringLiteral("Track One");
        QVERIFY(db.addItem(playlistId, item) > 0);

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 320);
        QVERIFY(services.attach(view));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        auto *header = view.findChild<QLabel *>(QStringLiteral("PlaylistHeader"));
        QVERIFY(header != nullptr);
        QTRY_VERIFY(header->isHidden());

        const QString sqlConn = QStringLiteral("playlist-view-fault-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        const auto runSql = [&](const QString &statement) {
            bool ok = false;
            {
                QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), sqlConn);
                raw.setDatabaseName(dbPath);
                if (raw.open()) {
                    QSqlQuery query(raw);
                    ok = query.exec(statement);
                    raw.close();
                }
            }
            QSqlDatabase::removeDatabase(sqlConn);
            return ok;
        };

        QSignalSpy notices(&view, &PlaylistView::playlistNotice);
        QVERIFY(runSql(QStringLiteral("ALTER TABLE playlist_items RENAME TO playlist_items_hidden")));
        view.reloadItems();
        QTRY_VERIFY(!notices.isEmpty());
        const QString itemsError = notices.last().first().toString();
        QVERIFY(!itemsError.isEmpty());
        QVERIFY(!header->isHidden());
        QVERIFY(header->isVisible());
        QCOMPARE(header->text(), itemsError);

        notices.clear();
        QVERIFY(runSql(QStringLiteral("ALTER TABLE playlists RENAME TO playlists_hidden")));
        view.reloadPlaylists();
        QTRY_VERIFY(!notices.isEmpty());
        const QString selectorError = notices.last().first().toString();
        QVERIFY(!selectorError.isEmpty());
        QVERIFY(!header->isHidden());
        QVERIFY(header->isVisible());
        QCOMPARE(header->text(), selectorError);

        QVERIFY(runSql(QStringLiteral("ALTER TABLE playlists_hidden RENAME TO playlists")));
        QVERIFY(runSql(QStringLiteral("ALTER TABLE playlist_items_hidden RENAME TO playlist_items")));
        view.reloadPlaylists();
        QVERIFY(services.waitForSelector(view));
        QTRY_VERIFY(header->isHidden());
        QTRY_COMPARE(itemTable(view)->model()->rowCount(), 1);
    }

    void updateTrackRatingUpdatesSavedQueueEntriesAndModel()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-saved-rating-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Daily"));
        QVERIFY(playlistId > 0);
        PlaylistItem playlistRow;
        playlistRow.trackPath = QStringLiteral("/music/other.flac");
        playlistRow.titleSnapshot = QStringLiteral("Other Track");
        playlistRow.status = PlaylistItemStatus::Matched;
        QVERIFY(db.addItem(playlistId, playlistRow) > 0);

        SavedQueuePlaylistEntry queue;
        queue.id = QStringLiteral("queue:rated");
        queue.snapshotKey = QStringLiteral("queue:rated|1781460895|Rated Queue");
        queue.name = QStringLiteral("Rated Queue");
        queue.savedAt = 1781460895;
        queue.kind = SavedQueuePlaylistEntry::Kind::Manual;

        PlaylistItem matchedItem;
        matchedItem.ordinal = 0;
        matchedItem.trackPath = QStringLiteral("/music/rated-copy-b.flac");
        matchedItem.titleSnapshot = QStringLiteral("Rated Track");
        matchedItem.status = PlaylistItemStatus::Matched;
        matchedItem.fileRating0To100 = 40;
        matchedItem.effectiveRating0To100 = 60;
        matchedItem.recordingId = QStringLiteral("recording_01testrecsubject0000000001");
        LocalCatalogueIdentity matchedCat;
        matchedCat.recording = matchedItem.recordingId;
        matchedCat.canonicalRecording = QStringLiteral("recording_01testreccanon000000000001");
        matchedItem.localCatalogue = matchedCat;

        PlaylistItem missingItem;
        missingItem.ordinal = 1;
        missingItem.trackPath = QStringLiteral("queue-occurrence:occ-missing-1");
        missingItem.titleSnapshot = QStringLiteral("Missing Track");
        missingItem.status = PlaylistItemStatus::Missing;
        missingItem.fileRating0To100 = Rating::unset;
        missingItem.effectiveRating0To100 = Rating::unset;
        missingItem.recordingId = QStringLiteral("recording_01testrecmissing0000000002");
        LocalCatalogueIdentity missingCat;
        missingCat.recording = missingItem.recordingId;
        missingCat.canonicalRecording = missingItem.recordingId;
        missingItem.localCatalogue = missingCat;

        queue.items = {matchedItem, missingItem};

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        const QJsonObject settings{{QStringLiteral("unfoldedQueueGroups"),
                                    QJsonArray{QStringLiteral("manual")}}};
        view.applyViewSettingsJson(QString::fromUtf8(QJsonDocument(settings).toJson(QJsonDocument::Compact)));
        QVERIFY(services.attach(view));
        view.setSavedQueueEntries({queue});
        QVERIFY(services.waitForSelector(view));

        auto *list = view.findChild<QListWidget *>(QStringLiteral("PlaylistList"));
        auto *table = itemTable(view);
        QVERIFY(list != nullptr && table != nullptr);

        int queueRow = -1;
        for (int row = 0; row < list->count(); ++row) {
            if (list->item(row)->text() == QStringLiteral("Rated Queue")) {
                queueRow = row;
                break;
            }
        }
        QVERIFY(queueRow >= 0);
        list->setCurrentRow(queueRow);
        QTRY_COMPARE(table->model()->rowCount(), 2);
        QCOMPARE(table->model()->index(0, 0).data().toString(), QStringLiteral("1"));
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 60);
        QCOMPARE(table->model()->index(1, 0).data().toString(), QStringLiteral("×"));
        QVERIFY(table->model()->index(1, 1).data().toString().contains(QStringLiteral("[missing]")));
        QCOMPARE(table->model()->index(1, 5).data().toInt(), Rating::unset);

        // Live rating update via path while the saved queue is currently shown.
        view.updateTrackRating(QStringLiteral("/music/rated-copy-b.flac"), 100);
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 100);

        // Subject-based rating update via a distinct copy path and for an unavailable occurrence.
        view.updateTrackRating(QStringLiteral("/music/rated-copy-a.flac"), 80,
                               QStringLiteral("recording_01testreccanon000000000001"));
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 80);
        view.updateTrackRating(QString(), 90, QStringLiteral("recording_01testrecmissing0000000002"));
        QCOMPARE(table->model()->index(1, 5).data().toInt(), 90);

        // Switch away to the playlist, update ratings via subject, then switch back to verify cached entry updates.
        view.selectPlaylist(playlistId);
        QTRY_COMPARE(view.currentPlaylistId(), playlistId);
        view.updateTrackRating(QStringLiteral("/music/rated-copy-a.flac"), 40,
                               QStringLiteral("recording_01testreccanon000000000001"));
        view.updateTrackRating(QString(), 50, QStringLiteral("recording_01testrecmissing0000000002"));

        list->setCurrentRow(queueRow);
        QTRY_COMPARE(table->model()->rowCount(), 2);
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 40);
        QCOMPARE(table->model()->index(1, 5).data().toInt(), 50);

        // Rolling back to Unobserved restores each row's own file tag rating rather than copying the edited file's tag.
        view.updateTrackRating(QStringLiteral("/music/rated-copy-a.flac"), 80,
                               QStringLiteral("recording_01testreccanon000000000001"), /*revertToFileTag=*/true);
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 40);
        view.updateTrackRating(QStringLiteral("/music/other-copy.flac"), 80,
                               QStringLiteral("recording_01testrecmissing0000000002"), /*revertToFileTag=*/true);
        QCOMPARE(table->model()->index(1, 5).data().toInt(), Rating::unset);
        view.selectPlaylist(playlistId);
        QTRY_COMPARE(view.currentPlaylistId(), playlistId);
        list->setCurrentRow(queueRow);
        QTRY_COMPARE(table->model()->rowCount(), 2);
        QCOMPARE(table->model()->index(0, 5).data().toInt(), 40);
        QCOMPARE(table->model()->index(1, 5).data().toInt(), Rating::unset);

        // Clearing the rating updates both the active model and cached saved queue entry.
        view.updateTrackRating(QStringLiteral("/music/rated-copy-a.flac"), Rating::unset,
                               QStringLiteral("recording_01testreccanon000000000001"));
        QCOMPARE(table->model()->index(0, 5).data().toInt(), Rating::unset);
        view.selectPlaylist(playlistId);
        QTRY_COMPARE(view.currentPlaylistId(), playlistId);
        list->setCurrentRow(queueRow);
        QTRY_COMPARE(table->model()->rowCount(), 2);
        QCOMPARE(table->model()->index(0, 5).data().toInt(), Rating::unset);
    }

    void editingControlsMoveTopBottomClipboardDedupeAndUndoRedo()
    {
        TrackClipboard::instance().clear();
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PlaylistDatabase db(QStringLiteral("playlist-view-edit-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
        const qint64 playlistId = db.createPlaylist(QStringLiteral("Edit"));
        QVERIFY(playlistId > 0);
        for (const QString &name : {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("D")}) {
            PlaylistItem item;
            item.trackPath = QStringLiteral("/music/%1.flac").arg(name);
            item.titleSnapshot = name;
            item.status = PlaylistItemStatus::Matched;
            QVERIFY(db.addItem(playlistId, item) > 0);
        }

        PlaylistServices services(dir.path(), db);
        QVERIFY(services.isOpen());
        PlaylistView view;
        view.resize(900, 320);
        QVERIFY(services.attach(view));
        view.selectPlaylist(playlistId);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QTableView *table = itemTable(view);
        QVERIFY(table != nullptr);
        QTRY_COMPARE(table->model()->rowCount(), 4);

        auto orderTitles = [&]() {
            if (!table->isEnabled()) {
                return QStringLiteral("<busy>");
            }
            QStringList modelTitles;
            for (int row = 0; row < table->model()->rowCount(); ++row) {
                modelTitles << table->model()->index(row, 1).data().toString();
            }
            QStringList dbTitles;
            for (const PlaylistItem &item : db.items(playlistId)) dbTitles << item.titleSnapshot;
            if (modelTitles != dbTitles) {
                return QStringLiteral("<syncing>");
            }
            return dbTitles.join(QString());
        };

        auto selectOnlyRow = [table](int row) {
            table->selectionModel()->select(table->model()->index(row, 0),
                                            QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
            table->selectionModel()->setCurrentIndex(table->model()->index(row, 0), QItemSelectionModel::NoUpdate);
        };

        // Move row 3 ("D") to top via '<'
        table->setFocus();
        selectOnlyRow(3);
        QTest::keyClick(table, Qt::Key_Less);
        QTRY_COMPARE(orderTitles(), QStringLiteral("DABC"));

        // Undo via 'u' restores "ABCD", Redo via Ctrl+R restores "DABC"
        QTest::keyClick(table, Qt::Key_U);
        QTRY_COMPARE(orderTitles(), QStringLiteral("ABCD"));
        QTest::keyClick(table, Qt::Key_R, Qt::ControlModifier);
        QTRY_COMPARE(orderTitles(), QStringLiteral("DABC"));

        // Copy row 0 ("D") and paste after row 1 ("A") -> "D A D B C"
        selectOnlyRow(0);
        QTest::keyClick(table, Qt::Key_W, Qt::AltModifier);
        QCOMPARE(TrackClipboard::instance().tracks().size(), 1);
        selectOnlyRow(1);
        QTest::keyClick(table, Qt::Key_Y);
        QTRY_COMPARE(orderTitles(), QStringLiteral("DADBC"));

        // Deduplicate via Shift+D removes duplicate "D" -> "DABC"
        QTest::keyClick(table, Qt::Key_D, Qt::ShiftModifier);
        QTRY_COMPARE(orderTitles(), QStringLiteral("DABC"));

        // Move row 0 ("D") to bottom via '>' -> "ABCD"
        selectOnlyRow(0);
        QTest::keyClick(table, Qt::Key_Greater);
        QTRY_COMPARE(orderTitles(), QStringLiteral("ABCD"));

        // Cut row 1 ("B") via Ctrl+W -> "ACD", then Undo restores "ABCD"
        selectOnlyRow(1);
        QTest::keyClick(table, Qt::Key_W, Qt::ControlModifier);
        QTRY_COMPARE(orderTitles(), QStringLiteral("ACD"));
        QVERIFY(TrackClipboard::instance().wasCut());
        QTest::keyClick(table, Qt::Key_U);
        QTRY_COMPARE(orderTitles(), QStringLiteral("ABCD"));

        TrackClipboard::instance().clear();
    }
};

QTEST_MAIN(PlaylistViewTest)

#include "test_playlist_view.moc"
