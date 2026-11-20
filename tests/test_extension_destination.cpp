#include "NavigationFixture.h"

#include "db/Database.h"
#include "extensions/ExtensionHost.h"
#include "ui/ExtensionCatalogueView.h"
#include "ui/ExtensionsDialog.h"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPushButton>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>

using namespace Qt::StringLiterals;
namespace {
const auto amber = u"fixture.amber"_s;
const auto blue = u"fixture.blue"_s;
const auto localPath = u"/synthetic/library/station.flac"_s;
constexpr auto threaded = RuntimeHost::Mode::Threaded;

bool write(const QString &path, QByteArrayView bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes.data(), bytes.size()) == bytes.size();
}

struct Fixture {
    QTemporaryDir root;
    bool install(bool two = true)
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
                {u"optional_capabilities"_s, QJsonArray{u"catalogue"_s}},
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

    bool connectHelper(NavigationFixture &runtime, const QString &id)
    {
        return query(runtime, [id](ExtensionHost &host) {
            return host.setEnabled(id, true, false, {u"catalogue"_s})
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

bool containsText(QWidget *view, const QString &text)
{
    for (const auto *label : view->findChildren<QLabel *>())
        if (label->isVisibleTo(view) && label->text() == text && label->textFormat() == Qt::PlainText) return true;
    return false;
}
}

class ExtensionDestinationTest final : public QObject {
    Q_OBJECT
    QByteArray savedRoot;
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
        QTRY_VERIFY(table->currentItem());
        QTRY_VERIFY(table->item(table->currentRow(), 5)->text().contains(u"Viewed account:"_s));
        QVERIFY(table->item(table->currentRow(), 5)->text().contains(u"3 pending, 1 with unknown outcome"_s));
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
        QTRY_VERIFY(button(accounts, u"Connect"_s) && button(accounts, u"Connect"_s)->isEnabled());
        press(button(accounts, u"Connect"_s), Qt::Key_Space);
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
        QTRY_VERIFY(table->currentItem());
        QVERIFY(table->item(table->currentRow(), 5)->text().contains(u"(retired): 0 active, 3 pending, 1 with unknown outcome"_s));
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
