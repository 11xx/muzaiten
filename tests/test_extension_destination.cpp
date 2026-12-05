#include "NavigationFixture.h"

#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionHost.h"
#include "scanner/ArtworkCache.h"
#include "ui/AlbumArtView.h"
#include "ui/CatalogueTrackTable.h"
#include "ui/ExtensionCatalogueView.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PlayerBar.h"
#include "ui/QueueScreen.h"
#include "ui/QueueTable.h"
#include "ui/RightSidebar.h"
#include "ui/TrackPropertiesDialog.h"
#include "ui/trackinfo/TrackInfoPanel.h"
#include "ui/ExtensionsDialog.h"

#include <QAction>
#include <QApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QProcess>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QSignalSpy>
#include <QSqlQuery>
#include <QToolButton>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTimer>
#include <QWheelEvent>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <sys/resource.h>
#include <thread>

using namespace Qt::StringLiterals;
namespace {
const auto amber = u"fixture.amber"_s;
const auto blue = u"fixture.blue"_s;
const auto localPath = u"/synthetic/library/station.flac"_s;
constexpr auto threaded = RuntimeHost::Mode::Threaded;
const QColor red(221, 37, 62), blueCover(31, 86, 211), green(18, 154, 91);

bool write(const QString &path, QByteArrayView bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes.data(), bytes.size()) == bytes.size();
}

struct Fixture {
    QTemporaryDir root;
    bool install(bool two = true, bool playback = false)
    {
        if (!root.isValid() || !QDir().mkpath(root.filePath(u"data/extensions"_s))) return false;
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        const auto executable = root.filePath(u"fixture-helper"_s);
        if (!QFile::copy(qEnvironmentVariable("MUZAITEN_DESTINATION_FIXTURE"), executable)
            || !QFile::setPermissions(executable, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        for (const auto &id : {amber, blue}) {
            if (id == blue && !two) break;
            const bool first = id == amber;
            QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, first ? u"Amber Studio"_s : u"Blue Studio"_s},
                {u"version"_s, u"1"_s}, {u"protocol_versions"_s, QJsonArray{1}}, {u"executable"_s, executable},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"work.status"_s}},
                {u"optional_capabilities"_s, QJsonArray{u"catalogue"_s, u"resource.fetch"_s}},
                {u"args"_s, QJsonArray{id, first ? u"amber"_s : u"blue"_s}},
            };
            if (first) {
                manifest.insert(u"capabilities"_s, QJsonArray{u"connections"_s, u"work.status"_s, u"actions"_s});
                manifest.insert(u"actions"_s, QJsonArray{QJsonObject{
                    {u"id"_s, u"queue"_s}, {u"label"_s, u"Queue fixture"_s}, {u"input"_s, u"none"_s},
                    {u"placement"_s, u"extensions-menu"_s}}});
                manifest.insert(u"destinations"_s, QJsonArray{
                    QJsonObject{{u"id"_s, u"orchard"_s}, {u"label"_s, u"Orchard catalogue"_s}},
                    QJsonObject{{u"id"_s, u"fallback"_s}, {u"label"_s, u"Standard catalogue"_s}}});
            }
            if (playback) {
                auto capabilities = manifest.value(u"capabilities"_s).toArray();
                capabilities.append(u"media.resolve"_s);
                manifest.insert(u"capabilities"_s, capabilities);
            }
            if (!write(root.filePath(u"data/extensions/"_s + id + u".extension.json"_s),
                       QJsonDocument(manifest).toJson())) return false;
        }
        return true;
    }

    template<typename Work>
    auto query(NavigationFixture &runtime, Work work)
    {
        using T = std::invoke_result_t<Work, ExtensionHost &>;
        auto result = std::make_shared<std::optional<T>>();
        runtime.client()->queryValue(runtime.client(), [work](AppCore &core) {
            return work(*core.extensionHost());
        }, [result](Async::Result<T> reply) {
            if (reply.ok()) *result = std::move(*reply.value);
        });
        if (!QTest::qWaitFor([&] { return result->has_value(); })) QTest::qFail("Runtime query failed", __FILE__, __LINE__);
        return result->value_or(T{});
    }

    bool storageReady(NavigationFixture &runtime)
    {
        return QTest::qWaitFor([&] {
            return query(runtime, [](ExtensionHost &host) {
                return host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
            });
        });
    }

    ExtensionStatus status(NavigationFixture &runtime, const QString &id)
    {
        return query(runtime, [id](ExtensionHost &host) {
            const auto statuses = host.extensions();
            const auto match = std::ranges::find(statuses, id, &ExtensionStatus::id);
            return match == statuses.end() ? ExtensionStatus{} : *match;
        });
    }

    bool connectHelper(NavigationFixture &runtime, const QString &id, bool artwork = false)
    {
        auto grants = QStringList{u"catalogue"_s};
        if (artwork) grants.append(u"resource.fetch"_s);
        return query(runtime, [id, grants](ExtensionHost &host) {
            return host.setEnabled(id, true, false, grants)
                && host.handleIpc(u"extensions-connect"_s, {{u"id"_s, id}}).value(u"ok"_s).toBool();
        }) && QTest::qWaitFor([&] {
            const auto state = status(runtime, id);
            return state.connections.size() == 1 && state.connections.first().connected
                && state.connections.first().work.pending.has_value();
        });
    }

    QString path(const QString &id, const QString &file) const
    {
        return root.filePath(u"state/extensions/"_s + id + u"/"_s + file);
    }

    QStringList traffic(const QString &id)
    {
        QFile file(path(id, u"journey"_s));
        if (!file.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(file.readAll()).split(u'\n', Qt::SkipEmptyParts);
    }
};

QMenu *extensionsMenu(MainWindow &window)
{
    for (auto *menu : window.findChildren<QMenu *>())
        if (menu->title() == u"Extensions"_s) return menu;
    return nullptr;
}

QAction *entry(MainWindow &window, const QString &name)
{
    auto *menu = extensionsMenu(window);
    if (!menu) return nullptr;
    for (auto *action : menu->actions())
        if (action->text() == name) return action;
    return nullptr;
}

void choose(MainWindow &window, const QString &name)
{
    auto *menu = extensionsMenu(window);
    auto *action = entry(window, name);
    QVERIFY(menu && action);
    menu->popup(window.mapToGlobal(QPoint(10, 10)));
    menu->setActiveAction(action);
    QTest::keyClick(menu, Qt::Key_Return);
}

QListWidget *results(QWidget *view)
{
    for (auto *list : view->findChildren<QListWidget *>(u"catalogueResults"_s))
        if (list->isVisibleTo(view)) return list;
    return nullptr;
}

QPushButton *button(QWidget *view, const QString &text)
{
    for (auto *candidate : view->findChildren<QPushButton *>()) {
        auto label = candidate->text();
        if (label.remove(u'&') == text && candidate->isVisibleTo(view)) return candidate;
    }
    return nullptr;
}

void press(QWidget *widget, Qt::Key key)
{
    QVERIFY(widget);
    widget->setFocus();
    QTest::keyClick(widget, key);
}

void search(QWidget *view, const QString &text)
{
    auto *field = view->findChild<QLineEdit *>(u"catalogueSearch"_s);
    QVERIFY(field && field->isEnabled());
    field->setFocus();
    QTest::keyClick(field, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClicks(field, text);
    QTest::keyClick(field, Qt::Key_Return);
}

void screenshot(QWidget &window, const QString &name)
{
    const auto directory = qEnvironmentVariable("MUZAITEN_CATALOGUE_SHOTS");
    if (!directory.isEmpty()) QVERIFY(window.grab().save(QDir(directory).filePath(name + u".png"_s)));
}

void captureTraffic(Fixture &fixture, const QString &name)
{
    const auto directory = qEnvironmentVariable("MUZAITEN_CATALOGUE_SHOTS");
    if (!directory.isEmpty()) QVERIFY(write(QDir(directory).filePath(name + u".trace"_s), fixture.traffic(amber).join(u'\n').toUtf8()));
}

bool containsText(QWidget *view, const QString &text)
{
    for (const auto *label : view->findChildren<QLabel *>())
        if (label->isVisibleTo(view) && label->text() == text && label->textFormat() == Qt::PlainText) return true;
    return false;
}

QImage rowImage(QWidget *view, int row)
{
    const auto *list = results(view);
    if (!list || row >= list->count()) return {};
    const auto *entry = list->item(row);
    if (!entry->data(Qt::AccessibleDescriptionRole).toString().startsWith(u"Cover artwork for "_s)) return {};
    return entry->icon().pixmap(32).toImage();
}

QColor center(const QImage &image)
{
    return image.isNull() ? QColor() : image.pixelColor(image.width() / 2, image.height() / 2);
}

QColor routePixel(const ExtensionArtwork::RouteImage &cover)
{
    constexpr int side = static_cast<int>(ExtensionArtwork::Size::Row);
    if (cover.rgba.size() != side * side * 4) return {};
    return center(QImage(reinterpret_cast<const uchar *>(cover.rgba.constData()), side, side, QImage::Format_RGBA8888));
}

QColor labelledCover(QWidget *view, int side)
{
    for (const auto *label : view->findChildren<QLabel *>())
        if (label->isVisibleTo(view) && label->width() == side && label->height() == side
            && label->accessibleName() == u"Cover artwork for Same title"_s)
            return center(label->pixmap().toImage());
    return {};
}

int cachedCovers(const QString &path)
{
    const auto name = QUuid::createUuid().toString();
    int count = -1;
    {
        auto db = QSqlDatabase::addDatabase(u"QSQLITE"_s, name);
        db.setDatabaseName(path);
        db.setConnectOptions(u"QSQLITE_OPEN_READONLY"_s);
        if (db.open()) {
            QSqlQuery query(db);
            if (query.exec(u"SELECT count(*) FROM artwork_blobs WHERE source=2"_s) && query.next())
                count = query.value(0).toInt();
        }
    }
    QSqlDatabase::removeDatabase(name);
    return count;
}

bool waitForArtworkBudget(NavigationFixture &runtime, qint64 budget = 0)
{
    auto *cache = runtime.shell().m_artwork;
    QSignalSpy updates(cache, &ArtworkCache::usageChanged);
    cache->requestUsage();
    return QTest::qWaitFor([&] {
        if (updates.isEmpty()) return false;
        const auto applied = qvariant_cast<ArtworkCacheUsage>(updates.last().first()).budgetBytes;
        return budget ? applied == budget : applied > 0;
    });
}
}

class ExtensionDestinationTest final : public QObject {
    Q_OBJECT
    QByteArray savedRoot;

    // Why a cover is not showing: the visible page, each outstanding
    // rendition job, and each cover the view has or has not requested.
    static QString coverState(const ExtensionCatalogueView *view)
    {
        QStringList state{u"page=%1 visible=%2 jobs=%3"_s.arg(
            view->m_stack->currentWidget() == view->m_detail ? u"detail"_s : u"page"_s)
            .arg(view->isVisible()).arg(view->m_coverJobs.size())};
        for (const auto &job : view->m_coverJobs)
            state << u"job detail=%1 index=%2 serial=%3"_s.arg(job.detail).arg(job.index).arg(job.serial);
        for (const auto *surface : {&view->m_pageCovers, &view->m_detailCovers}) {
            for (const auto &cover : surface->covers) {
                QStringList targets;
                for (const auto &target : cover.targets)
                    targets << (target.label ? u"label %1x%2 visible=%3 exposed=%4"_s.arg(target.label->width())
                                    .arg(target.label->height()).arg(target.label->isVisible())
                                    .arg(!target.label->visibleRegion().isEmpty()) : u"row"_s);
                state << u"%1 cover serial=%2 ref=%3 size=%4 requested=%5 [%6]"_s.arg(
                    surface == &view->m_detailCovers ? u"detail"_s : u"page"_s).arg(surface->serial)
                    .arg(cover.descriptor.ref).arg(int(cover.size)).arg(cover.requested).arg(targets.join(u", "_s));
            }
        }
        return state.join(u"\n"_s);
    }

private slots:
    void init() { savedRoot = qgetenv("MUZAITEN_STATE_ROOT"); }
    void cleanup() { qputenv("MUZAITEN_STATE_ROOT", savedRoot); }

    void journey()
    {
        Fixture fixture;
        QVERIFY(fixture.install());
        ExtensionConnectionRef original;
        Track local;
        local.path = localPath;
        local.parentDir = u"/synthetic/library"_s;
        local.filename = u"station.flac"_s;
        local.title = u"Synthetic local station"_s;
        local.artistName = local.albumArtistName = u"Synthetic local artist"_s;
        local.albumTitle = u"Synthetic local album"_s;
        local.codec = u"flac"_s;
        local.durationMs = 1000;
        local.fileSize = local.fileMtime = 1;
        {
            NavigationFixture setup({}, threaded);
            QVERIFY(setup.start());
            QVERIFY(fixture.storageReady(setup));
            QVERIFY(fixture.connectHelper(setup, amber));
            QVERIFY(fixture.connectHelper(setup, blue));
            original = fixture.status(setup, amber).connections.first().ref;
            QVERIFY(!original.id.isEmpty());
            QVERIFY(original.id != fixture.status(setup, blue).connections.first().ref.id);
            QVERIFY(setup.shutdown());
        }
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        auto seeded = std::make_shared<std::optional<bool>>();
        runtime.client()->queryValue(runtime.client(), [local](AppCore &core) {
            return core.database()->upsertTrack(local) && core.database()->trackForPath(localPath).title == local.title;
        }, [seeded](Async::Result<bool> reply) {
            *seeded = reply.ok() && *reply.value;
        });
        QTRY_VERIFY(seeded->has_value());
        QVERIFY(**seeded);
        runtime.client()->player()->resetQueue({local});
        QTRY_COMPARE(runtime.client()->player()->queue().size(), 1);
        auto window = runtime.makeWindow();
        window->resize(1024, 720);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        auto *priorFocus = QApplication::focusWidget();
        auto *menu = extensionsMenu(*window);
        QVERIFY(menu);
        menu->popup(window->mapToGlobal(QPoint(10, 10)));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        QTRY_VERIFY(entry(*window, u"Blue Studio: Catalogue"_s));
        QCOMPARE(fixture.traffic(amber).count(u"launched"_s), 1);
        QCOMPARE(fixture.traffic(blue).count(u"launched"_s), 1);
        QCOMPARE(fixture.status(runtime, amber).state, ExtensionStatus::State::Stopped);
        QTest::keyClick(menu, Qt::Key_Escape);

        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
        auto *view = window->findChild<ExtensionCatalogueView *>();
        QTRY_VERIFY(results(view));
        QCOMPARE(results(view)->count(), 3);
        QCOMPARE(fixture.traffic(amber).count(u"page:orchard"_s), 1);
        QCOMPARE(fixture.traffic(amber).count(u"launched"_s), 2);
        QCOMPARE(fixture.status(runtime, amber).connections.first().ref.id, original.id);
        QCOMPARE(fixture.status(runtime, amber).connections.first().ref.generation, original.generation + 1);
        QVERIFY(containsText(view, u"<b>Independent releases</b>"_s));
        QVERIFY(results(view)->item(2)->text().startsWith(u"Title unavailable"_s));
        QVERIFY(button(view, u"Send to queue"_s) && !button(view, u"Send to queue"_s)->isEnabled());
        QVERIFY(button(view, u"Unavailable destination"_s) && !button(view, u"Unavailable destination"_s)->isEnabled());
        QCOMPARE(results(view)->accessibleName(), u"Catalogue results"_s);
        screenshot(*window, u"01-catalogue"_s);

        auto *list = results(view);
        list->setFocus();
        QTest::keyClick(list, Qt::Key_Down);
        QTest::keyClick(list, Qt::Key_Return);
        QTRY_VERIFY(containsText(view, u"Released: 2025"_s));
        QVERIFY(containsText(view, u"Mara Wren & Rui Fenn"_s));
        QCOMPARE(fixture.traffic(amber).count(u"detail:radio"_s), 1);
        screenshot(*window, u"02-exact-detail"_s);
        press(button(view, u"Back"_s), Qt::Key_Escape);
        QCOMPARE(results(view), list);
        QCOMPARE(list->currentRow(), 1);
        QVERIFY(list->hasFocus());

        const auto beforeStatus = fixture.traffic(amber);
        press(button(view, u"Accounts and activity…"_s), Qt::Key_Space);
        QTRY_VERIFY(window->findChild<ExtensionsDialog *>());
        auto *dialog = window->findChild<ExtensionsDialog *>();
        auto *table = dialog->findChild<QTableWidget *>();
        auto *inspector = dialog->findChild<QLabel *>(u"extensionInspectorDetails"_s);
        QVERIFY(inspector);
        QTRY_VERIFY(table->currentItem());
        QTRY_VERIFY(inspector->text().contains(u"Viewed account:"_s));
        QVERIFY(inspector->text().contains(u"3 pending, 1 with unknown outcome"_s));
        QCOMPARE(table->item(table->currentRow(), 0)->text(), u"Amber Studio"_s);
        screenshot(*dialog, u"03-account-activity"_s);
        QTest::keyClick(dialog, Qt::Key_Escape);
        QTRY_VERIFY(!window->findChild<ExtensionsDialog *>());
        window->activateWindow();
        QTRY_VERIFY(window->isActiveWindow());
        QCOMPARE(results(view), list);
        QCOMPARE(list->currentRow(), 1);
        QCOMPARE(fixture.traffic(amber), beforeStatus);

        press(button(view, u"Next page"_s), Qt::Key_Space);
        QTRY_VERIFY(results(view) && results(view)->count() == 2);
        QCOMPARE(fixture.traffic(amber).count(u"page:orchard:next"_s), 1);
        QVERIFY(!button(view, u"Next page"_s)->isEnabled());
        QElapsedTimer lap;
        lap.start();
        search(view, u"limit"_s);
        QTRY_VERIFY(results(view) && results(view)->count() == 200);
        qInfo("200-item page rendered in %lld ms", static_cast<long long>(lap.elapsed()));

        search(view, u"hold-first"_s);
        QTRY_COMPARE(fixture.traffic(amber).count(u"page:hold-first"_s), 1);
        lap.restart();
        search(view, u"empty"_s);
        QTRY_VERIFY(containsText(view, u"No catalogue results."_s));
        QVERIFY(containsText(view, u"Try another search."_s));
        QCOMPARE(fixture.traffic(amber).count(u"cancel:hold-first"_s), 1);
        QCOMPARE(fixture.traffic(amber).count(u"page:empty"_s), 1);
        QVERIFY(!results(view));
        qInfo("Replacement settled in %lld ms with one cancellation and zero retained rows", static_cast<long long>(lap.elapsed()));

        search(view, u"orchard"_s);
        QTRY_VERIFY(results(view) && results(view)->count() == 3);
        press(button(view, u"Standard view"_s), Qt::Key_Space);
        QTRY_VERIFY(containsText(view, u"This layout is unavailable. Showing standard catalogue details."_s));
        QVERIFY(results(view) && results(view)->item(0)->text().startsWith(u"Fallback session"_s));
        QVERIFY(!containsText(view, u"<private>"_s));
        screenshot(*window, u"04-safe-fallback"_s);
        search(view, u"version"_s);
        QTRY_COMPARE(fixture.traffic(amber).count(u"page:version"_s), 1);
        QTRY_VERIFY(containsText(view, u"This layout is unavailable. Showing standard catalogue details."_s));
        search(view, u"refused"_s);
        QTRY_VERIFY(containsText(view, u"The catalogue request was refused or could not be completed."_s));

        search(view, u"hold-leave"_s);
        QTRY_COMPARE(fixture.traffic(amber).count(u"page:hold-leave"_s), 1);
        press(button(view, u"Back"_s), Qt::Key_Space);
        QTRY_VERIFY(!view->isVisible());
        QTRY_COMPARE(fixture.traffic(amber).count(u"cancel:hold-leave"_s), 1);
        if (priorFocus) QCOMPARE(QApplication::focusWidget(), priorFocus);

        choose(*window, u"Blue Studio: Catalogue"_s);
        QTRY_VERIFY(results(view) && results(view)->item(0)->text().startsWith(u"Blue Orchard"_s));
        QCOMPARE(fixture.traffic(blue).count(u"page:library"_s), 1);
        QCOMPARE(fixture.traffic(blue).count(u"launched"_s), 2);
        search(view, u"hold-disable"_s);
        QTRY_COMPARE(fixture.traffic(blue).count(u"page:hold-disable"_s), 1);
        QVERIFY(fixture.query(runtime, [](ExtensionHost &host) { return host.setEnabled(blue, false); }));
        QTRY_VERIFY(containsText(view, u"Catalogue access requires an enabled and approved extension."_s));
        QVERIFY(!results(view));

        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(results(view));
        press(button(view, u"Accounts and activity…"_s), Qt::Key_Space);
        QTRY_VERIFY(window->findChild<ExtensionsDialog *>());
        auto *accounts = window->findChild<ExtensionsDialog *>();
        auto *manageBtn = accounts->findChild<QToolButton *>(u"extensionManageMenu"_s);
        QVERIFY(manageBtn && manageBtn->menu());
        QAction *connectAct = nullptr;
        for (auto *act : manageBtn->menu()->actions()) {
            if (act->text() == u"Connect session"_s) { connectAct = act; break; }
        }
        QTRY_VERIFY(connectAct && connectAct->isEnabled());
        connectAct->trigger();
        QTest::keyClick(accounts, Qt::Key_Escape);
        QTRY_VERIFY(!window->findChild<ExtensionsDialog *>());
        QVERIFY(runtime.drain());
        search(view, u"rotate"_s);
        QTRY_VERIFY(containsText(view, u"Connection changed or disconnected. Open Accounts and activity for its status."_s));
        QTRY_COMPARE(fixture.status(runtime, amber).connections.size(), 2);
        press(button(view, u"Accounts and activity…"_s), Qt::Key_Space);
        QTRY_VERIFY(window->findChild<ExtensionsDialog *>());
        accounts = window->findChild<ExtensionsDialog *>();
        table = accounts->findChild<QTableWidget *>();
        inspector = accounts->findChild<QLabel *>(u"extensionInspectorDetails"_s);
        QVERIFY(inspector);
        QTRY_VERIFY(table->currentItem());
        QTRY_VERIFY(inspector->text().contains(u"(retired): 0 active, 3 pending, 1 with unknown outcome"_s));
        QTest::keyClick(accounts, Qt::Key_Escape);
        QTRY_VERIFY(!window->findChild<ExtensionsDialog *>());
        QCOMPARE(runtime.client()->player()->queue().first().path, localPath);
        auto libraryPreserved = std::make_shared<bool>(false);
        runtime.client()->queryValue(window.get(), [](AppCore &core) {
            return core.database()->trackForPath(localPath).title;
        }, [libraryPreserved, local](Async::Result<QString> reply) {
            *libraryPreserved = reply.ok() && *reply.value == local.title;
        });
        QTRY_VERIFY(*libraryPreserved);
        QVERIFY(!fixture.traffic(amber).contains(u"unexpected-request"_s));
        QVERIFY(!fixture.traffic(blue).contains(u"unexpected-request"_s));
        window.reset();
        QVERIFY(runtime.shutdown());
    }

    void guardedReopen()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false));
        ExtensionConnectionRef original;
        {
            NavigationFixture setup({}, threaded);
            QVERIFY(setup.start());
            QVERIFY(fixture.storageReady(setup));
            QVERIFY(fixture.connectHelper(setup, amber));
            original = fixture.status(setup, amber).connections.first().ref;
            QVERIFY(setup.shutdown());
        }
        QVERIFY(write(fixture.path(amber, u"startup-account"_s), "unrequested-replacement"));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        auto window = runtime.makeWindow();
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(fixture.traffic(amber).contains(u"connection-refused"_s)
            || fixture.traffic(amber).contains(u"connected:unrequested-replacement"_s));
        QCOMPARE(fixture.status(runtime, amber).connections.size(), 1);
        QCOMPARE(fixture.status(runtime, amber).connections.first().ref, original);
        QCOMPARE(fixture.traffic(amber).count(u"connection-refused"_s), 1);
        QCOMPARE(fixture.traffic(amber).count(u"page:orchard"_s), 0);
    }

    void catalogueSelectionDuringStartup()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false));
        {
            NavigationFixture setup({}, threaded);
            QVERIFY(setup.start());
            QVERIFY(fixture.storageReady(setup));
            QVERIFY(fixture.connectHelper(setup, amber));
            QVERIFY(setup.shutdown());
        }

        DesktopShell shell(threaded, [] { return new RuntimeTest::InertPlayback; });
        QSignalSpy ready(&shell, &DesktopShell::ready);
        QSignalSpy stopped(&shell, &DesktopShell::stopped);
        shell.showWindow();
        QPointer<MainWindow> window = shell.window();
        auto *tab = window->findChild<QToolButton *>(u"navExtensions"_s);
        QVERIFY(tab && !tab->menu());
        QTest::mouseClick(tab, Qt::LeftButton);
        auto *loading = window->findChild<QLabel *>(u"StartupLoadingPage"_s);
        QVERIFY(loading && loading->text() == u"Loading catalogue…"_s);
        int timeLabels = 0;
        for (auto *label : window->findChild<PlayerBar *>()->findChildren<QLabel *>()) {
            if (label->text() == u"0:00" && label->contextMenuPolicy() == Qt::CustomContextMenu) {
                ++timeLabels;
                QVERIFY(!label->isEnabled());
            }
        }
        QCOMPARE(timeLabels, 2);
        window->close();
        QVERIFY(!window->isVisible());
        shell.start(StoreGeneration::select());
        QTRY_COMPARE(ready.size(), 1);
        shell.showWindow();
        QCOMPARE(shell.window(), window.data());
        QTRY_VERIFY(fixture.traffic(amber).contains(u"page:orchard"_s));
        QVERIFY(!window->findChild<ExtensionsDialog *>());
        shell.quit();
        QTRY_COMPARE(stopped.size(), 1);
        QVERIFY(stopped.first().first().toBool());
    }

    void startupStatus_data()
    {
        QTest::addColumn<QString>("helperStatus");
        QTest::addColumn<QString>("message");
        QTest::newRow("signed-out") << u"needs-sign-in"_s << u"Sign-in required. Open Accounts and activity to connect or sign in."_s;
        QTest::newRow("unavailable") << u"unavailable"_s << u"The catalogue service is unavailable."_s;
        QTest::newRow("degraded") << u"degraded"_s << u"The catalogue service is temporarily degraded."_s;
    }

    void startupStatus()
    {
        QFETCH(QString, helperStatus);
        QFETCH(QString, message);
        Fixture fixture;
        QVERIFY(fixture.install(false));
        {
            NavigationFixture setup({}, threaded);
            QVERIFY(setup.start());
            QVERIFY(fixture.storageReady(setup));
            QVERIFY(fixture.connectHelper(setup, amber));
            QVERIFY(setup.shutdown());
        }
        QVERIFY(write(fixture.path(amber, u"startup-status"_s), helperStatus.toUtf8()));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        auto window = runtime.makeWindow();
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
        QTRY_VERIFY(containsText(window->findChild<ExtensionCatalogueView *>(), message));
        QCOMPARE(fixture.traffic(amber).count(u"page:orchard"_s), 0);
        QVERIFY(!fixture.traffic(amber).contains(u"unexpected-request"_s));
    }

    void nowPlayingQuality()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false, true));
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; }, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber));
        const auto account = fixture.status(runtime, amber).connections.first().ref;
        auto window = runtime.makeWindow();
        window->show();
        auto *sidebar = window->findChild<RightSidebar *>();
        QVERIFY(sidebar);
        auto *panel = sidebar->findChild<TrackInfoPanel *>();
        QVERIFY(panel);
        const auto panelShows = [&](const QString &text) {
            return std::ranges::any_of(panel->findChildren<QLabel *>(), [&](const auto *label) {
                return label->isVisibleTo(panel) && label->toolTip().contains(text);
            });
        };

        auto *player = runtime.client()->player();
        QVector<Track> tracks;
        for (const auto &ref : {u"unverified.flac"_s, u"verified.flac"_s, u"legacy.flac"_s}) {
            Track track;
            track.path = MediaRef{amber, ref}.toUri();
            track.title = u"Test song"_s;
            track.extensionConnectionId = account.id;
            track.extensionListingId = u"fixture-"_s + ref;
            track.codec = u"flac"_s;
            track.bitrateKbps = 999;
            tracks.append(track);
        }
        player->resetQueue(tracks);
        QTRY_COMPARE(player->queue().size(), tracks.size());
        const auto marker = u"Quality unverified"_s;
        for (int index = 0; index < tracks.size(); ++index) {
            player->playAt(index);
            QTRY_COMPARE(player->currentTrack().path, tracks.at(index).path);
            QTRY_COMPARE(runtime.client()->backend()->state(), PlaybackBackend::State::Playing);
            const bool unverified = index == 0;
            QTRY_COMPARE(panelShows(marker), unverified);
            QCOMPARE(panelShows(u"FLAC"_s), !unverified);
            QCOMPARE(panelShows(u"999 kbps"_s), !unverified);

            QProcess status;
            status.start(QCoreApplication::applicationDirPath() + u"/../muzaiten"_s, {u"status"_s});
            QVERIFY(status.waitForFinished(5000));
            QCOMPARE(status.exitCode(), 0);
            const auto output = QString::fromUtf8(status.readAllStandardOutput());
            QCOMPARE(output.contains(marker), unverified);
            QCOMPARE(output.contains(u"999kbps"_s), !unverified);
            QCOMPARE(output.contains(u"flac"_s, Qt::CaseInsensitive), !unverified);
            QVERIFY(!output.contains(u"256kbps"_s));
            if (unverified) {
                emit sidebar->propertiesRequested(player->queue().at(index));
                auto *properties = window->findChild<TrackPropertiesDialog *>();
                QVERIFY(properties);
                const auto details = properties->findChild<QTextBrowser *>()->toPlainText();
                QVERIFY(details.contains(marker));
                QVERIFY(!details.contains(u"999 kbps"_s));
                QVERIFY(!details.contains(u"Codec"_s));
                properties->close();
            }
        }
    }

    void nowPlayingArtwork_data()
    {
        QTest::addColumn<QString>("mode");
        for (const auto *mode : {"private", "unusable", "capped", "ungranted", "contended"})
            QTest::newRow(mode) << QString::fromLatin1(mode);
    }

    void nowPlayingArtwork()
    {
        QFETCH(QString, mode);
        Fixture fixture;
        QVERIFY(fixture.install(false, true));
        const auto dbPath = StoreGeneration::select().artwork();
        if (mode == u"unusable"_s) QVERIFY(QDir().mkpath(dbPath));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber, mode != u"ungranted"_s));
        if (mode == u"capped"_s)
            QVERIFY(runtime.client()->environment().stateSettings->setSetting(u"artwork.cacheBudgetBytes"_s, u"1"_s));
        const auto account = fixture.status(runtime, amber).connections.first().ref;
        auto window = runtime.makeWindow();
        window->resize(1200, 780);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));

        if (mode == u"capped"_s) QVERIFY(waitForArtworkBudget(runtime, 1));
        if (mode == u"private"_s) QVERIFY(waitForArtworkBudget(runtime));
        auto *bar = window->findChild<PlayerBar *>()->findChild<AlbumArtView *>();
        auto *sidebar = window->findChild<RightSidebar *>()->findChild<AlbumArtView *>();
        QVERIFY(bar && sidebar);
        const auto barFallback = center(bar->pixmap().toImage());
        const auto sidebarFallback = center(sidebar->pixmap().toImage());
        for (auto *action : window->findChildren<QAction *>()) {
            if (action->text() == u"Show queue"_s) { action->trigger(); break; }
        }
        auto *screen = window->findChild<QueueScreen *>();
        QVERIFY(screen && screen->isVisible() && bar->isVisible());
        auto *table = screen->findChild<QueueTable *>();
        QVERIFY(table);
        const auto track = [](const QString &ref, const QString &accountId) {
            Track row;
            row.path = MediaRef{amber, ref}.toUri();
            row.title = u"Paper Satellites"_s;
            row.artistName = u"Mara Wren"_s;
            row.albumTitle = u"Orchard Sessions"_s;
            row.extensionConnectionId = accountId;
            row.extensionListingId = u"fixture-"_s + ref;
            return row;
        };
        auto *client = runtime.client();
        auto *player = client->player();
        const auto activate = [&](int row) {
            table->setCurrentRow(row);
            press(table->navigationWidget(), Qt::Key_Return);
        };
        const auto showsPixels = [&](const QColor &barColor, const QColor &sidebarColor) {
            return QTest::qWaitFor([&] {
                return center(bar->pixmap().toImage()) == barColor && center(sidebar->pixmap().toImage()) == sidebarColor;
            });
        };
        const auto plays = [&] {
            return client->backend()->state() == PlaybackBackend::State::Playing;
        };
        if (mode == u"contended"_s) {
            const QList<QUuid> routes{QUuid::createUuid(), QUuid::createUuid()};
            QSignalSpy pages(client, &CoreClient::catalogueUpdated);
            for (const auto &route : routes) {
                client->openCatalogue(route, 1, amber, u"orchard"_s);
                QTRY_COMPARE(pages.size(), 1);
                pages.clear();
                client->queryCatalogue(route, 2, ExtensionCatalogue::Search{u"late-ack"_s, {}});
                QTRY_COMPARE(pages.size(), 1);
                const auto update = qvariant_cast<ExtensionCatalogue::Update>(pages.takeFirst().first());
                QVERIFY(update.reply.ok());
                const auto &item = std::get<ExtensionCatalogue::Page>(update.reply.value->content).items.first();
                QVERIFY(item.artwork);
                client->requestCatalogueArtwork({route, item.artwork->handle, 2, 1, false,
                                                 ExtensionArtwork::Size::Row, {}});
            }
            QTRY_COMPARE(fixture.traffic(amber).count(u"removed:late-ack"_s), 2);
            player->resetQueue({track(u"digestless"_s, account.id)});
            QTRY_COMPARE(table->rowCount(), 1);
            activate(0);
            QTRY_VERIFY(plays() && !client->snapshot().playbackArtwork.handle.isNull());
            QVERIFY(runtime.drain());
            QCOMPARE(fixture.traffic(amber).count(u"fetch:digestless"_s), 0);
            for (const auto &route : routes) client->closeCatalogue(route);
            QTRY_COMPARE(fixture.traffic(amber).count(u"late-release-after-cancel"_s), 2);
            QVERIFY2(showsPixels(green, green), "The current cover was dropped while both artwork slots were busy");
            QCOMPARE(fixture.traffic(amber).count(u"fetch:digestless"_s), 1);
            return;
        }
        const auto shared = track(u"shared"_s, account.id);
        player->resetQueue({shared});
        QTRY_COMPARE(table->rowCount(), 1);
        activate(0);
        QTRY_COMPARE(player->currentTrack().extensionArtworkRef, u"shared"_s);
        QTRY_VERIFY(plays());
        QVERIFY(!window->findChild<ExtensionCatalogueView *>());
        if (mode == u"ungranted"_s) {
            QVERIFY(showsPixels(barFallback, sidebarFallback));
            QVERIFY(client->snapshot().playbackArtwork.handle.isNull());
            QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 0);
            return;
        }
        QVERIFY(showsPixels(red, red));
        QCOMPARE(fixture.traffic(amber).count(u"removed:shared"_s), 1);
        if (mode == u"private"_s) QTRY_COMPARE(cachedCovers(dbPath), 1);

        player->stop();
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        activate(0);
        QVERIFY(showsPixels(red, red));
        const bool persistent = mode == u"private"_s;
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), persistent ? 1 : 2);
        if (!persistent) {
            QCOMPARE(cachedCovers(dbPath), mode == u"unusable"_s ? -1 : 0);
            return;
        }

        QCOMPARE(center(bar->grab().toImage()), red);
        screenshot(*window, u"i75-player-bar"_s);
        press(table->navigationWidget(), Qt::Key_2);
        QTRY_VERIFY(sidebar->isVisible());
        QCOMPARE(center(sidebar->grab().toImage()), red);
        screenshot(*window, u"i75-right-sidebar"_s);
        press(window.get(), Qt::Key_1);
        QTRY_VERIFY(bar->isVisible());

        const auto cachedOffer = client->snapshot().playbackArtwork;
        QVERIFY(cachedOffer.key);
        player->updateTrackRating(shared.path, 73, true);
        QTRY_COMPARE(player->currentTrack().effectiveRating0To100, 73);
        QCOMPARE(client->snapshot().playbackArtwork.handle, cachedOffer.handle);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 1);

        const auto route = QUuid::createUuid();
        QSignalSpy pages(client, &CoreClient::catalogueUpdated);
        client->openCatalogue(route, 1, amber, u"orchard"_s);
        QTRY_COMPARE(pages.size(), 1);
        client->queryCatalogue(route, 2, ExtensionCatalogue::Search{u"artwork-off"_s, {}});
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        QVERIFY(client->snapshot().playbackArtwork.handle.isNull());
        QSignalSpy images(client, &CoreClient::playbackArtworkReady);
        constexpr int side = static_cast<int>(ExtensionArtwork::playbackSize);
        const ExtensionArtwork::CachedRendition stalePixels{*cachedOffer.key, QByteArray(side * side * 4, '\xff')};
        client->requestPlaybackArtwork(cachedOffer.handle, stalePixels);
        QVERIFY(runtime.drain());
        QCOMPARE(images.size(), 0);
        QVERIFY(plays());
        client->queryCatalogue(route, 3, ExtensionCatalogue::Search{u"artwork-on"_s, {}});
        QVERIFY(showsPixels(red, red));
        client->closeCatalogue(route);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 1);

        auto unproven = track(u"no-art"_s, account.id);
        unproven.extensionArtworkRef = u"shared"_s;
        player->resetQueue({track(u"late-ack"_s, account.id), unproven, track(u"digestless"_s, account.id),
                            track(u"absent"_s, account.id)});
        QTRY_COMPARE(table->rowCount(), 4);
        activate(0);
        QTRY_COMPARE(fixture.traffic(amber).count(u"removed:late-ack"_s), 1);
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        images.clear();
        activate(1);
        QTRY_COMPARE(player->currentTrack().path, unproven.path);
        QTRY_COMPARE(fixture.traffic(amber).count(u"late-release-after-cancel"_s), 1);
        QVERIFY(runtime.drain());
        QCOMPARE(images.size(), 0);
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 1);

        activate(2);
        QVERIFY(showsPixels(green, green));
        QVERIFY(!client->snapshot().playbackArtwork.key);
        activate(3);
        QTRY_COMPARE(fixture.traffic(amber).count(u"fetch:absent"_s), 1);
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        QTRY_VERIFY(plays());
        const auto local = fixture.root.filePath(u"local"_s);
        QVERIFY(QDir().mkpath(local));
        Track localTrack;
        localTrack.path = QDir(local).filePath(u"local.wav"_s);
        localTrack.parentDir = local;
        localTrack.title = u"Local cover control"_s;
        QVERIFY(QFile::copy(fixture.path(amber, u"silent.wav"_s), localTrack.path));
        QImage localArt(64, 64, QImage::Format_RGB32);
        localArt.fill(Qt::magenta);
        QVERIFY(localArt.save(QDir(local).filePath(u"cover.png"_s)));
        player->resetQueue({localTrack, track(u"green"_s, account.id), shared});
        QTRY_COMPARE(table->rowCount(), 3);
        QTRY_COMPARE(player->queue().first().path, localTrack.path);
        activate(0);
        QVERIFY(showsPixels(Qt::magenta, Qt::magenta));
        activate(1);
        QVERIFY(showsPixels(green, green));
        QCOMPARE(fixture.traffic(amber).count(u"fetch:green"_s), 1);
        activate(2);
        QVERIFY(showsPixels(red, red));
        const auto originalHandle = client->snapshot().playbackArtwork.handle;

        const auto rotation = QUuid::createUuid();
        pages.clear();
        client->openCatalogue(rotation, 1, amber, u"orchard"_s);
        QTRY_COMPARE(pages.size(), 1);
        client->queryCatalogue(rotation, 2, ExtensionCatalogue::Search{u"rotate"_s, {}});
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        QTRY_COMPARE(fixture.status(runtime, amber).connections.size(), 2);
        const auto accounts = fixture.status(runtime, amber).connections;
        const auto replacement = std::ranges::find_if(accounts, [](const auto &row) {
            return row.connected && !row.retired;
        });
        QVERIFY(replacement != accounts.cend());
        QVERIFY(replacement->ref.id != account.id);
        client->closeCatalogue(rotation);

        auto replacementGreen = track(u"green"_s, replacement->ref.id);
        replacementGreen.extensionArtworkRef = u"shared"_s;
        player->resetQueue({track(u"shared"_s, replacement->ref.id), replacementGreen});
        QTRY_COMPARE(table->rowCount(), 2);
        activate(0);
        QVERIFY(showsPixels(blueCover, blueCover));
        QVERIFY(client->snapshot().playbackArtwork.handle != originalHandle);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 2);
        activate(1);
        QVERIFY(showsPixels(green, green));
        QCOMPARE(fixture.traffic(amber).count(u"fetch:green"_s), 2);
        QVERIFY(!window->findChild<ExtensionCatalogueView *>());
        QVERIFY(!fixture.traffic(amber).contains(u"unexpected-request"_s));
        const auto persistedAccount = replacement->ref;
        // Account 1 caches shared, digestless (admitted under its verified digest), and green;
        // the rotated account caches its own shared and green renditions after refetching.
        QTRY_COMPARE(cachedCovers(dbPath), 5);
        QTRY_VERIFY(plays());
        player->stop();
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        QVERIFY(write(fixture.path(amber, u"startup-account"_s), "replacement"));
        window.reset();
        QVERIFY(runtime.shutdown());

        NavigationFixture reopened({}, threaded);
        QVERIFY(reopened.start());
        window = reopened.makeWindow();
        window->resize(1200, 780);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        auto *restored = reopened.client()->player();
        QTRY_COMPARE(restored->queue().size(), 2);
        QCOMPARE(restored->queue().at(1).extensionConnectionId, persistedAccount.id);
        QCOMPARE(restored->queue().at(1).extensionArtworkRef, u"shared"_s);
        auto *restoredBar = window->findChild<PlayerBar *>()->findChild<AlbumArtView *>();
        auto *restoredSidebar = window->findChild<RightSidebar *>()->findChild<AlbumArtView *>();
        QCOMPARE(center(restoredBar->pixmap().toImage()), barFallback);
        QCOMPARE(center(restoredSidebar->pixmap().toImage()), sidebarFallback);
        press(window.get(), Qt::Key_1);
        auto *restoredScreen = window->findChild<QueueScreen *>();
        QVERIFY(restoredScreen && restoredScreen->isVisible());
        auto *restoredTable = restoredScreen->findChild<QueueTable *>();
        QVERIFY(restoredTable);
        QTRY_COMPARE(restoredTable->rowCount(), 2);
        restoredTable->setCurrentRow(1);
        press(restoredTable->navigationWidget(), Qt::Key_Return);
        QTRY_COMPARE(center(restoredBar->pixmap().toImage()), green);
        QTRY_COMPARE(center(restoredSidebar->pixmap().toImage()), green);
        QCOMPARE(restored->currentTrack().queueOccurrenceId, restored->queue().at(1).queueOccurrenceId);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:green"_s), 2);
        QVERIFY(!window->findChild<ExtensionCatalogueView *>());
        qInfo("Current pixels survived an authorized reopen and were revoked on readiness loss, skip and account replacement");
        captureTraffic(fixture, u"i75-head"_s);
        window.reset();
    }

    // Starts the threaded runtime, helper process, and MainWindow so the full
    // playback artwork admission and SQLite ArtworkCache reuse path runs end to end.
    void playbackArtworkWarmupReused()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false, true));
        const auto dbPath = StoreGeneration::select().artwork();
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; }, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber, true));
        const auto account = fixture.status(runtime, amber).connections.first().ref;
        auto window = runtime.makeWindow();
        window->resize(1200, 780);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QVERIFY(waitForArtworkBudget(runtime));

        auto *bar = window->findChild<PlayerBar *>()->findChild<AlbumArtView *>();
        auto *sidebar = window->findChild<RightSidebar *>()->findChild<AlbumArtView *>();
        QVERIFY(bar && sidebar);
        const auto barFallback = center(bar->pixmap().toImage());
        const auto sidebarFallback = center(sidebar->pixmap().toImage());
        for (auto *action : window->findChildren<QAction *>()) {
            if (action->text() == u"Show queue"_s) { action->trigger(); break; }
        }
        auto *screen = window->findChild<QueueScreen *>();
        QVERIFY(screen && screen->isVisible() && bar->isVisible());
        auto *table = screen->findChild<QueueTable *>();
        QVERIFY(table);

        Track warm;
        warm.path = MediaRef{amber, u"warm-digest"_s}.toUri();
        warm.title = u"Paper Satellites"_s;
        warm.artistName = u"Mara Wren"_s;
        warm.albumTitle = u"Orchard Sessions"_s;
        warm.extensionConnectionId = account.id;
        warm.extensionListingId = u"fixture-warm-digest"_s;

        auto *client = runtime.client();
        auto *player = client->player();
        const auto activate = [&](int row) {
            table->setCurrentRow(row);
            press(table->navigationWidget(), Qt::Key_Return);
        };
        const auto showsPixels = [&](const QColor &barColor, const QColor &sidebarColor) {
            return QTest::qWaitFor([&] {
                return center(bar->pixmap().toImage()) == barColor && center(sidebar->pixmap().toImage()) == sidebarColor;
            });
        };
        const auto plays = [&] {
            return client->backend()->state() == PlaybackBackend::State::Playing;
        };

        player->resetQueue({warm});
        QTRY_COMPARE(table->rowCount(), 1);

        // First play resolves without a digest, fetches once, verifies the digest, and warms the cache.
        activate(0);
        QTRY_VERIFY(plays());
        QVERIFY(showsPixels(green, green));
        QVERIFY(!client->snapshot().playbackArtwork.key);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:warm-digest"_s), 1);
        QTRY_COMPARE(player->queue().at(0).extensionArtworkSha256.size(), 64);

        // Second play resolves with the learned digest and reuses the warmed Detail rendition without refetching.
        player->stop();
        QVERIFY(showsPixels(barFallback, sidebarFallback));
        activate(0);
        QTRY_VERIFY(plays());
        QVERIFY(showsPixels(green, green));
        QVERIFY(client->snapshot().playbackArtwork.key.has_value());
        QCOMPARE(fixture.traffic(amber).count(u"fetch:warm-digest"_s), 1);
        QTRY_COMPARE(cachedCovers(dbPath), 1);

        player->stop();
        window.reset();
        QVERIFY(runtime.shutdown());
    }

    void artworkCache_data()
    {
        QTest::addColumn<QString>("mode");
        for (const auto *mode : {"private", "unusable", "read-only", "full", "public", "ungranted", "no-staging"})
            QTest::newRow(mode) << QString::fromLatin1(mode);
    }

    void artworkCache()
    {
        QFETCH(QString, mode);
        Fixture fixture;
        QVERIFY(fixture.install(false));
        const auto dbPath = StoreGeneration::select().artwork();
        if (mode == u"unusable"_s) QVERIFY(QDir().mkpath(dbPath));
        if (mode == u"read-only"_s) {
            NavigationFixture setup({}, threaded);
            QVERIFY(setup.start());
            QTRY_COMPARE(cachedCovers(dbPath), 0);
            QVERIFY(setup.shutdown());
            QVERIFY(QFile::setPermissions(dbPath, QFile::ReadOwner));
        }
        if (mode == u"no-staging"_s) {
            const auto staging = fixture.root.filePath(u"cache/extensions/"_s + amber);
            const auto target = fixture.root.filePath(u"staging-target"_s);
            QVERIFY(QDir().mkpath(QFileInfo(staging).absolutePath()));
            QVERIFY(QDir().mkpath(target));
            QVERIFY(QFile::link(target, staging));
        }
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber, mode != u"ungranted"_s));
        if (mode == u"public"_s) {
            const auto directory = QFileInfo(dbPath).absolutePath();
            QVERIFY(QFile::setPermissions(directory, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
                                                       | QFile::ReadOther | QFile::ExeOther));
            QVERIFY(QFile::setPermissions(dbPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadOther));
        }
        if (mode == u"full"_s)
            QVERIFY(runtime.client()->environment().stateSettings->setSetting(u"artwork.cacheBudgetBytes"_s, u"1"_s));
        auto window = runtime.makeWindow();
        window->resize(1024, 720);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        if (mode == u"full"_s) QVERIFY(waitForArtworkBudget(runtime, 1));
        if (mode == u"private"_s) QVERIFY(waitForArtworkBudget(runtime));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
        auto *view = window->findChild<ExtensionCatalogueView *>();
        QTRY_VERIFY(results(view));
        search(view, u"covers"_s);
        QTRY_VERIFY(containsText(view, u"Selected edition"_s));
        QTRY_VERIFY(results(view) && results(view)->count() == 3);
        if (mode == u"ungranted"_s || mode == u"no-staging"_s) {
            QTest::qWait(100);
            QVERIFY(rowImage(view, 1).isNull());
            QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 0);
            QCOMPARE(cachedCovers(dbPath), 0);
            captureTraffic(fixture, u"cache-"_s + mode);
            return;
        }
        QTRY_COMPARE(center(rowImage(view, 1)), red);
        QTRY_COMPARE(center(rowImage(view, 0)), green);
        QCOMPARE(rowImage(view, 1).pixelColor(0, 0).alpha(), 0);
        QCOMPARE(rowImage(view, 1).pixelColor(4, 16).alpha(), 128);
        QTRY_COMPARE(labelledCover(view, 96), red);
        QCOMPARE(fixture.traffic(amber).count(u"removed:shared"_s), 2);
        const bool persist = mode == u"private"_s;
        if (persist) {
            QTRY_COMPARE(cachedCovers(dbPath), 3);
            QVERIFY(!(QFileInfo(dbPath).permissions() & (QFile::ReadGroup | QFile::ReadOther)));
        }
        search(view, u"cover-grid"_s);
        QTRY_VERIFY(results(view) && results(view)->viewMode() == QListView::IconMode);
        QTRY_COMPARE(center(rowImage(view, 1)), red);
        QTRY_COMPARE(labelledCover(view, 96), red);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), persist ? 3 : 4);
        // A shown cover is admitted to the cache by its worker afterwards.
        if (persist) QTRY_COMPARE(cachedCovers(dbPath), 5);
        else QCOMPARE(cachedCovers(dbPath), mode == u"unusable"_s ? -1 : 0);
        qInfo("Cache %s: %d shared fetches, %d extension rows", qPrintable(mode),
              int(fixture.traffic(amber).count(u"fetch:shared"_s)), cachedCovers(dbPath));
        if (persist) {
            screenshot(*window, u"i54-grid-and-header"_s);
            const auto original = fixture.status(runtime, amber).connections.first().ref;
            window.reset();
            QVERIFY(runtime.shutdown());
            NavigationFixture reopened({}, threaded);
            QVERIFY(reopened.start());
            window = reopened.makeWindow();
            window->resize(1024, 720);
            window->show();
            QVERIFY(QTest::qWaitForWindowExposed(window.get()));
            QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
            choose(*window, u"Amber Studio: Orchard catalogue"_s);
            QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
            view = window->findChild<ExtensionCatalogueView *>();
            QTRY_VERIFY(results(view));
            search(view, u"covers"_s);
            QTRY_COMPARE(center(rowImage(view, 1)), red);
            QTRY_COMPARE(labelledCover(view, 96), red);
            QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 3);
            const auto reopenedAccount = fixture.status(reopened, amber).connections.first().ref;
            QCOMPARE(reopenedAccount.id, original.id);
            QVERIFY(reopenedAccount.generation > original.generation);
            window.reset();
            QVERIFY(reopened.shutdown());
        }
        captureTraffic(fixture, u"cache-"_s + mode);
    }

    void artworkJourney()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber, true));
        const auto first = fixture.status(runtime, amber).connections.first().ref;
        auto window = runtime.makeWindow();
        window->resize(1024, 720);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
        auto *view = window->findChild<ExtensionCatalogueView *>();
        QTRY_VERIFY(results(view));

        QVERIFY(waitForArtworkBudget(runtime));
        search(view, u"covers"_s);
        QTRY_COMPARE(center(rowImage(view, 1)), red);
        auto *list = results(view);
        list->setCurrentRow(1);
        press(list, Qt::Key_Return);
        QVERIFY2(QTest::qWaitFor([&] { return labelledCover(view, 192) == red; }),
                 qPrintable(coverState(view) + u"\ntraffic: "_s + fixture.traffic(amber).join(u" "_s)));
        QVERIFY(containsText(view, u"Exact selected edition"_s));
        QCOMPARE(fixture.traffic(amber).count(u"detail:cover-1"_s), 1);
        QCOMPARE(fixture.traffic(amber).count(u"removed:shared"_s), 3);
        screenshot(*window, u"i54-exact-detail"_s);
        window->activateWindow();
        QTRY_VERIFY(window->isActiveWindow());
        press(button(view, u"Back"_s), Qt::Key_Escape);
        QTRY_COMPARE(results(view), list);
        QCOMPARE(list->currentRow(), 1);
        QVERIFY(list->hasFocus());
        QCOMPARE(center(rowImage(view, 1)), red);

        search(view, u"cover-bad-header"_s);
        QTRY_VERIFY(containsText(view, u"This layout is unavailable. Showing standard catalogue details."_s));
        QTRY_COMPARE(center(rowImage(view, 1)), red);
        QVERIFY(!containsText(view, u"Selected edition"_s));
        search(view, u"cover-refusals"_s);
        QTRY_VERIFY(results(view) && results(view)->count() == 5);
        QTRY_VERIFY(fixture.traffic(amber).contains(u"fetch:unsupported"_s));
        QTRY_COMPARE(center(rowImage(view, 0)), green);
        for (int row = 1; row < 5; ++row) {
            QVERIFY(rowImage(view, row).isNull());
            QVERIFY(results(view)->item(row)->data(Qt::AccessibleDescriptionRole).toString().startsWith(u"Artwork unavailable"_s));
        }
        screenshot(*window, u"i54-usable-fallback"_s);

        for (int attempt = 1; attempt <= 2; ++attempt) {
            search(view, u"mutable"_s);
            QTRY_COMPARE(center(rowImage(view, 0)), attempt == 1 ? red : blueCover);
            QCOMPARE(fixture.traffic(amber).count(u"fetch:mutable"_s), attempt);
        }
        search(view, u"late-ack"_s);
        QTRY_COMPARE(fixture.traffic(amber).count(u"removed:late-ack"_s), 1);
        QVERIFY(rowImage(view, 0).isNull());
        search(view, u"replacement-cover"_s);
        QTRY_COMPARE(center(rowImage(view, 0)), green);
        QCOMPARE(fixture.traffic(amber).count(u"late-release-after-cancel"_s), 1);

        search(view, u"empty"_s);
        QTRY_VERIFY(containsText(view, u"No catalogue results."_s));
        QVERIFY(!results(view));
        search(view, u"covers"_s);
        QTRY_COMPARE(center(rowImage(view, 1)), red);
        const auto sameDigestFetches = fixture.traffic(amber).count(u"fetch:green"_s);
        search(view, u"rotate"_s);
        QTRY_VERIFY(containsText(view, u"Connection changed or disconnected. Open Accounts and activity for its status."_s));
        QVERIFY(!results(view));
        QTRY_COMPARE(fixture.status(runtime, amber).connections.size(), 2);
        QVERIFY(std::ranges::any_of(fixture.status(runtime, amber).connections, [&](const auto &row) {
            return row.retired && row.ref.id == first.id;
        }));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(results(view));
        search(view, u"covers"_s);
        QTRY_COMPARE(center(rowImage(view, 1)), blueCover);
        QTRY_COMPARE(center(rowImage(view, 0)), green);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:green"_s), sameDigestFetches + 1);
        QTRY_COMPARE(labelledCover(view, 96), blueCover);
        screenshot(*window, u"i54-second-account"_s);
        qInfo("Equal shared refs rendered red and blue under two local accounts of one helper");

        const auto observer = QUuid::createUuid();
        QSignalSpy pages(runtime.client(), &CoreClient::catalogueUpdated);
        runtime.client()->openCatalogue(observer, 1, amber, u"orchard"_s);
        QTRY_COMPARE(pages.size(), 1);
        runtime.client()->queryCatalogue(observer, 2, ExtensionCatalogue::Search{u"artwork-off"_s, {}});
        QTRY_VERIFY(results(view) && results(view)->count() == 3 && rowImage(view, 1).isNull());
        runtime.client()->closeCatalogue(observer);

        search(view, u"signed-out"_s);
        QTRY_VERIFY(containsText(view, u"Sign-in required. Open Accounts and activity to connect or sign in."_s));
        QVERIFY(!results(view));
        QVERIFY(!fixture.traffic(amber).contains(u"unexpected-request"_s));
        captureTraffic(fixture, u"pixels-and-navigation"_s);
    }

    void artworkOwnership()
    {
        using namespace ExtensionCatalogue;
        using namespace ExtensionArtwork;
        Fixture fixture;
        QVERIFY(fixture.install(false));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber, true));
        auto *client = runtime.client();
        QSignalSpy pages(client, &CoreClient::catalogueUpdated);
        QSignalSpy images(client, &CoreClient::catalogueArtworkUpdated);
        const auto first = QUuid::createUuid();
        const auto second = QUuid::createUuid();
        for (const auto &route : {first, second}) {
            client->openCatalogue(route, 1, amber, u"orchard"_s);
            QTRY_COMPARE(pages.size(), 1);
            QVERIFY(qvariant_cast<Update>(pages.takeFirst().first()).reply.ok());
            client->queryCatalogue(route, 2, ExtensionCatalogue::Search{u"covers"_s, {}});
            QTRY_COMPARE(pages.size(), 1);
            const auto page = qvariant_cast<Update>(pages.first().first());
            QVERIFY(page.reply.ok());
            if (route == first) pages.clear();
        }
        // The second route has the same account and a current page with a
        // descriptor for the same ref. Its owner never issued the first handle.
        const auto other = qvariant_cast<Update>(pages.takeFirst().first()).reply.value.value();
        client->queryCatalogue(first, 3, ExtensionCatalogue::Search{u"covers"_s, {}});
        QTRY_COMPARE(pages.size(), 1);
        const auto original = qvariant_cast<Update>(pages.takeFirst().first()).reply.value.value();
        QVERIFY(original.session == other.session);
        const auto descriptor = std::get<Page>(original.content).items.at(1).artwork.value();
        const auto otherDescriptor = std::get<Page>(other.content).items.at(1).artwork.value();
        QCOMPARE(descriptor.ref, otherDescriptor.ref);
        QVERIFY(descriptor.handle != otherDescriptor.handle);
        client->requestCatalogueArtwork({first, descriptor.handle, 3, 1, false, Size::Row, {}});
        QTRY_COMPARE(images.size(), 1);
        const auto owned = qvariant_cast<RouteImage>(images.takeFirst().first());
        QCOMPARE(routePixel(owned), red);
        QVERIFY(owned.admission.has_value());
        const CachedRendition cached{*owned.admission, owned.rgba};
        client->requestCatalogueArtwork({second, descriptor.handle, 2, 2, false, Size::Row, cached});
        QTRY_COMPARE(images.size(), 1);
        const auto denied = qvariant_cast<RouteImage>(images.takeFirst().first());
        QCOMPARE(denied.token, 2u);
        QVERIFY2(denied.rgba.isEmpty(), "A cached cover crossed catalogue navigation ownership");
        client->requestCatalogueArtwork({second, otherDescriptor.handle, 2, 3, false, Size::Row, cached});
        QTRY_COMPARE(images.size(), 1);
        QCOMPARE(routePixel(qvariant_cast<RouteImage>(images.takeFirst().first())), red);
        QCOMPARE(fixture.traffic(amber).count(u"fetch:shared"_s), 1);
        qInfo("Live cached rendition hit with the current handle and refused with the other route's handle");
        captureTraffic(fixture, u"ownership"_s);
    }

    void artworkVisibleWindow()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber, true));
        auto window = runtime.makeWindow();
        window->resize(1024, 720);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
        auto *view = window->findChild<ExtensionCatalogueView *>();
        QTRY_VERIFY(results(view));
        QElapsedTimer timer;
        timer.start();
        search(view, u"cover-limit"_s);
        QTRY_VERIFY(results(view) && results(view)->count() == 200);
        auto *list = results(view);
        QTRY_COMPARE(center(rowImage(view, 0)), green);
        QCOMPARE(center(rowImage(view, 1)), green);
        QCOMPARE(center(rowImage(view, 2)), green);
        const auto initialMs = timer.elapsed();
        const auto fetches = [&] { return fixture.traffic(amber).filter(u"fetch:"_s).size(); };
        const int initial = int(fetches());
        QVERIFY(initial < 25);
        QVERIFY(rowImage(view, 199).isNull());
        list->setCurrentRow(199);
        list->scrollToBottom();
        QTRY_COMPARE(center(rowImage(view, 199)), green);
        QCOMPARE(list->currentRow(), 199);
        QVERIFY(list->verticalScrollBar()->value() == list->verticalScrollBar()->maximum());
        QCOMPARE(fixture.traffic(amber).count(u"fetch:large"_s), 1);
        QVERIFY(fetches() < 40);
        qsizetype retainedBytes = 0;
        for (int i = 0; i < list->count(); ++i) retainedBytes += rowImage(view, i).sizeInBytes();
        QVERIFY(retainedBytes <= 200 * 32 * 32 * 4);
        int stagedPeak = 0;
        for (const auto &line : fixture.traffic(amber).filter(u"staged-count:"_s))
            stagedPeak = std::max(stagedPeak, line.sliced(13).toInt());
        QVERIFY(stagedPeak >= 1 && stagedPeak <= 2);
        struct rusage usage{};
        QVERIFY(getrusage(RUSAGE_SELF, &usage) == 0);
        qInfo("200 rows: %d initial / %lld scroll fetches, %d peak staged, %lld row pixel bytes, %ld KiB peak RSS, %lld ms first cover",
              initial, static_cast<long long>(fetches()), stagedPeak, static_cast<long long>(retainedBytes), usage.ru_maxrss,
              static_cast<long long>(initialMs));
        search(view, u"late-ack"_s);
        QTRY_COMPARE(fixture.traffic(amber).count(u"removed:late-ack"_s), 1);
        timer.restart();
        search(view, u"empty"_s);
        QTRY_VERIFY(containsText(view, u"No catalogue results."_s));
        QTRY_COMPARE(fixture.traffic(amber).count(u"late-release-after-cancel"_s), 1);
        QVERIFY(!results(view));
        qInfo("Canceled late artwork and displayed empty results in %lld ms", static_cast<long long>(timer.elapsed()));
        captureTraffic(fixture, u"visible-window"_s);
    }

    void shutdownRetiresPlaybackArtwork()
    {
        const auto track = [](const QString &ref, const QString &accountId) {
            Track row;
            row.path = MediaRef{amber, ref}.toUri();
            row.title = u"Paper Satellites"_s;
            row.artistName = u"Mara Wren"_s;
            row.albumTitle = u"Orchard Sessions"_s;
            row.extensionConnectionId = accountId;
            row.extensionListingId = u"fixture-"_s + ref;
            return row;
        };

        // Direct ExtensionHost::shutdown() while a playback artwork request is
        // in flight must cancel it immediately and finish cleanly without
        // waiting for PlayerCore teardown or hitting shutdownDeadline.
        {
            Fixture fixture;
            QVERIFY(fixture.install(false, true));
            NavigationFixture runtime({}, RuntimeHost::Mode::Inline);
            QVERIFY(runtime.start());
            QVERIFY(fixture.storageReady(runtime));
            QVERIFY(fixture.connectHelper(runtime, amber, true));
            const auto account = fixture.status(runtime, amber).connections.first().ref;
            auto &host = *runtime.core().extensionHost();

            runtime.client()->player()->resetQueue({track(u"late-ack"_s, account.id)});
            QVERIFY(runtime.drain());
            runtime.core().player()->playAt(0);
            QTRY_VERIFY(!host.playbackArtwork().handle.isNull());
            host.requestPlaybackArtwork(host.playbackArtwork().handle, {});
            QTRY_COMPARE(fixture.traffic(amber).count(u"removed:late-ack"_s), 1);

            QSignalSpy offerChanged(&host, &ExtensionHost::playbackArtworkChanged);
            QSignalSpy coverReady(&host, &ExtensionHost::playbackArtworkReady);
            std::optional<bool> shutdownClean;
            std::optional<bool> nestedShutdownClean;
            QObject::connect(&host, &ExtensionHost::playbackArtworkChanged, &host, [&] {
                host.shutdown(std::chrono::milliseconds(1500), [&](bool clean) { nestedShutdownClean = clean; });
            }, Qt::DirectConnection);
            QElapsedTimer timer;
            timer.start();
            host.shutdown(std::chrono::milliseconds(1500), [&](bool clean) { shutdownClean = clean; });
            QVERIFY(host.playbackArtwork().handle.isNull());
            QCOMPARE(offerChanged.size(), 1);
            QVERIFY(!nestedShutdownClean.has_value() || *nestedShutdownClean);
            QTRY_VERIFY(shutdownClean.has_value() && nestedShutdownClean.has_value());
            QCOMPARE(*shutdownClean, true);
            QCOMPARE(*nestedShutdownClean, true);
            QVERIFY2(timer.elapsed() < 1200, qPrintable(QString::number(timer.elapsed())));
            QCOMPARE(coverReady.size(), 0);
        }

        // Direct ExtensionHost::shutdown() while a 4096x4096 playback artwork
        // decode/scale job is active on artworkWorker must cancel the permit
        // immediately and finish cleanly without hitting shutdownDeadline.
        {
            Fixture fixture;
            QVERIFY(fixture.install(false, true));
            NavigationFixture runtime({}, RuntimeHost::Mode::Inline);
            QVERIFY(runtime.start());
            QVERIFY(fixture.storageReady(runtime));
            QVERIFY(fixture.connectHelper(runtime, amber, true));
            const auto account = fixture.status(runtime, amber).connections.first().ref;
            auto &host = *runtime.core().extensionHost();

            runtime.client()->player()->resetQueue({track(u"large"_s, account.id)});
            QVERIFY(runtime.drain());
            runtime.core().player()->playAt(0);
            QTRY_VERIFY(!host.playbackArtwork().handle.isNull());

            // Arm observers before triggering the request and hold the worker
            // after decode admission until shutdown cancels its permit.
            QSignalSpy offerChanged(&host, &ExtensionHost::playbackArtworkChanged);
            QSignalSpy coverReady(&host, &ExtensionHost::playbackArtworkReady);
            struct DecodeSync {
                std::atomic_bool admitted{false};
                std::atomic_bool sawCanceled{false};
                std::atomic_bool release{false};
            };
            auto sync = std::make_shared<DecodeSync>();
            ExtensionArtwork::setDecodeHookForTesting([sync](const ExtensionArtwork::Permit &permit) {
                sync->admitted.store(true, std::memory_order_release);
                const QDeadlineTimer safety(5000);
                while (!sync->release.load(std::memory_order_acquire) && permit.active() && !safety.hasExpired()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                sync->sawCanceled.store(!permit.active(), std::memory_order_release);
            });
            const auto clearDecodeHook = qScopeGuard([sync] {
                sync->release.store(true, std::memory_order_release);
                ExtensionArtwork::setDecodeHookForTesting({});
            });

            host.requestPlaybackArtwork(host.playbackArtwork().handle, {});
            QTRY_VERIFY(sync->admitted.load(std::memory_order_acquire));
            QCOMPARE(coverReady.size(), 0);

            std::optional<bool> shutdownClean;
            QElapsedTimer timer;
            timer.start();
            host.shutdown(std::chrono::milliseconds(1500), [&](bool clean) { shutdownClean = clean; });
            QVERIFY(host.playbackArtwork().handle.isNull());
            QCOMPARE(offerChanged.size(), 1);
            QTRY_VERIFY(shutdownClean.has_value());
            QCOMPARE(*shutdownClean, true);
            QVERIFY(sync->sawCanceled.load(std::memory_order_acquire));
            QVERIFY2(timer.elapsed() < 1200, qPrintable(QString::number(timer.elapsed())));
            QCOMPARE(coverReady.size(), 0);
            QCOMPARE(fixture.traffic(amber).count(u"removed:large"_s), 0);
        }

        // Direct ExtensionHost::shutdown() while a playback artwork request is
        // queued behind busy catalogue artwork slots must retire the waiter so
        // releasing those slots during shutdown does not issue a fresh fetch.
        {
            Fixture fixture;
            QVERIFY(fixture.install(false, true));
            NavigationFixture runtime({}, RuntimeHost::Mode::Inline);
            QVERIFY(runtime.start());
            QVERIFY(fixture.storageReady(runtime));
            QVERIFY(fixture.connectHelper(runtime, amber, true));
            const auto account = fixture.status(runtime, amber).connections.first().ref;
            auto &host = *runtime.core().extensionHost();

            const QList<QUuid> routes{QUuid::createUuid(), QUuid::createUuid()};
            QSignalSpy pages(runtime.client(), &CoreClient::catalogueUpdated);
            for (const auto &route : routes) {
                runtime.client()->openCatalogue(route, 1, amber, u"orchard"_s);
                QTRY_COMPARE(pages.size(), 1);
                pages.clear();
                runtime.client()->queryCatalogue(route, 2, ExtensionCatalogue::Search{u"late-ack"_s, {}});
                QTRY_COMPARE(pages.size(), 1);
                const auto update = qvariant_cast<ExtensionCatalogue::Update>(pages.takeFirst().first());
                QVERIFY(update.reply.ok());
                const auto &item = std::get<ExtensionCatalogue::Page>(update.reply.value->content).items.first();
                QVERIFY(item.artwork);
                runtime.client()->requestCatalogueArtwork({route, item.artwork->handle, 2, 1, false,
                                                           ExtensionArtwork::Size::Row, {}});
            }
            QTRY_COMPARE(fixture.traffic(amber).count(u"removed:late-ack"_s), 2);

            runtime.client()->player()->resetQueue({track(u"digestless"_s, account.id)});
            QVERIFY(runtime.drain());
            runtime.core().player()->playAt(0);
            QTRY_VERIFY(!host.playbackArtwork().handle.isNull());
            host.requestPlaybackArtwork(host.playbackArtwork().handle, {});
            QVERIFY(runtime.drain());
            QCOMPARE(fixture.traffic(amber).count(u"fetch:digestless"_s), 0);

            std::optional<bool> shutdownClean;
            QElapsedTimer timer;
            timer.start();
            host.shutdown(std::chrono::milliseconds(1500), [&](bool clean) { shutdownClean = clean; });
            QVERIFY(host.playbackArtwork().handle.isNull());
            QTRY_VERIFY(shutdownClean.has_value());
            QCOMPARE(*shutdownClean, true);
            QVERIFY2(timer.elapsed() < 1200, qPrintable(QString::number(timer.elapsed())));
            QCOMPARE(fixture.traffic(amber).count(u"fetch:digestless"_s), 0);
        }
    }

    void catalogueTabViewportHeights()
    {
        using namespace ExtensionCatalogue;

        ExtensionCatalogueView view(nullptr, nullptr);
        view.m_extension = u"org.muzaiten.ytm"_s;
        view.m_extensionName = u"YouTube Music"_s;
        view.m_ready = true;
        view.m_destinations = {
            {u"home"_s, u"Home"_s},
            {u"mixes"_s, u"Mixes & Radio"_s},
            {u"explore"_s, u"Explore"_s},
            {u"library"_s, u"Library"_s},
            {u"playlists"_s, u"Playlists"_s},
            {u"liked"_s, u"Liked Songs"_s},
            {u"history"_s, u"History"_s},
        };
        view.m_title->setText(u"YouTube Music"_s);
        view.rebuildDestinationTabs();
        view.resize(1360, 860);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QTest::qWait(30);

        const QString shotDir = qEnvironmentVariable("MUZAITEN_TAB_SHOT_DIR");
        if (!shotDir.isEmpty()) QDir().mkpath(shotDir);
        const auto maybeShot = [&](const QString &name) {
            if (!shotDir.isEmpty()) {
                QTest::qWait(25);
                QVERIFY(view.grab().save(shotDir + u"/"_s + name + u".png"_s));
            }
        };

        auto makeTrackItem = [](int n, const QString &prefix = u"Track"_s) {
            Item it;
            it.kind = SubjectKind::Recording;
            it.source.ref = {u"example"_s, u"video"_s, u"vid-%1-%2"_s.arg(prefix).arg(n)};
            Listing listing;
            listing.source = Source{{u"example"_s, u"video"_s, it.source.ref.key}, ReportedScope::Account};
            listing.playable = Playability::Playable;
            it.listing = std::move(listing);
            it.fields.title = u"%1 %2"_s.arg(prefix).arg(n);
            Credit cr;
            cr.name = u"Artist %1"_s.arg((n % 5) + 1);
            it.fields.credits = QVector<Credit>{cr};
            it.fields.released = u"%1"_s.arg(2020 + (n % 6));
            it.fields.durationMs = quint64((150 + n * 7) * 1000);
            return it;
        };
        auto makePlaylistItem = [](int n, const QString &prefix = u"Playlist"_s) {
            Item it;
            it.kind = SubjectKind::Playlist;
            it.source.ref = {u"example"_s, u"playlist"_s, u"PL-%1-%2"_s.arg(prefix).arg(n)};
            it.fields.title = u"%1 %2"_s.arg(prefix).arg(n);
            return it;
        };
        auto makeRows = [](int start, int count) {
            QVector<int> rows;
            rows.reserve(count);
            for (int i = 0; i < count; ++i) rows.append(start + i);
            return rows;
        };
        auto makeShelfComponents = [](const QString &pageTitle,
                                      const QVector<std::tuple<QString, Component::Kind, QVector<int>>> &shelves) {
            Presentation pres;
            pres.mode = Presentation::Mode::Layout;
            if (!pageTitle.isEmpty()) {
                Component hdr;
                hdr.kind = Component::Kind::Header;
                hdr.text = pageTitle;
                pres.components.append(hdr);
            }
            for (const auto &[heading, kind, rows] : shelves) {
                Component h;
                h.kind = Component::Kind::Heading;
                h.text = heading;
                pres.components.append(h);
                Component body;
                body.kind = kind;
                body.rows = rows;
                pres.components.append(body);
            }
            return pres;
        };

        const int scrollVpH = view.m_pageScroll->viewport()->height();
        QVERIFY2(scrollVpH > 650, qPrintable(QString::number(scrollVpH)));

        // 1. Playlists / Library: single-shelf wrapping grid of 25 items must fill full viewport height.
        {
            view.m_destination = u"playlists"_s;
            view.m_pageQuery = Browse{u"playlists"_s, {}};
            view.rebuildDestinationTabs();
            Page page;
            for (int i = 0; i < 25; ++i) page.items.append(makePlaylistItem(i + 1));
            const auto pres = makeShelfComponents({}, {{u"Library"_s, Component::Kind::Grid, makeRows(0, 25)}});
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            auto *grid = view.findChild<QListWidget *>(u"catalogueResults"_s);
            QVERIFY(grid != nullptr);
            QVERIFY(grid->isWrapping());
            QVERIFY2(grid->height() >= scrollVpH * 0.78,
                     qPrintable(u"Playlists single-shelf grid height=%1 vs vp=%2"_s.arg(grid->height()).arg(scrollVpH)));
            QVERIFY(!view.m_pageTrailingSpacer->isVisible());
            maybeShot(u"tab_playlists_single_grid"_s);
        }

        // 2. Liked Songs: single-shelf track table + bottom Load more tracks footer fills viewport; top Next page hidden.
        {
            view.m_destination = u"liked"_s;
            view.m_pageQuery = Browse{u"liked"_s, {}};
            view.rebuildDestinationTabs();
            Page page;
            page.next = QUuid::createUuid();
            for (int i = 0; i < 25; ++i) page.items.append(makeTrackItem(i + 1, u"Liked"_s));
            const auto pres = makeShelfComponents(
                u"Liked Music"_s,
                {{u"Liked Songs"_s, Component::Kind::List, makeRows(0, 25)}});
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            QVERIFY(view.m_likedTrackTable != nullptr);
            QVERIFY(view.m_likedLoadMoreBtn != nullptr);
            QVERIFY(view.m_likedLoadMoreBtn->isVisible());
            QVERIFY(!view.m_nextButton->isVisible());
            QVERIFY2(view.m_likedTrackTable->height() >= scrollVpH * 0.68,
                     qPrintable(u"Liked Songs table height=%1 vs vp=%2"_s.arg(view.m_likedTrackTable->height()).arg(scrollVpH)));
            QVERIFY(!view.m_pageTrailingSpacer->isVisible());
            maybeShot(u"tab_liked_songs"_s);
        }

        // 3. Home: horizontal grid carousel + vertical track table must stretch table to fill remaining viewport.
        {
            view.m_destination = u"home"_s;
            view.m_pageQuery = Browse{u"home"_s, {}};
            view.rebuildDestinationTabs();
            Page page;
            for (int i = 0; i < 12; ++i) page.items.append(makePlaylistItem(i + 1, u"Listen again"_s));
            for (int i = 0; i < 20; ++i) page.items.append(makeTrackItem(i + 1, u"Mix Track"_s));
            const auto pres = makeShelfComponents({}, {
                {u"Listen again"_s, Component::Kind::Grid, makeRows(0, 12)},
                {u"Song mixes"_s, Component::Kind::List, makeRows(12, 20)},
            });
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            auto *carousel = view.findChild<QListWidget *>(u"catalogueResults"_s);
            auto *tbl = view.findChild<CatalogueTrackTable *>(u"catalogueTrackTable"_s);
            QVERIFY(carousel && tbl);
            QVERIFY(!carousel->isWrapping());
            QVERIFY2(carousel->height() < 300, qPrintable(QString::number(carousel->height())));
            QVERIFY2(tbl->height() >= scrollVpH - carousel->height() - 150,
                     qPrintable(u"Home track table height=%1 carousel=%2 vp=%3"_s.arg(tbl->height()).arg(carousel->height()).arg(scrollVpH)));
            QVERIFY(!view.m_pageTrailingSpacer->isVisible());
            maybeShot(u"tab_home_mixed"_s);
        }

        // 4. Mixes & Radio: single-shelf grid and mixed shelves both fill viewport cleanly.
        {
            view.m_destination = u"mixes"_s;
            view.m_pageQuery = Browse{u"mixes"_s, {}};
            view.rebuildDestinationTabs();
            Page page;
            for (int i = 0; i < 18; ++i) page.items.append(makePlaylistItem(i + 1, u"Supermix"_s));
            const auto pres = makeShelfComponents(
                u"Mixes & Radio"_s,
                {{u"Mixed for you"_s, Component::Kind::Grid, makeRows(0, 18)}});
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            auto *grid = view.findChild<QListWidget *>(u"catalogueResults"_s);
            QVERIFY(grid != nullptr);
            QVERIFY(grid->isWrapping());
            QVERIFY2(grid->height() >= scrollVpH * 0.72,
                     qPrintable(u"Mixes single-shelf grid height=%1 vs vp=%2"_s.arg(grid->height()).arg(scrollVpH)));
            maybeShot(u"tab_mixes_single_grid"_s);
        }

        // 5. History: multiple track tables get generous height, and collapsing others expands the remaining shelf to full viewport.
        {
            view.m_destination = u"history"_s;
            view.m_pageQuery = Browse{u"history"_s, {}};
            view.rebuildDestinationTabs();
            Page page;
            for (int i = 0; i < 60; ++i) page.items.append(makeTrackItem(i + 1, u"History"_s));
            const auto pres = makeShelfComponents({}, {
                {u"Today"_s, Component::Kind::List, makeRows(0, 20)},
                {u"Yesterday"_s, Component::Kind::List, makeRows(20, 20)},
                {u"Last week"_s, Component::Kind::List, makeRows(40, 20)},
            });
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            QCOMPARE(view.m_pageTrackTables.size(), 3);
            for (const auto &tbl : view.m_pageTrackTables) {
                QVERIFY2(tbl->height() >= 240,
                         qPrintable(u"History multi-shelf table height=%1"_s.arg(tbl->height())));
            }
            maybeShot(u"tab_history_multi"_s);

            view.toggleSectionFolded(u"yesterday"_s);
            view.toggleSectionFolded(u"last week"_s);
            QTest::qWait(30);
            QVERIFY2(view.m_pageTrackTables.first()->height() >= scrollVpH * 0.68,
                     qPrintable(u"History single expanded height=%1 vs vp=%2"_s.arg(view.m_pageTrackTables.first()->height()).arg(scrollVpH)));
        }

        // 6. Explore: multi-shelf horizontal carousels stay compact single rows.
        {
            view.m_destination = u"explore"_s;
            view.m_pageQuery = Browse{u"explore"_s, {}};
            view.rebuildDestinationTabs();
            Page page;
            for (int i = 0; i < 30; ++i) page.items.append(makePlaylistItem(i + 1, u"Explore"_s));
            const auto pres = makeShelfComponents({}, {
                {u"New albums & singles"_s, Component::Kind::Grid, makeRows(0, 10)},
                {u"Moods & genres"_s, Component::Kind::Grid, makeRows(10, 10)},
                {u"Charts"_s, Component::Kind::Grid, makeRows(20, 10)},
            });
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            const auto lists = view.findChildren<QListWidget *>(u"catalogueResults"_s);
            QCOMPARE(lists.size(), 3);
            for (auto *l : lists) {
                QVERIFY(!l->isWrapping());
                QVERIFY(l->height() < 300);
            }
            maybeShot(u"tab_explore_carousels"_s);
        }

        // 7. Finite Playlist detail view: no selection bar, single primary Play now + overflow menu,
        //    scrollable hero collapse/expand, no manual Load more button, and ScrollPerItem nearBottomReached.
        {
            Item root = makePlaylistItem(1, u"My Playlist"_s);
            QVector<Item> detailTracks;
            for (int i = 0; i < 50; ++i) detailTracks.append(makeTrackItem(i + 1, u"Detail"_s));
            Presentation pres;
            pres.mode = Presentation::Mode::Layout;
            view.m_stack->setCurrentWidget(view.m_detail);
            view.displayDetail(1, root, pres, detailTracks, QUuid::createUuid(), 120, false, false);
            view.controls();
            QTest::qWait(30);

            maybeShot(u"tab_detail_playlist"_s);
            const int detailVpH = view.m_detailScroll->viewport()->height();
            QVERIFY(view.m_detailTable != nullptr);
            QVERIFY(!view.findChild<QFrame *>(u"catalogueDetailSelectionBar"_s));
            QVERIFY(view.shouldAutoPaginateDetail());
            QVERIFY(view.m_detailLoadMoreBtn != nullptr);
            QVERIFY(!view.m_detailLoadMoreBtn->isVisible());
            QVERIFY(view.m_detailFooterWidget != nullptr && view.m_detailFooterWidget->isVisible());

            auto *overflowBtn = view.findChild<QToolButton *>(u"catalogueDetailOverflow"_s);
            QVERIFY(overflowBtn && overflowBtn->isVisible() && overflowBtn->menu());
            QVERIFY(!overflowBtn->menu()->actions().isEmpty());

            QVERIFY(view.m_detailHeroClip != nullptr);
            const int heroInitialH = view.m_detailHeroClip->height();
            const int tableInitialH = view.m_detailTable->height();
            QVERIFY2(heroInitialH > 150, qPrintable(QString::number(heroInitialH)));
            QVERIFY2(tableInitialH >= detailVpH - 390,
                     qPrintable(u"Detail table height=%1 vs vp=%2"_s.arg(tableInitialH).arg(detailVpH)));

            // Simulate downward wheel scrolling over table viewport to collapse hero smoothly.
            QVERIFY(view.m_pageScroll->findChild<OverlayScrollBar *>() != nullptr);
            QVERIFY(view.m_detailScroll->findChild<OverlayScrollBar *>() != nullptr);
            QCOMPARE(view.m_detailTable->findChildren<OverlayScrollBar *>().size(), 2);
            for (int tick = 0; tick < 6; ++tick) {
                QWheelEvent down(QPointF(40, 40), view.m_detailTable->viewport()->mapToGlobal(QPoint(40, 40)),
                                 QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(view.m_detailTable->viewport(), &down);
            }
            QTRY_COMPARE_WITH_TIMEOUT(view.m_detailHeroClip->height(), 0, 1000);
            QVERIFY2(view.m_detailTable->height() > tableInitialH + 140,
                     qPrintable(u"Collapsed table height=%1 vs initial=%2"_s.arg(view.m_detailTable->height()).arg(tableInitialH)));

            // Verify nearBottomReached fires when scrolled near bottom of 50-track table.
            QSignalSpy nearBottomSpy(view.m_detailTable, &CatalogueTrackTable::nearBottomReached);
            auto *vbar = view.m_detailTable->verticalScrollBar();
            QVERIFY(vbar->maximum() > 0);
            vbar->setValue(vbar->maximum());
            QTest::qWait(20);
            QVERIFY2(nearBottomSpy.count() >= 1, "CatalogueTrackTable::nearBottomReached did not fire");

            // Scroll back to top and wheel up to restore hero smoothly.
            vbar->setValue(0);
            for (int tick = 0; tick < 6; ++tick) {
                QWheelEvent up(QPointF(40, 40), view.m_detailTable->viewport()->mapToGlobal(QPoint(40, 40)),
                               QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(view.m_detailTable->viewport(), &up);
            }
            QTRY_COMPARE_WITH_TIMEOUT(view.m_detailHeroClip->height(), heroInitialH, 1000);
        }

        // 8. Completed Finite Album detail (61 tracks, no next): footer hidden completely; Play now + overflow menu.
        {
            Item albumRoot;
            albumRoot.source.ref = {u"ytm"_s, u"album"_s, u"MPRE_ALB_61"_s};
            albumRoot.kind = SubjectKind::Release;
            albumRoot.fields.title = u"Grand Deluxe Album"_s;
            albumRoot.fields.released = u"2026-05-19"_s;
            Credit artistCredit;
            artistCredit.name = u"Featured Collective"_s;
            artistCredit.artist.emplace().ref = {u"ytm"_s, u"artist"_s, u"UC_ART_MAIN"_s};
            albumRoot.fields.credits = QVector<Credit>{artistCredit};

            QVector<Item> albumTracks;
            for (int i = 0; i < 61; ++i) {
                Item tr = makeTrackItem(i + 1, u"Album Track"_s);
                tr.trackNumber = i + 1;
                tr.fields.released = u"2026-05-19"_s;
                tr.release = ReleaseSummary{u"Grand Deluxe Album"_s, albumRoot.source.ref};
                tr.fields.credits = QVector<Credit>{artistCredit};
                albumTracks.append(tr);
            }

            Presentation pres;
            pres.mode = Presentation::Mode::Layout;
            Component actionsGroup;
            actionsGroup.kind = Component::Kind::Group;
            auto makeAct = [](const QString &label, const QString &target, int idx) {
                Component c;
                c.kind = Component::Kind::Action;
                c.text = label;
                c.action = Component::Action::Invoke;
                c.target = target;
                c.actionIndex = idx;
                c.actionRow = 0;
                return c;
            };
            actionsGroup.children.append(makeAct(u"Play now"_s, u"play-collection"_s, 0));
            actionsGroup.children.append(makeAct(u"Play next"_s, u"play-collection-next"_s, 1));
            actionsGroup.children.append(makeAct(u"Enqueue all"_s, u"enqueue-collection"_s, 2));
            pres.components.append(actionsGroup);
            Component subtitleText;
            subtitleText.kind = Component::Kind::Text;
            subtitleText.text = u"Album • 2026-05-19"_s;
            pres.components.append(subtitleText);

            view.m_stack->setCurrentWidget(view.m_detail);
            view.displayDetail(2, albumRoot, pres, albumTracks, {}, 61, false, false);
            view.controls();
            QTest::qWait(30);

            QVERIFY(view.m_detailFooterWidget != nullptr);
            QVERIFY(!view.m_detailFooterWidget->isVisible());
            QVERIFY(view.m_detailHeroMeta && view.m_detailHeroMeta->text().contains(u"61 tracks"_s));
            QCOMPARE(view.m_detailHeroMeta->textFormat(), Qt::PlainText);
            QVERIFY(view.m_detailTable->rowAt(0) != nullptr);
            QCOMPARE(view.m_detailTable->rowAt(0)->date, u"2026-05-19"_s);
            auto *playNowBtn = button(&view, u"Play now"_s);
            QVERIFY(playNowBtn != nullptr && playNowBtn->isEnabled());
            QVERIFY(button(&view, u"Play next"_s) == nullptr);
            QVERIFY(button(&view, u"Enqueue all"_s) == nullptr);
            auto *overflowBtn = view.findChild<QToolButton *>(u"catalogueDetailOverflow"_s);
            QVERIFY(overflowBtn && overflowBtn->menu());
            QStringList overflowLabels;
            for (auto *a : overflowBtn->menu()->actions()) {
                if (!a->isSeparator()) overflowLabels.append(a->text());
            }
            QVERIFY(overflowLabels.contains(u"Play next"_s));
            QVERIFY(overflowLabels.contains(u"Add to queue"_s));
            QVERIFY(overflowLabels.contains(u"Go to artist"_s));
            QVERIFY(overflowLabels.contains(u"Refresh"_s));
            maybeShot(u"detail_album_unscrolled"_s);

            for (int tick = 0; tick < 6; ++tick) {
                QWheelEvent down(QPointF(40, 40), view.m_detailTable->viewport()->mapToGlobal(QPoint(40, 40)),
                                 QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(view.m_detailTable->viewport(), &down);
            }
            QTRY_COMPARE_WITH_TIMEOUT(view.m_detailHeroClip->height(), 0, 1000);
            maybeShot(u"detail_album_scrolled"_s);
        }

        // 9. Dynamic Mix detail: never auto-paginates; manual Get more tracks button stays visible.
        {
            Item mixRoot = makePlaylistItem(2, u"My Supermix"_s);
            QVector<Item> mixTracks;
            for (int i = 0; i < 25; ++i) mixTracks.append(makeTrackItem(i + 1, u"Mix Song"_s));
            Presentation pres;
            pres.mode = Presentation::Mode::Layout;
            view.m_stack->setCurrentWidget(view.m_detail);
            view.displayDetail(3, mixRoot, pres, mixTracks, QUuid::createUuid(), std::nullopt, true, false);
            view.controls();
            QTest::qWait(30);

            QVERIFY(!view.shouldAutoPaginateDetail());
            QVERIFY(view.m_detailFooterWidget && view.m_detailFooterWidget->isVisible());
            QVERIFY(view.m_detailLoadMoreBtn && view.m_detailLoadMoreBtn->isVisible());
            QCOMPARE(view.m_detailLoadMoreBtn->text(), u"Get more tracks"_s);
            maybeShot(u"detail_dynamic_mix"_s);
        }

        // 9b. Unknown-total playlist and short non-scrollable finite playlist: keep manual Load more tracks visible without runaway auto-fill.
        {
            Item unknownTotalRoot = makePlaylistItem(3, u"Saved Mix"_s);
            QVector<Item> savedTracks;
            for (int i = 0; i < 25; ++i) savedTracks.append(makeTrackItem(i + 1, u"Saved Song"_s));
            Presentation pres;
            pres.mode = Presentation::Mode::Layout;
            view.m_stack->setCurrentWidget(view.m_detail);
            view.displayDetail(4, unknownTotalRoot, pres, savedTracks, QUuid::createUuid(), std::nullopt, false, false);
            view.controls();
            QTest::qWait(30);

            QVERIFY(!view.shouldAutoPaginateDetail());
            QVERIFY(view.m_detailFooterWidget && view.m_detailFooterWidget->isVisible());
            QVERIFY(view.m_detailLoadMoreBtn && view.m_detailLoadMoreBtn->isVisible());
            QCOMPARE(view.m_detailLoadMoreBtn->text(), u"Load more tracks"_s);

            QVector<Item> shortFiniteTracks;
            for (int i = 0; i < 5; ++i) shortFiniteTracks.append(makeTrackItem(i + 1, u"Short Page"_s));
            view.displayDetail(5, unknownTotalRoot, pres, shortFiniteTracks, QUuid::createUuid(), 120, false, false);
            view.controls();
            QTest::qWait(30);

            QVERIFY(view.shouldAutoPaginateDetail());
            QCOMPARE(view.m_detailTable->verticalScrollBar()->maximum(), 0);
            QVERIFY(view.m_detailLoadMoreBtn && view.m_detailLoadMoreBtn->isVisible());
            QCOMPARE(view.m_detailLoadMoreBtn->text(), u"Load more tracks"_s);
        }

        // 10. Full multi-shelf Artist page: subscriber subtitle, bio, Songs table + Albums/Singles carousels + Go-to menu.
        {
            Item artistRoot;
            artistRoot.source.ref = {u"ytm"_s, u"artist"_s, u"UC_ARTIST_PAGE"_s};
            artistRoot.kind = SubjectKind::Artist;
            artistRoot.fields.name = u"Midnight Pulse"_s;

            QVector<Item> shelfItems;
            for (int i = 0; i < 5; ++i) shelfItems.append(makeTrackItem(i + 1, u"Top Hit"_s));
            for (int i = 0; i < 6; ++i) {
                Item alb = makePlaylistItem(i + 1, u"Studio Album"_s);
                alb.kind = SubjectKind::Release;
                alb.fields.released = u"2025"_s;
                shelfItems.append(alb);
            }
            for (int i = 0; i < 4; ++i) {
                Item single = makePlaylistItem(i + 1, u"Single Release"_s);
                single.kind = SubjectKind::Release;
                single.fields.released = u"2026"_s;
                shelfItems.append(single);
            }

            Presentation pres;
            pres.mode = Presentation::Mode::Layout;
            Component hdr;
            hdr.kind = Component::Kind::Header;
            hdr.text = u"Midnight Pulse"_s;
            hdr.subtitle = u"1.8M subscribers"_s;
            pres.components.append(hdr);

            Component actGrp;
            actGrp.kind = Component::Kind::Group;
            auto makeAct = [](const QString &label, const QString &target, int idx) {
                Component c;
                c.kind = Component::Kind::Action;
                c.text = label;
                c.action = Component::Action::Invoke;
                c.target = target;
                c.actionIndex = idx;
                c.actionRow = 0;
                return c;
            };
            actGrp.children.append(makeAct(u"Play now"_s, u"play-collection"_s, 0));
            actGrp.children.append(makeAct(u"Play next"_s, u"play-collection-next"_s, 1));
            actGrp.children.append(makeAct(u"Add to queue"_s, u"enqueue-collection"_s, 2));
            actGrp.children.append(makeAct(u"Start artist radio"_s, u"start-radio"_s, 3));
            pres.components.append(actGrp);

            Component bio;
            bio.kind = Component::Kind::Text;
            bio.text = u"Electronic duo blending analog synthesizers with modern club percussion."_s;
            pres.components.append(bio);

            auto appendShelf = [&](const QString &heading, Component::Kind kind, QVector<int> rows) {
                Component h;
                h.kind = Component::Kind::Heading;
                h.text = heading;
                pres.components.append(h);
                Component body;
                body.kind = kind;
                body.rows = std::move(rows);
                pres.components.append(body);
            };
            appendShelf(u"Songs"_s, Component::Kind::List, makeRows(0, 5));
            appendShelf(u"Albums"_s, Component::Kind::Grid, makeRows(5, 6));
            appendShelf(u"Singles & EPs"_s, Component::Kind::Grid, makeRows(11, 4));

            view.m_stack->setCurrentWidget(view.m_detail);
            view.displayDetail(6, artistRoot, pres, shelfItems, {}, std::nullopt, false, false);
            view.controls();
            QTest::qWait(30);

            QVERIFY(view.m_detailHeroMeta != nullptr);
            QVERIFY(view.m_detailHeroMeta->text().contains(u"1.8M subscribers"_s));
            QVERIFY(!view.m_detailHeroMeta->text().contains(u"tracks"_s));
            QCOMPARE(view.m_detailTrackTables.size(), 1);
            QCOMPARE(view.m_detailListWidgets.size(), 2);
            QCOMPARE(view.m_detailListWidgets.at(0)->count(), 6);
            QCOMPARE(view.m_detailListWidgets.at(1)->count(), 4);
            QVERIFY(!view.m_detailListWidgets.at(0)->isWrapping());
            QVERIFY(view.m_detailListWidgets.at(0)->findChild<OverlayScrollBar *>() != nullptr);
            QCOMPARE(view.m_detailListWidgets.at(0)->horizontalScrollBarPolicy(), Qt::ScrollBarAlwaysOff);
            maybeShot(u"detail_artist_shelves"_s);

            // Verify Go-to navigation menu helper (single artist vs 2+ artists submenu + album).
            Item trackWithNav = makeTrackItem(1, u"Collab Song"_s);
            trackWithNav.release = ReleaseSummary{u"Collab Album"_s, Reference{u"ytm"_s, u"album"_s, u"MPRE_COLLAB"_s}};
            Credit c1; c1.name = u"Artist One"_s; c1.artist.emplace().ref = {u"ytm"_s, u"artist"_s, u"UC_1"_s};
            Credit c2; c2.name = u"Artist Two"_s; c2.artist.emplace().ref = {u"ytm"_s, u"artist"_s, u"UC_2"_s};
            trackWithNav.fields.credits = QVector<Credit>{c1, c2};
            QMenu navMenu;
            view.appendGoToNavigationActions(&navMenu, trackWithNav, false);
            bool foundAlbum = false;
            QMenu *artistSub = nullptr;
            for (auto *a : navMenu.actions()) {
                if (a->text() == u"Go to album"_s) foundAlbum = true;
                if (a->text() == u"Go to artist"_s && a->menu()) artistSub = a->menu();
            }
            QVERIFY(foundAlbum);
            QVERIFY(artistSub != nullptr);
            QCOMPARE(artistSub->actions().size(), 2);
        }

        // 11. Search results: compact 1-row/3-row shelves alongside a grid stay clean without empty bloat.
        {
            view.m_stack->setCurrentWidget(view.m_page);
            view.m_pageQuery = ExtensionCatalogue::Search{u"synth"_s, {}};
            Page page;
            page.items.append(makeTrackItem(1, u"Top Hit"_s));
            for (int i = 0; i < 3; ++i) page.items.append(makeTrackItem(i + 1, u"Song"_s));
            for (int i = 0; i < 8; ++i) page.items.append(makePlaylistItem(i + 1, u"Album"_s));
            const auto pres = makeShelfComponents({}, {
                {u"Top result"_s, Component::Kind::List, makeRows(0, 1)},
                {u"Songs"_s, Component::Kind::List, makeRows(1, 3)},
                {u"Albums"_s, Component::Kind::Grid, makeRows(4, 8)},
            });
            view.displayPage(page, pres, false);
            view.controls();
            QTest::qWait(30);

            QCOMPARE(view.m_pageTrackTables.size(), 2);
            QVERIFY2(view.m_pageTrackTables.at(0)->height() < 110,
                     qPrintable(u"Search 1-row Top result height=%1"_s.arg(view.m_pageTrackTables.at(0)->height())));
            QVERIFY2(view.m_pageTrackTables.at(1)->height() < 180,
                     qPrintable(u"Search 3-row Songs height=%1"_s.arg(view.m_pageTrackTables.at(1)->height())));
            maybeShot(u"tab_search_mixed"_s);
        }
    }

    void tabSwitchPreservesActiveExtensionPage()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber));

        auto window = runtime.makeWindow();
        window->resize(1024, 720);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));

        auto *navExtBtn = window->findChild<QToolButton *>(u"navExtensions"_s);
        auto *navQueueBtn = window->findChild<QToolButton *>(u"navQueue"_s);
        auto *navLibraryBtn = window->findChild<QToolButton *>(u"navLibrary"_s);
        QVERIFY(navExtBtn != nullptr);
        QVERIFY(navQueueBtn != nullptr);
        QVERIFY(navLibraryBtn != nullptr);

        // First click opens the default destination.
        navExtBtn->click();
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>() != nullptr);
        auto *view = window->findChild<ExtensionCatalogueView *>();
        QTRY_VERIFY(results(view) && results(view)->count() > 0);
        const int initialBrowseCount = fixture.traffic(amber).count(u"page:orchard"_s);
        QVERIFY(initialBrowseCount >= 1);

        // Open an item detail page inside the extension.
        const auto firstItem = view->m_items.first();
        view->requestDetail(firstItem);
        QTRY_VERIFY(view->m_stack->currentWidget() == view->m_detail && view->m_detailRoot.has_value());
        const QString detailTrafficTag = u"detail:"_s + firstItem.source.ref.key;
        const int detailCountBeforeSwitch = fixture.traffic(amber).count(detailTrafficTag);
        QCOMPARE(detailCountBeforeSwitch, 1);

        // Switch away to Queue and back via the extension tab button: detail page stays active without refetching.
        navQueueBtn->click();
        QTRY_VERIFY(!view->isVisible());
        navExtBtn->click();
        QTRY_VERIFY(view->isVisible());
        QCOMPARE(view->m_stack->currentWidget(), view->m_detail);
        QVERIFY(view->m_detailRoot.has_value());
        QCOMPARE(view->m_detailRoot->source.ref.key, firstItem.source.ref.key);
        QCOMPARE(fixture.traffic(amber).count(detailTrafficTag), detailCountBeforeSwitch);
        QCOMPARE(fixture.traffic(amber).count(u"page:orchard"_s), initialBrowseCount);

        // Switching to Library and back also preserves the active detail page.
        navLibraryBtn->click();
        QTRY_VERIFY(!view->isVisible());
        navExtBtn->click();
        QTRY_VERIFY(view->isVisible());
        QCOMPARE(view->m_stack->currentWidget(), view->m_detail);
        QCOMPARE(fixture.traffic(amber).count(detailTrafficTag), detailCountBeforeSwitch);

        // Clicking Back returns to browse, then searching and switching tabs preserves the search results and scroll.
        press(button(view, u"Back"_s), Qt::Key_Space);
        QTRY_VERIFY(view->m_stack->currentWidget() == view->m_page);
        search(view, u"limit"_s);
        QTRY_VERIFY(fixture.traffic(amber).count(u"page:limit"_s) == 1 && results(view) && results(view)->count() > 0);
        const int searchScrollTarget = 120;
        if (view->m_pageScroll && view->m_pageScroll->verticalScrollBar()->maximum() >= searchScrollTarget) {
            view->m_pageScroll->verticalScrollBar()->setValue(searchScrollTarget);
        }
        const int savedScroll = view->m_pageScroll ? view->m_pageScroll->verticalScrollBar()->value() : 0;

        navQueueBtn->click();
        QTRY_VERIFY(!view->isVisible());
        navExtBtn->click();
        QTRY_VERIFY(view->isVisible());
        QCOMPARE(view->m_stack->currentWidget(), view->m_page);
        QVERIFY(std::holds_alternative<ExtensionCatalogue::Search>(view->m_pageQuery));
        QCOMPARE(std::get<ExtensionCatalogue::Search>(view->m_pageQuery).query, u"limit"_s);
        QCOMPARE(fixture.traffic(amber).count(u"page:limit"_s), 1);
        if (view->m_pageScroll) {
            QCOMPARE(view->m_pageScroll->verticalScrollBar()->value(), savedScroll);
        }

        // Choosing an explicit destination from the menu still navigates directly to that destination.
        choose(*window, u"Amber Studio: Standard catalogue"_s);
        QTRY_VERIFY(fixture.traffic(amber).count(u"page:fallback"_s) == 1);
        QVERIFY(std::holds_alternative<ExtensionCatalogue::Browse>(view->m_pageQuery));
        QCOMPARE(std::get<ExtensionCatalogue::Browse>(view->m_pageQuery).destination, u"fallback"_s);
    }

    // Manual qualification uses the production idle timeout.
    void idleReopen()
    {
        Fixture fixture;
        QVERIFY(fixture.install(false));
        NavigationFixture runtime({}, threaded);
        QVERIFY(runtime.start());
        QVERIFY(fixture.storageReady(runtime));
        QVERIFY(fixture.connectHelper(runtime, amber));
        const auto original = fixture.status(runtime, amber).connections.first().ref;
        auto window = runtime.makeWindow();
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QEventLoop idle;
        connect(runtime.client(), &CoreClient::extensionsChanged, &idle, [&] {
            runtime.client()->queryValue(&idle, [](AppCore &core) {
                return core.extensionHost()->extensions().first().state == ExtensionStatus::State::Stopped;
            }, [&idle](Async::Result<bool> stopped) {
                if (stopped.ok() && *stopped.value) idle.quit();
            });
        });
        QTimer::singleShot(615000, &idle, &QEventLoop::quit);
        idle.exec();
        QCOMPARE(fixture.status(runtime, amber).state, ExtensionStatus::State::Stopped);
        QCOMPARE(fixture.traffic(amber).count(u"launched"_s), 1);
        QTRY_VERIFY(entry(*window, u"Amber Studio: Orchard catalogue"_s));
        choose(*window, u"Amber Studio: Orchard catalogue"_s);
        QTRY_VERIFY(window->findChild<ExtensionCatalogueView *>());
        auto *view = window->findChild<ExtensionCatalogueView *>();
        QTRY_VERIFY(results(view) && results(view)->count() == 3);
        QCOMPARE(fixture.traffic(amber).count(u"page:orchard"_s), 1);
        QCOMPARE(fixture.status(runtime, amber).connections.first().ref.id, original.id);
        QCOMPARE(fixture.status(runtime, amber).connections.first().ref.generation, original.generation + 1);
    }
};

QTEST_MAIN(ExtensionDestinationTest)
#include "test_extension_destination.moc"
