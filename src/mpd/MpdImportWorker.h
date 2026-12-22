#pragma once

#include "app/StoreFile.h"
#include "mpd/MpdCatalogue.h"
#include "native/Signal.h"

#include <QString>

#include <atomic>
#include <functional>
#include <memory>

class MpdImportWorker final {
public:
    using Writer = std::function<bool(MpdCatalogue::Step, const std::shared_ptr<std::atomic_bool> &, bool &more, QString &error)>;

    MpdImportWorker(StoreFile databasePath,
                    QString configPath,
                    QString musicDirectory,
                    QString host,
                    quint16 port,
                    int timeoutMs,
                    Writer writer = {}, QString password = {});

    // Request cancellation. Thread-safe (atomic); the blocking run() loop and
    // the MpdClient waits observe it and return promptly.
    void cancel() { m_cancel->store(true); }
    bool wasCancelled() const { return m_aborted.load(); }

    void run();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<int, int> progress;
    muzaiten::native::Signal<int, QString> finished;

private:
    StoreFile m_databasePath;
    QString m_configPath;
    QString m_musicDirectory;
    QString m_host;
    QString m_password;
    quint16 m_port = 6600;
    int m_timeoutMs = 5000;
    Writer m_writer;
    std::shared_ptr<std::atomic_bool> m_cancel = std::make_shared<std::atomic_bool>(false);
    std::atomic_bool m_aborted{false};
    muzaiten::native::AliveGuard m_alive;
};
