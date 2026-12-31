#include "app/OlderDatabases.h"

#include "app/LegacyReturn.h"
#include "app/LegacySource.h"
#include "domain/HistoryStore.h"
#include "domain/LegacyConstants.h"
#include "native/Crypto.h"
#include "native/Fs.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <span>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace OlderDatabases {
namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using nj::Json;
using StorePaths::Refusal;
using Stopped = std::function<bool()>;
using Adoption = StoreGeneration::LegacyAdoption;

constexpr std::array suffixes{"", "-wal", "-shm", "-journal"};

struct Database {
    std::string key; // Its name in the adoption receipt.
    std::string path;
};

// In the order of the removal. The older storage opens none of them once the first is gone.
std::array<Database, 4> databases(const StoreGeneration &generation)
{
    using LegacySource::Store;
    const auto older = StoreGeneration::originals(generation.profile());
    return {{{std::string(LegacySource::storeName(Store::Library)), older.library(false).path()},
        {std::string(LegacySource::storeName(Store::Playlists)), older.playlists(false).path()},
        {std::string(LegacySource::storeName(Store::History)), older.history(false).path()},
        {std::string(LegacySource::storeName(Store::State)), older.settings(false).path()}}};
}

std::optional<struct stat> entry(const std::string &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0) return info;
    if (errno == ENOENT) return {};
    throw Refusal(path, "Cannot look at this file, so nothing was removed");
}

void checkStopped(const Stopped &stopped)
{
    if (stopped && stopped()) throw Refusal({}, "Removing was stopped. Nothing was removed.");
}

// One file, held open from its check to its removal.
class Held {
public:
    Held(std::string file, bool lockable) : path(std::move(file))
    {
        m_fd = ::open(path.c_str(), (lockable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (m_fd < 0 || ::fstat(m_fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1
            || info.st_uid != ::geteuid()) {
            if (m_fd >= 0) ::close(m_fd);
            throw Refusal(path, "This is not an ordinary file of yours with a single name, so nothing was removed");
        }
        struct flock range{};
        range.l_type = F_WRLCK;
        range.l_whence = SEEK_SET;
        range.l_start = 0x40000000; // Where every open SQLite connection holds a lock.
        range.l_len = 512;
        // A helper of the player inherits an earlier lock of this process until it runs its own program.
        for (int wait = 0; lockable && ::fcntl(m_fd, F_OFD_SETLK, &range) != 0; ++wait) {
            if (wait < 40) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            ::close(m_fd);
            throw Refusal(path, "Another program uses the older library, so nothing was removed");
        }
    }
    Held(Held &&other) noexcept : path(std::move(other.path)), info(other.info), m_fd(std::exchange(other.m_fd, -1)) {}
    Held(const Held &) = delete;
    Held &operator=(const Held &) = delete;
    Held &operator=(Held &&) = delete;
    ~Held() { if (m_fd >= 0) ::close(m_fd); }

    std::string digest(const Stopped &stopped) const
    {
        nj::Sha256Hasher hash;
        std::vector<std::uint8_t> buffer(1 << 20);
        for (off_t offset = 0; offset < info.st_size;) {
            checkStopped(stopped);
            const auto read = ::pread(m_fd, buffer.data(), buffer.size(), offset);
            if (read < 0 && errno == EINTR) continue;
            if (read <= 0) throw Refusal(path, "Cannot read this file, so nothing was removed");
            hash.update(std::span<const std::uint8_t>(buffer.data(), static_cast<std::size_t>(read)));
            offset += read;
        }
        return hash.finalizeHex();
    }

    bool unchanged() const
    {
        const auto now = entry(path);
        return now && StorePaths::statUnchanged(info, *now);
    }

    std::string path;
    struct stat info{};

private:
    int m_fd = -1;
};

std::optional<Held> hold(const std::string &path, bool lockable = false)
{
    if (!entry(path)) return {};
    return std::optional<Held>(std::in_place, path, lockable);
}

// Adds the files of one database once each holds what the adoption converted.
void identify(const Database &database, const Json &copies, std::vector<Held> &files, const Stopped &stopped)
{
    static const auto nothing = nj::Sha256Hasher().finalizeHex();
    const auto recorded = nj::getObjectOrEmpty(copies, database.key);
    const auto mainDigest = nj::getString(recorded, "main_sha256");
    auto walDigest = nj::getString(recorded, "wal_sha256");
    if (walDigest == nothing) walDigest.clear();
    if (mainDigest.size() != 64)
        throw Refusal(database.path, "The record of the upgrade does not describe this database, so nothing was removed");

    const auto changed = [](const std::string &path) {
        return Refusal(path, "This file of the older library changed after the upgrade and may hold something the current "
            "library does not. Both libraries stay.");
    };
    auto main = hold(database.path, true);
    auto wal = hold(database.path + "-wal"), shm = hold(database.path + "-shm"), journal = hold(database.path + "-journal");
    if (journal && journal->info.st_size > 0) throw changed(journal->path);
    const auto walFound = wal && wal->info.st_size > 0 ? wal->digest(stopped) : std::string();
    if (main && (main->digest(stopped) != mainDigest || walFound != walDigest)) throw changed(main->path);
    if (!walFound.empty() && walFound != walDigest) throw changed(wal->path);
    for (auto *file : {&main, &wal, &shm, &journal})
        if (*file) files.push_back(std::move(**file));
}

// The upgraded library becomes the only one, so SQLite reads all of it once more.
void checkUpgraded(const StoreGeneration &generation, const std::vector<Held> &files, const Stopped &stopped)
{
    const auto pair = generation.selectedHistory();
    std::vector<std::string> open{pair->corePath().filePath(), pair->filePath(), generation.library(false).path(),
        generation.settings(false).path()};
    if (const auto deliveries = generation.legacyContinuityProfile())
        open.push_back((fs::path(deliveries->state) / "scrobble-delivery.sqlite").string());
    for (const auto &path : open) {
        checkStopped(stopped);
        const auto info = entry(path);
        if (!info || std::ranges::any_of(files, [&](const Held &file) {
                return file.info.st_dev == info->st_dev && file.info.st_ino == info->st_ino;
            }))
            throw Refusal(path, "The current library is not complete without the older one, so nothing was removed");
        sqlite3 *db = nullptr;
        sqlite3_stmt *check = nullptr;
        bool good = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr) == SQLITE_OK;
        if (good) {
            sqlite3_busy_timeout(db, 5000);
            sqlite3_progress_handler(db, 100000, [](void *stop) {
                const auto &asked = *static_cast<const Stopped *>(stop);
                return asked && asked() ? 1 : 0;
            }, const_cast<Stopped *>(&stopped));
            good = sqlite3_prepare_v2(db, "PRAGMA quick_check(1)", -1, &check, nullptr) == SQLITE_OK
                && sqlite3_step(check) == SQLITE_ROW
                && std::string_view(reinterpret_cast<const char *>(sqlite3_column_text(check, 0))) == "ok";
        }
        sqlite3_finalize(check);
        sqlite3_close(db);
        checkStopped(stopped);
        if (!good) throw Refusal(path, "The current library did not pass its check, so the older one stays");
    }
}

// Whether the generation came from older databases of this profile.
bool upgraded(const StoreGeneration &generation)
{
    return generation.legacyBridge() && generation.selectedHistory()
        && !muzaiten::domain::HistoryPath::createdNew(generation.profile());
}

std::string returnCommand(const AppPaths::Profile &profile)
{
    const auto quoted = [](std::string_view text) {
        std::string result = "'";
        for (const char c : text) c == '\'' ? result += "'\\''" : result += c;
        return result + "'";
    };
    // The command refuses a profile for which the environment names the upgraded library.
    const char *asked = std::getenv("MUZAITEN_STORE_GENERATION");
    std::string command = asked && *asked ? "MUZAITEN_STORE_GENERATION=legacy muzaiten" : "muzaiten";
    if (!profile.root.empty()) command += " --state-root " + quoted(profile.root);
    if (profile.dataExplicit) command += " --data-dir " + quoted(profile.data);
    if (profile.stateExplicit) command += " --state-dir " + quoted(profile.state);
    if (profile.cacheExplicit) command += " --cache-dir " + quoted(profile.cache);
    if (profile.configExplicit) command += " --config-dir " + quoted(profile.config);
    return command + " legacy-bridge go-back";
}

// Why this profile may not remove the older databases, whatever they hold.
std::optional<Refusal> obstacle(const StoreGeneration &generation)
{
    const auto &profile = generation.profile();
    if (LegacyReturn::interrupted(profile))
        return Refusal(profile.data, "A return to the older library was interrupted. Finish it first.");
    if (StoreGeneration::legacyAdoption(profile) != Adoption::Settled)
        return Refusal({}, "Muzaiten has to start once more before you can remove them.");
    if (const auto folder = AppPaths::unpairedDir(profile); !folder.empty())
        return Refusal(folder, "Another library may use the settings or databases in this folder too, so the older library stays");
    try {
        if (!generation.legacyContinuityProfile())
            return Refusal(profile.data, "The record of the upgrade does not say that your scrobbler sign-ins and waiting "
                "listens were kept, so the older library stays");
    } catch (const Refusal &missing) {
        return missing;
    }
    return {};
}

} // namespace

Json status(const StoreGeneration &generation)
{
    Json result{{"present", false}};
    if (!upgraded(generation)) return result;
    const auto adoption = StoreGeneration::legacyAdoption(generation.profile());
    if (adoption != Adoption::Settled && adoption != Adoption::Active) return result;
    std::int64_t bytes = 0;
    int files = 0, whole = 0;
    std::vector<std::string> folders;
    for (const auto &database : databases(generation)) {
        for (const auto *suffix : suffixes) {
            const auto found = entry(database.path + suffix);
            if (!found) continue;
            ++files;
            bytes += S_ISREG(found->st_mode) ? found->st_size : 0;
            whole += *suffix == '\0' ? 1 : 0;
            if (auto folder = fs::path(database.path).parent_path().string(); !std::ranges::contains(folders, folder))
                folders.push_back(std::move(folder));
        }
    }
    if (files == 0) return result;
    const auto kept = obstacle(generation);
    result = Json{{"present", true}, {"files", files}, {"bytes", bytes}, {"folders", folders},
        {"removable", !kept}, {"complete", whole == 4}};
    if (kept) result["reason"] = kept->path.empty() ? std::string(kept->what()) : std::string(kept->what()) + " (" + kept->path + ")";
    if (whole == 4 && adoption == Adoption::Settled && AppPaths::unpairedDir(generation.profile()).empty())
        result["go_back"] = returnCommand(generation.profile());
    return result;
}

Json remove(const StoreGeneration &generation, const Stopped &stopped)
{
    const auto &profile = generation.profile();
    if (!upgraded(generation)) throw Refusal(profile.data, "This library has no older one beside it");
    generation.checkAdoptionProfile();
    if (const auto kept = obstacle(generation)) throw *kept;

    const auto receiptPath = fs::path(profile.data) / "generations" / muzaiten::domain::legacyAdoptionName;
    const auto receipt = nj::parseJsonObject(nj::readFileText(receiptPath, 1024 * 1024).value_or(std::string()));
    if (!receipt) throw Refusal(receiptPath.string(), "The record of the upgrade cannot be read");
    const auto copies = nj::getObjectOrEmpty(
        nj::getObjectOrEmpty(nj::getObjectOrEmpty(*receipt, "preview"), "source"), "copies");
    // Read before the files are locked. Their own state says more when it refuses.
    const bool signInsKept = LegacySource::keepsScrobbleSettings(generation);
    std::vector<Held> files;
    for (const auto &database : databases(generation)) identify(database, copies, files, stopped);
    if (files.empty()) throw Refusal(profile.data, "The older databases are gone already");
    // Without its library database an earlier removal has already passed this.
    if (!signInsKept && files.front().path == databases(generation).front().path)
        throw Refusal(profile.data, "The current library does not hold your scrobbler sign-ins yet, so nothing was removed. "
            "Quit Muzaiten and start it again first.");
    checkUpgraded(generation, files, stopped);
    checkStopped(stopped);
    for (const auto &file : files)
        if (!file.unchanged()) throw Refusal(file.path, "This file changed just now, so nothing was removed");

    std::int64_t bytes = 0;
    for (const auto &file : files) {
        const fs::path folder = fs::path(file.path).parent_path();
        if (!file.unchanged() || ::unlink(file.path.c_str()) != 0)
            throw Refusal(file.path, "This file could not be removed. The current library is complete, and removing can be repeated.");
        if (const auto synced = nj::fsyncDir(folder); !synced)
            throw Refusal(folder.string(), "Cannot confirm the removal on the disk. It can be repeated.");
        bytes += file.info.st_size;
    }
    return Json{{"removed", files.size()}, {"bytes", bytes}};
}

} // namespace OlderDatabases
