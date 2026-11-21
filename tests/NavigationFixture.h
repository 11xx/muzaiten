#pragma once

#include "RuntimeFixture.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "ui/MainWindow.h"

#define private public
#include "ui/DesktopShell.h"
#undef private

#include <QCoreApplication>
#include <QEvent>

// DesktopShell owns the real frontend adapters and window lifecycle. The core
// accessor is limited to setup/inspection on Inline's owning test thread.
class NavigationFixture final {
public:
    explicit NavigationFixture(RuntimeHost::BackendFactory factory = {}, RuntimeHost::Mode mode = RuntimeHost::Mode::Inline)
        : m_shell(mode, std::move(factory))
    {
        m_shell.m_showWhenReady = false;
        QObject::connect(&m_shell, &DesktopShell::ready, &m_shell, [this] { m_ready = true; });
        QObject::connect(&m_shell, &DesktopShell::startupFailed, &m_shell,
            [this](const StartupStorage::Report &report) { m_error = report.summary(); });
        QObject::connect(&m_shell, &DesktopShell::stopped, &m_shell, [this](bool clean) {
            m_stopped = true; m_clean = clean;
        });
    }
    ~NavigationFixture()
    {
        if (!shutdown()) QTest::qFail("The isolated desktop runtime did not shut down cleanly", __FILE__, __LINE__);
    }
    bool start(int timeoutMs = 10000) { return start({}, timeoutMs); }
    bool start(std::function<void(AppCore &)> setup, int timeoutMs = 10000,
        const muzaiten::domain::GenerationId *catalogue = nullptr)
    {
        if (m_started) return m_ready;
        m_started = true;
        const auto profile = StoreGeneration::select();
        if (catalogue) m_shell.start(profile, *catalogue);
        else m_shell.start(profile);
        if (setup) client()->post(std::move(setup));
        return QTest::qWaitFor([this] { return m_ready || !m_error.isEmpty(); }, timeoutMs) && m_ready && drain(timeoutMs);
    }
    QString startupError() const { return m_error; }
    AppCore &core() const
    {
        AppCore *value = m_shell.m_runtime->inlineRuntime();
        Q_ASSERT(value != nullptr);
        return *value;
    }
    CoreClient *client() const { return m_shell.client(); }
    LibraryReader *reader() const { return m_shell.m_reader; }
    LibraryWriter *writer() const { return m_shell.m_writer; }
    DesktopShell &shell() { return m_shell; }
    MainWindow *window() const { return m_shell.window(); }
    std::unique_ptr<MainWindow> makeWindow()
    {
        client()->post([](AppCore &value) { value.setFrontendAvailable(true); });
        if (!drain()) QTest::qFail("Runtime setup did not settle", __FILE__, __LINE__);
        const auto &environment = client()->environment();
        auto window = std::make_unique<MainWindow>(client(), m_shell.m_reader, m_shell.m_writer,
            environment.stateSettings.get(), environment.librarySettings.get(), m_shell.m_artwork);
        QObject::connect(window.get(), &QObject::destroyed, client(), [client = client()] {
            client->post([](AppCore &value) { value.setFrontendAvailable(false); });
        });
        return window;
    }
    void showWindow()
    {
        if (!drain()) QTest::qFail("Runtime setup did not settle", __FILE__, __LINE__);
        m_shell.showWindow();
        if (!drain()) QTest::qFail("Frontend commands did not settle", __FILE__, __LINE__);
    }
    void releaseWindow()
    {
        m_shell.releaseWindow();
        if (!drain()) QTest::qFail("Window release did not settle", __FILE__, __LINE__);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    bool drain(int timeoutMs = 10000)
    {
        auto done = std::make_shared<bool>(false);
        client()->barrier(client(), [done] { *done = true; });
        return QTest::qWaitFor([done] { return *done; }, timeoutMs);
    }
    bool flushWrites(int timeoutMs = 10000)
    {
        auto done = std::make_shared<bool>(false);
        auto ok = std::make_shared<bool>(false);
        m_shell.m_writer->flush(client(), [done, ok](bool success) { *ok = success; *done = true; });
        return QTest::qWaitFor([done] { return *done; }, timeoutMs) && *ok && drain(timeoutMs);
    }
    // Flush the legacy History writer when available.
    bool flushHistory(int timeoutMs = 10000)
    {
        auto done = std::make_shared<bool>(false);
        auto ok = std::make_shared<bool>(false);
        client()->post([done, ok](AppCore &value) {
            auto *writer = value.historyWriter();
            if (!writer) {
                *done = true;
                return;
            }
            writer->flush(&value, [done, ok](bool success) { *ok = success; *done = true; });
        });
        return QTest::qWaitFor([done] { return *done; }, timeoutMs) && *ok && drain(timeoutMs);
    }
    bool shutdown(int timeoutMs = 10000)
    {
        if (!m_started) return true;
        if (!m_stopped) m_shell.quit();
        return QTest::qWaitFor([this] { return m_stopped; }, timeoutMs) && m_clean;
    }
private:
    DesktopShell m_shell;
    QString m_error;
    bool m_started = false;
    bool m_ready = false;
    bool m_stopped = false;
    bool m_clean = false;
};
