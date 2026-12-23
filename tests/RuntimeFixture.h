#pragma once

#include "app/AppCore.h"
#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "native/Signal.h"
#include "runtime/CoreClient.h"
#include "runtime/RuntimeHost.h"
#include "scrobble/HistoryWriter.h"

#include <QElapsedTimer>
#include <QThread>
#include <QtTest>

#include <memory>

namespace RuntimeTest {
class InertPlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { m_source = QString::fromStdString(url); setState(State::Playing); }
    void loadPaused(const std::string &url) override { m_source = QString::fromStdString(url); setState(State::Paused); }
    void prepareNext(const std::string &) override {}
    void pause() override { setState(State::Paused); }
    void resume() override { setState(State::Playing); }
    void stop() override { m_source.clear(); setState(State::Stopped); }
    void seek(std::int64_t positionMs) override { m_position = positionMs; positionChanged(positionMs); }
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    std::int64_t position() const override { return m_position; }
    std::int64_t duration() const override { return 180000; }
private:
    void setState(State state) { m_state = state; stateChanged(state); }
    QString m_source;
    State m_state = State::Stopped;
    std::int64_t m_position = 0;
};
}

// Inline keeps white-box setup on the test thread; frontend actions still
// cross CoreClient's queued boundary and settle through an explicit barrier.
class RuntimeFixture final {
public:
    explicit RuntimeFixture(RuntimeHost::BackendFactory factory = {})
        : m_host(RuntimeHost::Mode::Inline, factory ? std::move(factory)
                     : RuntimeHost::BackendFactory([] { return new RuntimeTest::InertPlayback; })),
          m_client(m_host)
    {
        m_conns.push_back(m_host.startupFailed.connectScoped(m_alive.token(),
            [this](const StartupStorage::Report &report) { m_startupError = QString::fromStdString(report.summary()); }));
        m_conns.push_back(m_host.stopped.connectScoped(m_alive.token(), [this](bool clean) {
            m_stopped = true; m_clean = clean;
        }));
    }
    ~RuntimeFixture()
    {
        if (!shutdown()) QTest::qFail("The isolated runtime did not shut down cleanly", __FILE__, __LINE__);
    }
    RuntimeFixture(const RuntimeFixture &) = delete;
    RuntimeFixture &operator=(const RuntimeFixture &) = delete;

    bool start(int timeoutMs = 10000) { return start({}, timeoutMs); }
    bool start(std::function<void(AppCore &)> setup, int timeoutMs = 10000,
               const muzaiten::domain::GenerationId *catalogue = nullptr)
    {
        if (m_started) return m_client.isReady();
        m_started = true;
        const auto generation = StoreGeneration::select();
        if (catalogue) m_host.start(generation, *catalogue);
        else m_host.start(generation);
        if (setup) m_client.post(std::move(setup));
        if (!QTest::qWaitFor([this] { return m_client.isReady() || !m_startupError.isEmpty(); }, timeoutMs)) return false;
        return m_client.isReady() && drain(timeoutMs);
    }
    AppCore &core() const
    {
        AppCore *core = m_host.inlineRuntime();
        Q_ASSERT(core != nullptr);
        return *core;
    }
    CoreClient &client() { return m_client; }
    RuntimeHost &host() { return m_host; }
    QString startupError() const { return m_startupError; }

    bool drain(int timeoutMs = 10000)
    {
        auto done = std::make_shared<bool>(false);
        m_client.barrier(m_client.aliveToken(), [done] { *done = true; });
        return QTest::qWaitFor([done] { return *done; }, timeoutMs);
    }
    // Flush the legacy History writer when available.
    bool flushHistory(int timeoutMs = 10000)
    {
        struct Completion { bool done = false; bool ok = false; };
        auto result = std::make_shared<Completion>();
        m_client.post([result](AppCore &core) {
            auto *writer = core.historyWriter();
            if (!writer) {
                result->done = true;
                return;
            }
            writer->flush(core.aliveToken(), [result](bool ok) { result->ok = ok; result->done = true; });
        });
        return QTest::qWaitFor([result] { return result->done; }, timeoutMs) && result->ok && drain(timeoutMs);
    }
    bool shutdown(int timeoutMs = 10000)
    {
        if (!m_started) return true;
        if (!m_stopped && !m_host.isStopping()) m_host.shutdown(std::chrono::milliseconds(timeoutMs));
        return QTest::qWaitFor([this] { return m_stopped; }, timeoutMs + 1000) && m_clean;
    }
    static bool flushSettings(SettingsStore &store, int timeoutMs = 10000)
    {
        muzaiten::native::AliveGuard context;
        struct Completion { bool done = false; bool ok = false; };
        auto result = std::make_shared<Completion>();
        store.mirror()->flush(context.token(), [result](bool ok) { result->ok = ok; result->done = true; });
        return QTest::qWaitFor([result] { return result->done; }, timeoutMs) && result->ok;
    }
    // Wait for worker computation without delivering its queued completion;
    // tests can then mutate the live library before a prepared result installs.
    static bool waitForThreads(const QList<QThread *> &threads, int timeoutMs = 10000)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            bool finished = true;
            for (const auto *thread : threads) if (!thread->isFinished()) { finished = false; break; }
            if (finished) return true;
            QThread::msleep(1);
        }
        return false;
    }
    static bool waitForThreads(std::unordered_map<std::uint64_t, std::jthread> &threads)
    {
        for (auto &[id, thread] : threads) {
            Q_UNUSED(id);
            if (thread.joinable()) thread.join();
        }
        return true;
    }

private:
    mutable RuntimeHost m_host;
    CoreClient m_client;
    QString m_startupError;
    bool m_started = false;
    bool m_stopped = false;
    bool m_clean = false;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_conns;
};
