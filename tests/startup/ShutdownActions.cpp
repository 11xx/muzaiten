#include <QAction>
#include <QApplication>
#include <QFile>
#include <QMenu>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QWidget>

namespace {
void dispatch(QTimer *timer, const QString &path)
{
    QFile file(path);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) return;
    const QByteArray action = file.readAll().trimmed();
    if (action == "scan") {
        for (auto *widget : QApplication::topLevelWidgets()) {
            if (!widget->inherits("MainWindow")) continue;
            for (auto *item : widget->findChildren<QAction *>()) {
                if (item->text() != QStringLiteral("Scan enabled source directories")) continue;
                file.remove();
                QFile receipt(path + QStringLiteral(".triggered"));
                if (receipt.open(QIODevice::WriteOnly)) receipt.write(item->isEnabled() ? "enabled\n" : "disabled\n");
                item->trigger();
                return;
            }
        }
    } else if (action == "tray") {
        for (auto *tray : qApp->findChildren<QSystemTrayIcon *>()) {
            if (!tray->contextMenu()) continue;
            for (auto *item : tray->contextMenu()->actions()) {
                if (item->text() != QStringLiteral("Quit")) continue;
                timer->stop();
                file.remove();
                QFile receipt(path + QStringLiteral(".triggered"));
                if (receipt.open(QIODevice::WriteOnly)) receipt.write("tray\n");
                item->trigger();
                return;
            }
        }
    } else if (action == "window") {
        for (auto *widget : QApplication::topLevelWidgets()) {
            if (!widget->inherits("MainWindow")) continue;
            timer->stop();
            file.remove();
            QFile receipt(path + QStringLiteral(".triggered"));
            if (receipt.open(QIODevice::WriteOnly)) receipt.write("window\n");
            widget->close();
            return;
        }
    }
}
}

extern "C" Q_DECL_EXPORT void qt_testability_init()
{
    const QString path = qEnvironmentVariable("MUZAITEN_TEST_ACTION_FILE");
    if (path.isEmpty()) return;
    auto *timer = new QTimer(qApp);
    timer->setInterval(5);
    QObject::connect(timer, &QTimer::timeout, timer, [timer, path] { dispatch(timer, path); });
    timer->start();
}
