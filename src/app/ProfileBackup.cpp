#include "app/ProfileBackup.h"

#include "app/StorePathChecks.h"
#include "core/Version.h"
#include "db/StoreSnapshot.h"
#include "features/Sha256Stream.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/SqliteDb.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>
#include <optional>
#include <set>

namespace ProfileBackup {
namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using muzaiten::native::Json;
using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;

constexpr std::string_view schemaName = "muzaiten-profile-backup/1";
constexpr std::string_view manifestName = "manifest.json";
constexpr std::string_view stageName = ".muzaiten-backup.partial";
constexpr std::string_view libraryFile = "data/library.sqlite";
constexpr std::string_view historyFile = "data/history.sqlite";
constexpr std::uintmax_t smallFileLimit = 4U * 1024U * 1024U;
constexpr std::size_t fileCountLimit = 4096;
constexpr std::size_t manifestLimit = 4U * 1024U * 1024U;

using Failure = std::unexpected<std::string>;

struct Entry {
    std::string rel;
    std::uint64_t size = 0;
    std::string sha256;
};

class Descriptor {
public:
    explicit Descriptor(int fd) : m_fd(fd) {}
    ~Descriptor() { if (m_fd >= 0) ::close(m_fd); }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    int get() const { return m_fd; }

private:
    int m_fd;
};

bool safeRelative(std::string_view rel)
{
    if (rel.empty() || rel.front() == '/' || rel.find('\0') != std::string_view::npos) return false;
    for (const auto &part : fs::path(rel)) {
        if (part.empty() || part == "." || part == "..") return false;
    }
    return rel.starts_with("data/") || rel.starts_with("state/") || rel.starts_with("config/");
}

std::expected<Entry, std::string> describe(const fs::path &root, std::string rel)
{
    const Descriptor file(::open((root / rel).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat info {};
    if (file.get() < 0 || ::fstat(file.get(), &info) != 0 || !S_ISREG(info.st_mode))
        return Failure(std::format("{} is missing or is not a regular file", rel));
    muzaiten::features::Sha256Stream hash;
    std::vector<std::uint8_t> buffer(1U << 20U);
    std::uint64_t size = 0;
    for (;;) {
        const auto count = ::read(file.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return Failure(std::format("cannot read {}", rel));
        if (count == 0) break;
        hash.update(buffer.data(), static_cast<std::size_t>(count));
        size += static_cast<std::uint64_t>(count);
    }
    return Entry{std::move(rel), size, hash.finalizeHex()};
}

std::expected<void, std::string> copySmallFile(const fs::path &source, const fs::path &destination)
{
    const auto bytes = nj::readFile(source, smallFileLimit);
    if (!bytes) return Failure(bytes.error());
    if (auto made = nj::ensureDir(destination.parent_path(), 0700); !made) return made;
    return nj::atomicWriteFile(destination, *bytes, 0600);
}

// Regular files under root/sub. Links, sockets and large files stay out and are named in the manifest.
std::vector<std::string> smallFiles(const fs::path &root, std::string_view label, std::vector<std::string> &skipped)
{
    std::vector<std::string> found;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return found;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        const auto rel = (fs::path(label) / it->path().lexically_relative(root)).generic_string();
        if (fs::is_directory(status)) continue;
        if (!fs::is_regular_file(status) || it->file_size(ec) > smallFileLimit || found.size() >= fileCountLimit) {
            skipped.push_back(rel);
            continue;
        }
        found.push_back(rel);
    }
    std::ranges::sort(found);
    return found;
}

std::expected<SqliteDb, std::string> openClosedCopy(const fs::path &file, bool readOnly)
{
    SqliteOpenOptions options;
    options.readOnly = readOnly;
    options.createIfMissing = false;
    options.walMode = false;
    options.foreignKeys = false;
    options.synchronousNormal = false;
    return SqliteDb::open(file, options);
}

std::int64_t countOf(const fs::path &file, std::string_view sql)
{
    auto db = openClosedCopy(file, true);
    if (!db) return 0;
    auto statement = db->prepare(sql);
    if (!statement) return 0;
    const auto row = statement->step();
    return row && *row ? statement->columnInt64(0) : 0;
}

std::string nowUtc(const char *format)
{
    const auto seconds = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm parts {};
    ::gmtime_r(&seconds, &parts);
    std::array<char, 32> text {};
    const auto length = std::strftime(text.data(), text.size(), format, &parts);
    return {text.data(), length};
}

// rename(2) that never replaces. A filesystem without that flag gets a check
// first, which leaves a gap that only another program could use.
bool renameNew(const fs::path &from, const fs::path &to)
{
    if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return false;
    struct stat existing {};
    if (::lstat(to.c_str(), &existing) == 0) {
        errno = EEXIST;
        return false;
    }
    return ::rename(from.c_str(), to.c_str()) == 0;
}

std::expected<void, std::string> syncTree(const fs::path &root)
{
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        if (auto synced = nj::fsyncDir(it->path()); !synced) return synced;
    }
    if (ec) return Failure("cannot read the new backup");
    return nj::fsyncDir(root);
}

std::expected<std::vector<Entry>, std::string> entriesOf(const Json &manifest)
{
    if (nj::getString(manifest, "schema") != schemaName) return Failure("this is not a backup that this version can read");
    const auto *files = nj::findField(manifest, "files");
    if (files == nullptr || !files->is_array() || files->empty() || files->size() > fileCountLimit * 2)
        return Failure("the backup manifest has no usable list of files");
    std::vector<Entry> entries;
    std::set<std::string> seen;
    for (const auto &file : *files) {
        Entry entry{nj::getString(file, "path"), static_cast<std::uint64_t>(nj::getInt64(file, "size", -1)),
                    nj::getString(file, "sha256")};
        if (!safeRelative(entry.rel) || entry.sha256.size() != 64 || !seen.insert(entry.rel).second)
            return Failure("the backup manifest lists an unusable file");
        entries.push_back(std::move(entry));
    }
    return entries;
}

fs::path placeFor(const AppPaths::Profile &profile, std::string_view rel)
{
    const auto split = rel.find('/');
    const auto area = rel.substr(0, split);
    const auto &root = area == "data" ? profile.data : area == "state" ? profile.state : profile.config;
    return fs::path(root) / rel.substr(split + 1);
}

} // namespace

const std::vector<std::string> &notIncluded()
{
    static const std::vector<std::string> names{
        "music files",
        "sound analysis",
        "covers and search caches",
        "extensions, their data and pending reports",
        "sign-ins in the desktop keyring or a passphrase vault",
    };
    return names;
}

std::expected<Created, std::string> create(const StoreGeneration &generation, const fs::path &parent,
    const std::function<bool()> &cancelled)
{
    if (generation.selectedHistory())
        return Failure("this library uses Core storage. Use recovery points instead: muzaiten checkpoint advance");
    const auto &profile = generation.profile();
    std::error_code ec;
    const auto home = fs::canonical(parent, ec);
    if (ec || !fs::is_directory(home, ec)) return Failure("choose an existing folder for the backup");
    for (const auto &area : {profile.data, profile.state, profile.config, profile.cache}) {
        if (!area.empty() && StorePaths::within(home, StorePaths::resolvedPath(area)))
            return Failure("choose a folder outside muzaiten's own data, settings and cache");
    }

    // Writers lock in this order. See LibraryWriter.
    const std::array<std::pair<std::string, std::string>, 4> stores{{
        {std::string(libraryFile), generation.library(false).path()},
        {"data/playlists.sqlite", generation.playlists(false).path()},
        {std::string(historyFile), generation.history(false).path()},
        {"state/state.sqlite", generation.settings(false).path()},
    }};
    std::uintmax_t needed = 0;
    std::vector<std::pair<std::string, std::string>> present;
    for (const auto &store : stores) {
        if (!fs::exists(store.second, ec)) continue;
        present.push_back(store);
        needed += fs::file_size(store.second, ec);
        if (const auto wal = fs::file_size(store.second + "-wal", ec); !ec) needed += wal;
    }
    if (present.empty() || present.front().first != libraryFile) return Failure("this profile has no library to back up");
    struct statvfs space {};
    if (::statvfs(home.c_str(), &space) == 0
        && static_cast<std::uintmax_t>(space.f_bavail) * space.f_frsize < needed + needed / 10)
        return Failure(std::format("the folder needs about {} MB of free space", (needed + needed / 10) / 1'000'000 + 1));

    // One stage per folder. The lock tells an interrupted stage from a running one.
    const Descriptor folderLock(::open(home.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (folderLock.get() < 0) return Failure("cannot open the chosen folder");
    if (::flock(folderLock.get(), LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK)
        return Failure("another backup into this folder is running");
    const auto stage = home / stageName;
    fs::remove_all(stage, ec);
    if (::mkdir(stage.c_str(), 0700) != 0) return Failure("cannot write to the chosen folder");
    auto cleanup = nj::makeScopeGuard([&stage] {
        std::error_code ignored;
        fs::remove_all(stage, ignored);
    });

    std::vector<StoreSnapshot::Copy> copies;
    for (const auto &[rel, live] : present) {
        if (auto made = nj::ensureDir((stage / rel).parent_path(), 0700); !made) return Failure(made.error());
        copies.push_back({live, stage / rel});
    }
    StoreSnapshot::Options options;
    options.cancelled = cancelled;
    const auto snapshot = StoreSnapshot::copyTogether(copies, options);
    if (!snapshot) return Failure(snapshot.error());

    std::vector<std::string> rels;
    for (const auto &store : present) rels.push_back(store.first);
    std::vector<std::string> skipped;
    for (const auto &[root, label] : {std::pair{fs::path(profile.config), std::string("config")},
                                     std::pair{fs::path(profile.state) / "umber", std::string("state/umber")}}) {
        for (auto &rel : smallFiles(root, label, skipped)) {
            const auto source = root / fs::path(rel).lexically_relative(label);
            if (auto copied = copySmallFile(source, stage / rel); !copied) {
                // A settings file can be replaced or removed while the player runs.
                skipped.push_back(rel);
                continue;
            }
            rels.push_back(std::move(rel));
        }
    }

    Created created;
    created.writersHeld = snapshot->writersHeld;
    created.containsSignIns = countOf(stage / libraryFile,
        "SELECT COUNT(*) FROM app_settings WHERE value <> '' AND (key IN ('listenbrainz.token', 'lastfm.sessionKey', "
        "'lastfm.sharedSecret') OR key LIKE 'scrobble.destination.%token%')") > 0;
    Json files = Json::array();
    for (const auto &rel : rels) {
        const auto entry = describe(stage, rel);
        if (!entry) return Failure(entry.error());
        created.bytes += entry->size;
        files.push_back(Json{{"path", entry->rel}, {"size", static_cast<std::int64_t>(entry->size)}, {"sha256", entry->sha256}});
    }
    Json missing = Json::array();
    for (const auto &name : notIncluded()) missing.push_back(name);
    Json left = Json::array();
    for (const auto &rel : skipped) left.push_back(rel);
    const Json manifest{
        {"schema", std::string(schemaName)},
        {"created_at", nowUtc("%Y-%m-%dT%H:%M:%SZ")},
        {"version", std::string(muzaiten::buildVersion)},
        {"contains_sign_ins", created.containsSignIns},
        {"not_included", std::move(missing)},
        {"skipped_files", std::move(left)},
        {"files", std::move(files)},
    };
    if (auto written = nj::atomicWriteFile(stage / manifestName, nj::dumpJson(manifest, 2), 0600); !written)
        return Failure(written.error());
    if (auto synced = syncTree(stage); !synced) return Failure(synced.error());

    const auto base = "muzaiten-backup-" + nowUtc("%Y%m%d-%H%M%S");
    for (int attempt = 1; attempt < 100; ++attempt) {
        const auto name = home / (attempt == 1 ? base : std::format("{}-{}", base, attempt));
        if (renameNew(stage, name)) {
            cleanup.dismiss();
            created.folder = name;
            if (auto synced = nj::fsyncDir(home); !synced) return Failure(synced.error());
            return created;
        }
        if (errno != EEXIST) return Failure("cannot give the finished backup its name");
    }
    return Failure("cannot find a free name for the backup");
}

std::expected<Json, std::string> verify(const fs::path &folder)
{
    const auto text = nj::readFileText(folder / manifestName, manifestLimit);
    if (!text) return Failure("the folder holds no finished backup");
    auto manifest = nj::parseJsonObject(*text);
    if (!manifest) return Failure("the backup manifest cannot be read");
    const auto entries = entriesOf(*manifest);
    if (!entries) return Failure(entries.error());
    bool library = false;
    for (const auto &expected : *entries) {
        const auto actual = describe(folder, expected.rel);
        if (!actual) return Failure(actual.error());
        if (actual->size != expected.size || actual->sha256 != expected.sha256)
            return Failure(std::format("{} differs from the backup manifest", expected.rel));
        library = library || expected.rel == libraryFile;
        if (!expected.rel.ends_with(".sqlite")) continue;
        if (auto intact = StoreSnapshot::check(folder / expected.rel); !intact) return Failure(intact.error());
    }
    if (!library) return Failure("the backup holds no library");
    return *manifest;
}

std::expected<Restored, std::string> restore(const fs::path &folder, const AppPaths::Profile &profile)
{
    const auto manifest = verify(folder);
    if (!manifest) return Failure(manifest.error());
    auto entries = *entriesOf(*manifest);
    // The library goes last. Until it is there the profile has no library to open.
    std::ranges::stable_partition(entries, [](const Entry &entry) { return entry.rel != libraryFile; });

    std::error_code ec;
    for (const auto &area : {profile.data, profile.state, profile.config}) {
        if (auto made = nj::ensurePrivateDir(area); !made) return Failure(made.error());
    }
    if (fs::exists(fs::path(profile.data) / "generations", ec))
        return Failure("this profile already uses Core storage. Restore into an empty profile");

    std::vector<fs::path> stages;
    const auto cleanup = nj::makeScopeGuard([&stages] {
        std::error_code ignored;
        for (const auto &path : stages) fs::remove(path, ignored);
    });
    struct Placement {
        fs::path stage;
        fs::path target;
        bool present = false;
    };
    std::vector<Placement> placements;
    Restored result;
    result.createdAt = nj::getString(*manifest, "created_at");
    result.files = entries.size();
    for (const auto &entry : entries) {
        const auto target = placeFor(profile, entry.rel);
        if (auto made = nj::ensureDir(target.parent_path(), 0700); !made) return Failure(made.error());
        const auto staged = target.parent_path() / (".restore-" + target.filename().string());
        fs::remove(staged, ec);
        stages.push_back(staged);
        if (!fs::copy_file(folder / entry.rel, staged, ec) || ec)
            return Failure(std::format("cannot copy {}", entry.rel));
        fs::permissions(staged, fs::perms::owner_read | fs::perms::owner_write, ec);
        auto expected = entry;
        if (entry.rel == libraryFile) {
            auto db = openClosedCopy(staged, false);
            if (!db) return Failure(db.error());
            auto statement = db->prepare("INSERT INTO app_settings(key, value, updated_at) "
                                         "VALUES('scrobble.offline', 'true', ?1) "
                                         "ON CONFLICT(key) DO UPDATE SET value = 'true', updated_at = ?1");
            if (!statement || !statement->bind(1, std::string_view(result.createdAt)) || !statement->exec())
                return Failure("cannot switch off sending listens in the restored library");
            statement = nj::SqliteStmt();
            db->close();
            const auto changed = describe(staged.parent_path(), staged.filename().string());
            if (!changed) return Failure(changed.error());
            expected.sha256 = changed->sha256;
        }
        if (entry.rel == historyFile)
            result.waitingListens = countOf(staged, "SELECT COUNT(DISTINCT listen_id) FROM listen_deliveries WHERE sent = 0");
        const Descriptor written(::open(staged.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (written.get() < 0 || ::fsync(written.get()) != 0) return Failure(std::format("cannot sync {}", entry.rel));

        bool present = false;
        if (fs::exists(fs::symlink_status(target, ec))) {
            const auto existing = describe(target.parent_path(), target.filename().string());
            if (!existing || existing->sha256 != expected.sha256)
                return Failure(std::format("{} exists. Set the current files aside or restore into an empty profile", target.string()));
            present = true;
        }
        for (const auto *suffix : {"-wal", "-shm", "-journal"}) {
            if (entry.rel.ends_with(".sqlite") && fs::exists(target.string() + suffix, ec))
                return Failure(std::format("{}{} exists. Close the player that uses this profile", target.string(), suffix));
        }
        placements.push_back({staged, target, present});
    }
    for (const auto &placement : placements) {
        if (placement.present) continue;
        if (!renameNew(placement.stage, placement.target))
            return Failure(std::format("{} could not be put in place. Run the restore again", placement.target.string()));
        if (auto synced = nj::fsyncDir(placement.target.parent_path()); !synced) return Failure(synced.error());
    }
    return result;
}

} // namespace ProfileBackup
