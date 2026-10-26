#include "app/DemoScreens.h"

#include "ui/DesktopShell.h"
#include "ui/MainWindow.h"

#include <QApplication>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QEventLoop>
#include <QFileInfo>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPalette>
#include <QPixmap>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QPointer>
#include <memory>
#include <algorithm>

namespace {

void waitForEvents(int ms);

QPalette lightPalette()
{
    QPalette palette;
    palette.setColor(QPalette::Window, QColor(246, 246, 246));
    palette.setColor(QPalette::WindowText, QColor(24, 24, 24));
    palette.setColor(QPalette::Base, QColor(255, 255, 255));
    palette.setColor(QPalette::AlternateBase, QColor(242, 242, 242));
    palette.setColor(QPalette::Text, QColor(24, 24, 24));
    palette.setColor(QPalette::Button, QColor(240, 240, 240));
    palette.setColor(QPalette::ButtonText, QColor(24, 24, 24));
    palette.setColor(QPalette::BrightText, Qt::white);
    palette.setColor(QPalette::Highlight, QColor(35, 111, 190));
    palette.setColor(QPalette::HighlightedText, Qt::white);
    palette.setColor(QPalette::ToolTipBase, QColor(255, 255, 220));
    palette.setColor(QPalette::ToolTipText, QColor(24, 24, 24));
    return palette;
}

QPalette darkPalette()
{
    QPalette palette;
    palette.setColor(QPalette::Window, QColor(35, 35, 38));
    palette.setColor(QPalette::WindowText, QColor(232, 232, 232));
    palette.setColor(QPalette::Base, QColor(27, 27, 30));
    palette.setColor(QPalette::AlternateBase, QColor(42, 42, 46));
    palette.setColor(QPalette::Text, QColor(232, 232, 232));
    palette.setColor(QPalette::Button, QColor(45, 45, 49));
    palette.setColor(QPalette::ButtonText, QColor(232, 232, 232));
    palette.setColor(QPalette::BrightText, Qt::white);
    palette.setColor(QPalette::Highlight, QColor(73, 145, 217));
    palette.setColor(QPalette::HighlightedText, Qt::white);
    palette.setColor(QPalette::ToolTipBase, QColor(45, 45, 49));
    palette.setColor(QPalette::ToolTipText, QColor(232, 232, 232));
    palette.setColor(QPalette::PlaceholderText, QColor(170, 170, 170));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor(128, 128, 128));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(128, 128, 128));
    palette.setColor(QPalette::Disabled, QPalette::WindowText, QColor(128, 128, 128));
    return palette;
}

QString themeDirectoryName(const QString &theme)
{
    QString name = theme.trimmed();
    name.replace(QRegularExpression(QStringLiteral("[/\\\\:]")), QStringLiteral("_"));
    return name.isEmpty() ? QStringLiteral("default") : name;
}

QString currentPlasmaColorScheme()
{
    const QString tool = QStandardPaths::findExecutable(QStringLiteral("plasma-apply-colorscheme"));
    if (tool.isEmpty()) {
        return {};
    }
    QProcess process;
    process.start(tool, {QStringLiteral("--list-schemes")});
    if (!process.waitForFinished(3000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return {};
    }
    const QString output = QString::fromUtf8(process.readAllStandardOutput());
    const QRegularExpression currentRe(QStringLiteral("^\\s*\\*\\s+(.+?)\\s+\\(current color scheme\\)\\s*$"),
                                       QRegularExpression::MultilineOption);
    const QRegularExpressionMatch match = currentRe.match(output);
    return match.hasMatch() ? match.captured(1).trimmed() : QString();
}

bool applyPlasmaColorScheme(const QString &scheme, QString *error)
{
    const QString tool = QStandardPaths::findExecutable(QStringLiteral("plasma-apply-colorscheme"));
    if (tool.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("plasma-apply-colorscheme not found; cannot apply demo theme %1").arg(scheme);
        }
        return false;
    }
    QProcess process;
    process.start(tool, {QStringLiteral("--platform"), QStringLiteral("offscreen"), scheme});
    if (!process.waitForFinished(5000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        if (error != nullptr) {
            const QString details = QString::fromUtf8(process.readAllStandardError()).trimmed();
            *error = QStringLiteral("failed to apply demo theme %1 with plasma-apply-colorscheme (exit %2)%3")
                         .arg(scheme)
                         .arg(process.exitCode())
                         .arg(details.isEmpty() ? QString() : QStringLiteral(": %1").arg(details));
        }
        return false;
    }
    waitForEvents(350);
    return true;
}

bool applyColorScheme(const QString &scheme, QString *error)
{
    const QString normalized = scheme.trimmed().toLower();
    if (normalized == QStringLiteral("dark")) {
        qApp->setPalette(darkPalette());
    } else if (normalized == QStringLiteral("light")) {
        qApp->setPalette(lightPalette());
    } else {
        return applyPlasmaColorScheme(scheme, error);
    }
    waitForEvents(150);
    return true;
}

void waitForEvents(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

bool saveWindow(MainWindow &window, const QString &path, QString *error)
{
    waitForEvents(250);
    const QPixmap pixmap = window.grab();
    if (pixmap.isNull()) {
        if (error != nullptr) {
            *error = QStringLiteral("grab for %1 returned a null pixmap").arg(QFileInfo(path).fileName());
        }
        return false;
    }
    if (!pixmap.save(path, "PNG")) {
        if (error != nullptr) {
            *error = QStringLiteral("failed to save %1").arg(path);
        }
        return false;
    }
    return true;
}

bool saveWindow(MainWindow &window, const QDir &dir, const QString &fileName, QString *error)
{
    return saveWindow(window, dir.filePath(fileName), error);
}

void activateDigitShortcut(MainWindow &window, int key)
{
    if (auto *edit = qobject_cast<QLineEdit *>(QApplication::focusWidget())) {
        edit->clearFocus();
    }
    window.setFocus(Qt::OtherFocusReason);

    const QString text = QString::number(key - Qt::Key_0);
    QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier, text);
    QCoreApplication::sendEvent(&window, &press);
    QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
    QCoreApplication::sendEvent(&window, &release);
    waitForEvents(500);
}

void setFocusedSearchText(const QString &query)
{
    if (query.isEmpty()) {
        return;
    }
    if (auto *edit = qobject_cast<QLineEdit *>(QApplication::focusWidget())) {
        edit->setText(query);
        edit->setCursorPosition(static_cast<int>(query.size()));
        waitForEvents(1200);
    }
}

bool writeSearchVideo(MainWindow &window,
                      const QDir &dir,
                      const QString &query,
                      int keyDelayMs,
                      const QString &finalStillPath,
                      QString *error)
{
    if (query.isEmpty()) {
        return true;
    }

    QDir frameDir(dir.filePath(QStringLiteral("search-video-frames")));
    if (frameDir.exists() && !frameDir.removeRecursively()) {
        if (error != nullptr) {
            *error = QStringLiteral("failed to clear %1").arg(frameDir.absolutePath());
        }
        return false;
    }
    if (!QDir().mkpath(frameDir.absolutePath())) {
        if (error != nullptr) {
            *error = QStringLiteral("failed to create %1").arg(frameDir.absolutePath());
        }
        return false;
    }

    auto *edit = qobject_cast<QLineEdit *>(QApplication::focusWidget());
    if (edit == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("search box is not focused");
        }
        return false;
    }

    const int delayMs = std::clamp(keyDelayMs, 40, 1000);
    int frame = 0;
    // Grab straight to disk without the settle wait saveWindow() does: the search
    // box updates synchronously, and each frame's pacing comes from the explicit
    // waitForEvents(delayMs) below. Skipping the extra ~250 ms per frame is what
    // keeps the encoded playback in step with real wall-clock time (so any visible
    // clock ticks at real speed instead of racing ahead).
    const auto saveFrame = [&]() {
        const QString path = frameDir.filePath(QStringLiteral("search_%1.png").arg(frame++, 5, 10, QLatin1Char('0')));
        const QPixmap pixmap = window.grab();
        if (pixmap.isNull()) {
            if (error != nullptr) {
                *error = QStringLiteral("grab for search frame %1 returned a null pixmap").arg(frame - 1);
            }
            return false;
        }
        if (!pixmap.save(path, "PNG")) {
            if (error != nullptr) {
                *error = QStringLiteral("failed to save search frame %1").arg(path);
            }
            return false;
        }
        return true;
    };

    // Measure the real capture span so the animation plays back over exactly the
    // wall-clock time it took to record, rather than assuming each frame is exactly
    // delayMs apart (grab + disk I/O add a little to every frame).
    QElapsedTimer captureTimer;
    captureTimer.start();

    edit->clear();
    waitForEvents(delayMs);
    if (!saveFrame()) return false;

    QString typed;
    for (const QChar ch : query) {
        typed.append(ch);
        edit->setText(typed);
        edit->setCursorPosition(static_cast<int>(typed.size()));
        waitForEvents(delayMs);
        if (!saveFrame()) return false;
    }

    const int holdFrames = std::max(6, 1200 / delayMs);
    for (int i = 0; i < holdFrames; ++i) {
        waitForEvents(delayMs);
        if (!saveFrame()) return false;
    }

    const qint64 elapsedMs = std::max<qint64>(1, captureTimer.elapsed());

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("ffmpeg not found; search frames are in %1").arg(frameDir.absolutePath());
        }
        return false;
    }

    // Encode an animated PNG straight from the frames: one self-contained, loss-
    // less, infinitely-looping file that animates inline in browsers/READMEs.
    // Theme-aware README markup selects the matching animation.
    // The input framerate is the real average capture rate (frames / real span),
    // so playback duration matches the recording.
    const double fps = 1000.0 * static_cast<double>(frame) / static_cast<double>(elapsedMs);
    const QString output = finalStillPath.isEmpty()
        ? dir.filePath(QStringLiteral("02-search.png"))
        : finalStillPath;
    const QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-framerate"), QString::number(fps, 'f', 4),
        QStringLiteral("-i"), frameDir.filePath(QStringLiteral("search_%05d.png")),
        QStringLiteral("-vf"), QStringLiteral("scale=900:-1:flags=lanczos,format=rgba"),
        QStringLiteral("-plays"), QStringLiteral("0"),
        QStringLiteral("-f"), QStringLiteral("apng"),
        output,
    };
    const int status = QProcess::execute(ffmpeg, args);
    if (status != 0) {
        if (error != nullptr) {
            *error = QStringLiteral("ffmpeg failed with exit code %1; search frames are in %2")
                         .arg(status)
                         .arg(frameDir.absolutePath());
        }
        return false;
    }

    frameDir.removeRecursively();
    return true;
}

QStringList normalizedSchemes(const QStringList &schemes)
{
    QStringList result;
    for (const QString &scheme : schemes) {
        const QString trimmed = scheme.trimmed();
        if (trimmed.isEmpty()) {
            continue;
        }
        const QString normalized = trimmed.toLower();
        if (normalized == QStringLiteral("both")) {
            result << QStringLiteral("light") << QStringLiteral("dark");
        } else {
            result << trimmed;
        }
    }
    result.removeDuplicates();
    return result;
}

void captureOne(DesktopShell &core, DemoScreens::Options options, QDir dir, DemoScreens::Completion done)
{
    QPointer<MainWindow> window = core.window();
    if (!window) { done(false, QStringLiteral("demo capture requested before the main window exists")); return; }
    if (!dir.exists() && !QDir().mkpath(dir.absolutePath())) { done(false, QStringLiteral("failed to create %1").arg(dir.absolutePath())); return; }
    window->resize(options.windowSize);
    window->show();
    window->showDemoNowPlaying(options.nowPlayingQuery, options.nowPlaying, options.nowPlayingPositionRatio,
        [window, options, dir, done = std::move(done)](bool ok, QString error) mutable {
        if (!ok || !window) { done(false, error); return; }
    if (!window->showDemoAlbum(options.artistName, options.albumTitle, &error)) { done(false, error); return; }
    window->showDemoLibraryTrack(options.libraryTrack);
    waitForEvents(1800);
    if (!saveWindow(*window, dir, QStringLiteral("01-library.png"), &error)) { done(false, error); return; }

    activateDigitShortcut(*window, Qt::Key_4);
    if (options.searchVideo && !options.searchQuery.trimmed().isEmpty()) {
        if (!writeSearchVideo(*window,
                              dir,
                              options.searchQuery,
                              options.searchKeyDelayMs,
                              dir.filePath(QStringLiteral("02-search.png")),
                              &error)) {
            done(false, error); return;
        }
    } else {
        setFocusedSearchText(options.searchQuery);
        if (!saveWindow(*window, dir, QStringLiteral("02-search.png"), &error)) { done(false, error); return; }
    }

    window->showDemoQueue(options.queueTrack);
    if (!saveWindow(*window, dir, QStringLiteral("03-queue.png"), &error)) { done(false, error); return; }

    window->showDemoPlaylist(options.playlistName, options.playlistTrack);
    if (!saveWindow(*window, dir, QStringLiteral("04-playlists.png"), &error)) { done(false, error); return; }

    window->showDemoFileExplorer(true, options.fileExplorerLibraryPath, options.fileExplorerLibraryTrack);
    if (!saveWindow(*window, dir, QStringLiteral("05-file-explorer-library.png"), &error)) { done(false, error); return; }
    window->showDemoFileExplorer(false, options.fileExplorerSystemPath, options.fileExplorerSystemTrack);
    if (!saveWindow(*window, dir, QStringLiteral("06-file-explorer-system.png"), &error)) { done(false, error); return; }

        done(true, {});
    });
}

} // namespace

namespace DemoScreens {

void capture(DesktopShell &core, const Options &options, Completion complete)
{
    const QDir dir(options.outputDir);
    if (!dir.exists() && !QDir().mkpath(dir.absolutePath())) { complete(false, QStringLiteral("failed to create %1").arg(dir.absolutePath())); return; }
    const auto schemes = normalizedSchemes(options.colorSchemes);
    if (schemes.isEmpty()) { captureOne(core, options, dir, std::move(complete)); return; }
    const bool usesPlasma = std::ranges::any_of(schemes, [](const QString &scheme) {
        return scheme.compare(QStringLiteral("light"), Qt::CaseInsensitive) != 0 && scheme.compare(QStringLiteral("dark"), Qt::CaseInsensitive) != 0;
    });
    struct Capture {
        QPointer<DesktopShell> shell;
        Options options;
        QDir dir;
        QStringList schemes;
        QString restore;
        int index = 0;
        Completion finished;
    };
    auto state = std::make_shared<Capture>(Capture{&core, options, dir, schemes,
        usesPlasma ? currentPlasmaColorScheme() : QString{}, 0, std::move(complete)});
    auto next = std::make_shared<std::function<void()>>();
    *next = [state, next] {
        const auto current = state;
        const auto continuation = next;
        QString schemeError;
        if (!current->shell || current->index >= current->schemes.size()) {
            if (!current->restore.isEmpty()) applyPlasmaColorScheme(current->restore, &schemeError);
            auto finished = std::move(current->finished);
            const bool alive = bool(current->shell);
            *continuation = {};
            finished(alive, std::move(schemeError));
            return;
        }
        const QString scheme = current->schemes[current->index++];
        if (!applyColorScheme(scheme, &schemeError)) {
            auto finished = std::move(current->finished);
            *continuation = {};
            finished(false, std::move(schemeError));
            return;
        }
        captureOne(*current->shell, current->options, QDir(current->dir.filePath(themeDirectoryName(scheme))),
            [current, continuation](bool ok, QString error) {
                if (ok) {
                    QTimer::singleShot(0, current->shell, [continuation] {
                        const auto step = *continuation;
                        if (step) step();
                    });
                    return;
                }
                if (!current->restore.isEmpty()) { QString ignored; applyPlasmaColorScheme(current->restore, &ignored); }
                auto finished = std::move(current->finished);
                *continuation = {};
                finished(false, std::move(error));
            });
    };
    const auto first = *next;
    first();
}

} // namespace DemoScreens
