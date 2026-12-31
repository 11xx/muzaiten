#include "app/AutomaticBackup.h"

#include "native/Crypto.h"
#include "native/Fs.h"

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <exception>
#include <optional>
#include <set>
#include <utility>

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using Time = AutomaticBackup::Time;
using namespace std::chrono_literals;

constexpr std::string_view sharedName = "Muzaiten Backups";
constexpr std::string_view removedName = ".muzaiten-backup.removed";
constexpr auto lookEvery = 1h;
constexpr auto lookAgainWhenBusy = 5min;
constexpr auto backupEvery = 24h;
constexpr std::size_t daysKept = 7;
constexpr std::size_t weeksKept = 5;

// A stable directory name for this computer and profile. The name of the
// computer is for the listener, and the digest tells equal names apart.
std::string ownName(const AppPaths::Profile &profile)
{
    std::array<char, 256> host{};
    std::string name;
    if (::gethostname(host.data(), host.size() - 1) == 0) {
        for (const char letter : std::string_view(host.data())) {
            const bool plain = std::isalnum(static_cast<unsigned char>(letter)) != 0 || letter == '-';
            if (name.size() < 40) name.push_back(plain ? letter : '-');
        }
    }
    if (name.empty()) name = "computer";
    const auto machine = nj::readFileText("/etc/machine-id", 256).value_or("");
    return name + "-" + nj::sha256Hex(machine + '\n' + profile.data).substr(0, 8);
}

std::optional<Time> timeOf(const std::string &name)
{
    std::tm parts{};
    int length = 0;
    if (std::sscanf(name.c_str(), "muzaiten-backup-%4d%2d%2d-%2d%2d%2d%n", &parts.tm_year, &parts.tm_mon, &parts.tm_mday,
                    &parts.tm_hour, &parts.tm_min, &parts.tm_sec, &length) != 6 || length != 31)
        return std::nullopt;
    const auto rest = std::string_view(name).substr(31);
    if (!rest.empty() && (rest.front() != '-' || rest.find_first_not_of("0123456789", 1) != std::string_view::npos))
        return std::nullopt;
    parts.tm_year -= 1900;
    parts.tm_mon -= 1;
    return Time(std::chrono::seconds(::timegm(&parts)));
}

struct Made {
    Time at;
    fs::path folder;
};

std::vector<Made> madeIn(const fs::path &own)
{
    std::vector<Made> found;
    std::error_code ec;
    for (auto it = fs::directory_iterator(own, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code ignored;
        if (!fs::is_directory(it->symlink_status(ignored)) || !fs::is_regular_file(fs::symlink_status(it->path() / "manifest.json", ignored)))
            continue;
        if (const auto at = timeOf(it->path().filename().string())) found.push_back({*at, it->path()});
    }
    std::ranges::sort(found, {}, &Made::at);
    return found;
}

std::vector<Time> timesOf(const std::vector<Made> &made)
{
    std::vector<Time> times;
    for (const auto &one : made) times.push_back(one.at);
    return times;
}

void tidy(const fs::path &own)
{
    // A removal starts with a rename, so a half removed backup is never listed.
    const auto removed = own / removedName;
    std::error_code ec;
    fs::remove_all(removed, ec);
    const auto made = madeIn(own);
    const auto kept = AutomaticBackup::kept(timesOf(made));
    for (const auto &one : made) {
        if (std::ranges::binary_search(kept, one.at)) continue;
        fs::rename(one.folder, removed, ec);
        if (ec) return;
        fs::remove_all(removed, ec);
        if (ec) return;
    }
}

} // namespace

std::vector<Time> AutomaticBackup::kept(std::vector<Time> made)
{
    std::ranges::sort(made, std::ranges::greater());
    std::set<std::chrono::sys_days> days;
    std::set<std::chrono::sys_days> weeks;
    std::vector<Time> out;
    for (const auto at : made) {
        const auto day = std::chrono::floor<std::chrono::days>(at);
        const auto monday = day - (std::chrono::weekday(day) - std::chrono::Monday);
        const bool ofDay = days.size() < daysKept && days.insert(day).second;
        const bool ofWeek = weeks.size() < weeksKept && weeks.insert(monday).second;
        if (ofDay || ofWeek) out.push_back(at);
    }
    std::ranges::sort(out);
    return out;
}

bool AutomaticBackup::due(const std::vector<Time> &made, Time now)
{
    // A time far ahead comes from a clock that was wrong. It must not stop the
    // backups until that date.
    return std::ranges::none_of(made, [&](Time at) { return at > now - backupEvery && at < now + backupEvery; });
}

AutomaticBackup::AutomaticBackup(muzaiten::native::EventLoop &loop, StoreGeneration generation, std::function<bool()> busy)
    : m_loop(loop)
    , m_generation(std::move(generation))
    , m_busy(std::move(busy))
{
}

AutomaticBackup::~AutomaticBackup() { stop(); }

void AutomaticBackup::stop()
{
    m_stopped = true;
    m_alive.invalidate();
    if (m_timer != 0) m_loop.cancelTimer(std::exchange(m_timer, 0));
    m_cancelled.store(true, std::memory_order_release);
    if (m_worker.joinable()) m_worker.join();
}

void AutomaticBackup::setFolder(const std::string &folder, std::chrono::milliseconds firstLook)
{
    if (m_stopped) return;
    ++m_choice;
    m_folder = folder;
    m_last = {};
    if (m_running) m_cancelled.store(true, std::memory_order_release);
    if (m_folder.empty()) {
        if (m_timer != 0) m_loop.cancelTimer(std::exchange(m_timer, 0));
        return;
    }
    again(firstLook);
}

void AutomaticBackup::again(std::chrono::milliseconds delay)
{
    if (m_timer != 0) m_loop.cancelTimer(m_timer);
    m_timer = m_loop.scheduleAfter(delay, [this, alive = m_alive.token()] {
        if (!alive.alive()) return;
        m_timer = 0;
        look();
    });
}

void AutomaticBackup::look()
{
    if (m_stopped || m_folder.empty()) return;
    if (m_running || (m_busy && m_busy())) {
        again(m_running ? std::chrono::milliseconds(1s) : std::chrono::milliseconds(lookAgainWhenBusy));
        return;
    }
    if (m_worker.joinable()) m_worker.join();
    m_running = true;
    m_cancelled.store(false, std::memory_order_release);
    changed();
    // The folder can be on a drive that is slow to answer, so the worker looks
    // at it too.
    m_worker = std::thread([this, choice = m_choice, chosen = fs::path(m_folder), alive = m_alive.token()] {
        ::pthread_setname_np(::pthread_self(), "muz-backup");
        Outcome outcome;
        try {
            std::error_code ec;
            // An archive of recovery points keeps its own layout.
            const auto parent = chosen.filename() == "Muzaiten Recovery" ? chosen.parent_path() : chosen;
            const auto own = parent / sharedName / ownName(m_generation.profile());
            if (!fs::is_directory(chosen, ec)) {
                outcome.unavailable = true;
                outcome.error = "The backup folder is not there. Connect its drive or choose another folder.";
            } else if (auto ready = nj::ensureDir(own, 0700); !ready) {
                outcome.error = "Cannot write to the backup folder.";
            } else {
                if (due(timesOf(madeIn(own)), std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()))) {
                    const auto created = ProfileBackup::create(m_generation, own,
                        [this] { return m_cancelled.load(std::memory_order_acquire); });
                    if (created) tidy(own);
                    else outcome.error = "The last backup failed: " + created.error() + ".";
                }
                outcome.made = timesOf(madeIn(own));
            }
        } catch (const std::exception &) {
            outcome.error = "The last backup failed.";
        }
        muzaiten::native::postGuarded(m_loop, alive, [this, choice, outcome = std::move(outcome)] {
            m_running = false;
            if (choice == m_choice) finish(outcome);
        });
    });
}

void AutomaticBackup::finish(const Outcome &outcome)
{
    m_last = outcome;
    again(lookEvery);
    changed();
}

muzaiten::native::Json AutomaticBackup::status() const
{
    if (m_folder.empty()) return muzaiten::native::Json::object();
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const std::int64_t last = m_last.made.empty() ? 0 : m_last.made.back().time_since_epoch().count();
    return {
        {"available", true},
        {"folder", m_folder},
        {"busy", m_running},
        {"current", !m_last.made.empty() && m_last.made.back() > now - 2 * backupEvery},
        {"newer", false},
        {"unavailable", m_last.unavailable},
        {"cancelled", false},
        {"error", m_last.error},
        {"backup_at", last},
        {"backups", static_cast<std::int64_t>(m_last.made.size())},
    };
}
