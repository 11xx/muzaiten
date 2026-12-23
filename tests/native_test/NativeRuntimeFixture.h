#pragma once

#include "NativeTest.h"
#include "app/AppCore.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "native/Signal.h"
#include "playback/PlaybackBackend.h"
#include "runtime/CoreClient.h"
#include "runtime/RuntimeHost.h"
#include "scrobble/HistoryWriter.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nt {

class InertPlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override
    {
        source_ = url;
        setState(State::Playing);
    }
    void loadPaused(const std::string &url) override
    {
        source_ = url;
        setState(State::Paused);
    }
    void prepareNext(const std::string &) override {}
    void pause() override { setState(State::Paused); }
    void resume() override { setState(State::Playing); }
    void stop() override
    {
        source_.clear();
        setState(State::Stopped);
    }
    void seek(std::int64_t positionMs) override
    {
        position_ = positionMs;
        positionChanged(positionMs);
    }
    void setVolume(double) override {}
    State state() const override { return state_; }
    bool hasSource() const override { return !source_.empty(); }
    std::int64_t position() const override { return position_; }
    std::int64_t duration() const override { return 180000; }

private:
    void setState(State nextState)
    {
        state_ = nextState;
        stateChanged(nextState);
    }

    std::string source_;
    State state_ = State::Stopped;
    std::int64_t position_ = 0;
};

// Inline keeps white-box setup on the test thread; frontend actions still
// cross CoreClient's queued boundary and settle through an explicit barrier.
class RuntimeFixture final {
public:
    explicit RuntimeFixture(RuntimeHost::BackendFactory factory = {})
        : host_(RuntimeHost::Mode::Inline, factory ? std::move(factory)
                     : RuntimeHost::BackendFactory([] { return new InertPlayback; }))
        , client_(host_)
    {
        conns_.push_back(host_.startupFailed.connectScoped(alive_.token(),
            [this](const StartupStorage::Report &report) { startupError_ = report.summary(); }));
        conns_.push_back(host_.stopped.connectScoped(alive_.token(), [this](bool clean) {
            stopped_ = true;
            clean_ = clean;
        }));
    }

    ~RuntimeFixture()
    {
        if (!shutdown()) {
            nt::recordFailure(__FILE__, __LINE__, "The isolated runtime did not shut down cleanly");
        }
    }

    RuntimeFixture(const RuntimeFixture &) = delete;
    RuntimeFixture &operator=(const RuntimeFixture &) = delete;

    bool start(int timeoutMs = 10000)
    {
        return start({}, timeoutMs);
    }

    bool start(
        std::function<void(AppCore &)> setup,
        int timeoutMs = 10000,
        const muzaiten::domain::GenerationId *catalogue = nullptr)
    {
        if (started_) {
            return client_.isReady();
        }
        started_ = true;
        const auto generation = StoreGeneration::select();
        if (catalogue != nullptr) {
            host_.start(generation, *catalogue);
        } else {
            host_.start(generation);
        }
        if (setup) {
            client_.post(std::move(setup));
        }
        if (!nt::waitFor([this] { return client_.isReady() || !startupError_.empty(); }, timeoutMs)) {
            return false;
        }
        return client_.isReady() && drain(timeoutMs);
    }

    AppCore &core() const
    {
        AppCore *runtimeCore = host_.inlineRuntime();
        if (runtimeCore == nullptr) {
            NT_FAIL("RuntimeFixture::core() called when inline runtime is not active");
        }
        return *runtimeCore;
    }

    CoreClient &client() noexcept { return client_; }
    RuntimeHost &host() noexcept { return host_; }
    [[nodiscard]] const std::string &startupError() const noexcept { return startupError_; }

    bool drain(int timeoutMs = 10000)
    {
        auto done = std::make_shared<bool>(false);
        client_.barrier(client_.aliveToken(), [done] { *done = true; });
        return nt::waitFor([done] { return *done; }, timeoutMs);
    }

    // Flush the legacy History writer when available.
    bool flushHistory(int timeoutMs = 10000)
    {
        struct Completion {
            bool done = false;
            bool ok = false;
        };
        auto result = std::make_shared<Completion>();
        client_.post([result](AppCore &runtimeCore) {
            auto *writer = runtimeCore.historyWriter();
            if (writer == nullptr) {
                result->done = true;
                return;
            }
            writer->flush(runtimeCore.aliveToken(), [result](bool ok) {
                result->ok = ok;
                result->done = true;
            });
        });
        return nt::waitFor([result] { return result->done; }, timeoutMs) && result->ok && drain(timeoutMs);
    }

    bool shutdown(int timeoutMs = 10000)
    {
        if (!started_) {
            return true;
        }
        if (!stopped_ && !host_.isStopping()) {
            host_.shutdown(std::chrono::milliseconds(timeoutMs));
        }
        return nt::waitFor([this] { return stopped_; }, timeoutMs + 1000) && clean_;
    }

    static bool flushSettings(SettingsStore &store, int timeoutMs = 10000)
    {
        muzaiten::native::AliveGuard context;
        struct Completion {
            bool done = false;
            bool ok = false;
        };
        auto result = std::make_shared<Completion>();
        store.mirror()->flush(context.token(), [result](bool ok) {
            result->ok = ok;
            result->done = true;
        });
        return nt::waitFor([result] { return result->done; }, timeoutMs) && result->ok;
    }

    static bool waitForThreads(std::unordered_map<std::uint64_t, std::jthread> &threads)
    {
        for (auto &[id, thread] : threads) {
            (void)id;
            if (thread.joinable()) {
                thread.join();
            }
        }
        return true;
    }

    static bool waitForThreads(std::vector<std::thread> &threads)
    {
        for (auto &thread : threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        return true;
    }

private:
    mutable RuntimeHost host_;
    CoreClient client_;
    std::string startupError_;
    bool started_ = false;
    bool stopped_ = false;
    bool clean_ = false;
    muzaiten::native::AliveGuard alive_;
    std::vector<muzaiten::native::ScopedConnection> conns_;
};

} // namespace nt
