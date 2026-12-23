#pragma once

#include "app/StoreFile.h"
#include "mpd/MpdCatalogue.h"
#include "native/Signal.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class MpdImportWorker final {
public:
    using Writer = std::function<bool(MpdCatalogue::Step, const std::shared_ptr<std::atomic_bool> &, bool &more, std::string &error)>;

    MpdImportWorker(StoreFile databasePath,
                    std::string configPath,
                    std::string musicDirectory,
                    std::string host,
                    std::uint16_t port,
                    int timeoutMs,
                    Writer writer = {}, std::string password = {});

    // Request cancellation. Thread-safe (atomic); the blocking run() loop and
    // the MpdClient waits observe it and return promptly.
    void cancel() { m_cancel->store(true); }
    bool wasCancelled() const { return m_aborted.load(); }

    void run();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<int, int> progress;
    muzaiten::native::Signal<int, std::string> finished;

private:
    StoreFile m_databasePath;
    std::string m_configPath;
    std::string m_musicDirectory;
    std::string m_host;
    std::string m_password;
    std::uint16_t m_port = 6600;
    int m_timeoutMs = 5000;
    Writer m_writer;
    std::shared_ptr<std::atomic_bool> m_cancel = std::make_shared<std::atomic_bool>(false);
    std::atomic_bool m_aborted{false};
    muzaiten::native::AliveGuard m_alive;
};
