#pragma once

#include "extensions/ExtensionManifest.h"
#include "native/EventLoop.h"
#include "native/Fs.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

struct ExtensionActivationCheckResult {
    enum class Outcome { Passed, Deferred, Failed, Canceled };
    Outcome outcome = Outcome::Failed;
    std::string reason;
    std::string rollbackReason;
    std::string playerRevision;
    int exitCode = -1;
};

class ExtensionActivationCheckRunner final {
public:
    enum class ExitStatus { Normal, Crashed };

    explicit ExtensionActivationCheckRunner(muzaiten::native::EventLoop *loop = nullptr);
    ~ExtensionActivationCheckRunner();

    ExtensionActivationCheckRunner(const ExtensionActivationCheckRunner &) = delete;
    ExtensionActivationCheckRunner &operator=(const ExtensionActivationCheckRunner &) = delete;

    static ExtensionActivationCheckResult parseOutput(int exitCode, ExitStatus exitStatus,
                                                      std::string_view stdoutBytes);

    void start(const std::string &executable, const ExtensionActivationCheck &check,
               int timeoutOverrideMs, std::function<void(ExtensionActivationCheckResult)> done);
    void cancel();
    bool running() const { return m_running; }

private:
    struct RunState;

    void killProcessGroup();
    void complete(ExtensionActivationCheckResult result);

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    std::shared_ptr<RunState> m_runState;
    std::uint64_t m_runGeneration = 0;
    muzaiten::native::NativeTimer m_timer;
    std::unique_ptr<muzaiten::native::ScopedTempDir> m_tempDir;
    std::string m_stdout;
    std::int64_t m_processGroupId = 0;
    bool m_running = false;
    bool m_timedOut = false;
    bool m_stdoutOverflow = false;
    bool m_canceled = false;
    std::function<void(ExtensionActivationCheckResult)> m_done;
};
