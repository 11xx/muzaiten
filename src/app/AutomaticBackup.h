#pragma once

#include "app/ProfileBackup.h"
#include "app/StoreGeneration.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// Makes a profile backup a day in the folder that the listener chose, for a
// library on the older storage. Core storage has RecoveryFolder instead.
//
// Each computer and profile gets its own directory below "Muzaiten Backups", so
// several can share one folder. Only that directory is ever tidied up. Lives on
// one event loop, with one worker thread while a backup is being made.
class AutomaticBackup final {
public:
    using Time = std::chrono::sys_seconds;

    // `busy` asks for a later attempt, for example during a library scan.
    AutomaticBackup(muzaiten::native::EventLoop &loop, StoreGeneration generation, std::function<bool()> busy);
    ~AutomaticBackup();
    AutomaticBackup(const AutomaticBackup &) = delete;
    AutomaticBackup &operator=(const AutomaticBackup &) = delete;

    // An empty folder switches the backups off. What was made stays.
    void setFolder(const std::string &folder, std::chrono::milliseconds firstLook);
    // Cancels a running backup and waits for it.
    void stop();

    // Uses the names of RecoveryFolder::status(), with "backup_at" in addition.
    muzaiten::native::Json status() const;

    muzaiten::native::Signal<> changed;

    // Which backups stay: the newest of each of the last 7 days that have one,
    // and the newest of each of the last 5 weeks that have one.
    static std::vector<Time> kept(std::vector<Time> made);
    static bool due(const std::vector<Time> &made, Time now);

private:
    struct Outcome {
        std::string error;
        bool unavailable = false;
        std::vector<Time> made;
    };
    void look();
    void again(std::chrono::milliseconds delay);
    void finish(const Outcome &outcome);

    muzaiten::native::EventLoop &m_loop;
    StoreGeneration m_generation;
    std::function<bool()> m_busy;
    std::string m_folder;
    Outcome m_last;
    muzaiten::native::EventLoop::TimerId m_timer = 0;
    std::uint64_t m_choice = 0;
    std::atomic_bool m_cancelled{false};
    std::thread m_worker;
    bool m_running = false;
    bool m_stopped = false;
    muzaiten::native::AliveGuard m_alive;
};
