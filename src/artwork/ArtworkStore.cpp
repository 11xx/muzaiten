#include "artwork/ArtworkStore.h"

#include <sqlite3.h>
#include <taglib/fileref.h>
#include <taglib/tlist.h>
#include <taglib/tvariant.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::artwork {
namespace {

constexpr std::int64_t kThirtyDaysSeconds = 30LL * 24 * 60 * 60;

struct StmtGuard {
    sqlite3_stmt *stmt = nullptr;
    StmtGuard() = default;
    ~StmtGuard() { if (stmt != nullptr) sqlite3_finalize(stmt); }
    StmtGuard(const StmtGuard &) = delete;
    StmtGuard &operator=(const StmtGuard &) = delete;
};

std::int64_t nowEpochSeconds() noexcept
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::int64_t nowEpochMillis() noexcept
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::int64_t statMtimeNs(const struct stat &st) noexcept
{
    return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1'000'000'000LL
        + static_cast<std::int64_t>(st.st_mtim.tv_nsec);
}

bool isValidSha256Hex(std::string_view s) noexcept
{
    if (s.size() != 64) return false;
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

std::string toLowerAscii(std::string_view s)
{
    std::string out(s);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool ensureDirMode0700(const std::string &path) noexcept
{
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) return false;
    ::chmod(path.c_str(), 0700);
    return true;
}

bool fileExistsNonEmpty(const std::string &path) noexcept
{
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

std::vector<std::uint8_t> readRegularFileBytes(const std::string &path, std::uint64_t maxBytes)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0
        || static_cast<std::uint64_t>(st.st_size) > maxBytes) {
        ::close(fd);
        return {};
    }
    const std::size_t expected = static_cast<std::size_t>(st.st_size);
    std::vector<std::uint8_t> out(expected);
    std::size_t offset = 0;
    while (offset < expected) {
        const ssize_t n = ::read(fd, out.data() + offset, expected - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return {};
        }
        if (n == 0) break;
        offset += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(offset);
    return out;
}

bool writeAllFd(int fd, std::span<const std::uint8_t> data) noexcept
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

VolumeSpace queryVolumeSpacePosix(const std::string &path) noexcept
{
    struct statvfs vfs{};
    if (::statvfs(path.c_str(), &vfs) != 0) return {};
    const std::uint64_t frsize = vfs.f_frsize > 0 ? vfs.f_frsize : vfs.f_bsize;
    const std::uint64_t avail = static_cast<std::uint64_t>(vfs.f_bavail) * frsize;
    const std::uint64_t total = static_cast<std::uint64_t>(vfs.f_blocks) * frsize;
    const auto capI64 = [](std::uint64_t v) -> std::int64_t {
        constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        return static_cast<std::int64_t>(std::min(v, kMax));
    };
    return {capI64(avail), capI64(total)};
}

std::string stripLastExtension(std::string_view fileName)
{
    const std::size_t dot = fileName.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return std::string(fileName);
    return std::string(fileName.substr(0, dot));
}

std::string fileExtensionLower(std::string_view fileName)
{
    const std::size_t dot = fileName.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= fileName.size()) return {};
    return toLowerAscii(fileName.substr(dot + 1));
}

// Normalizes an art filename stem: strips bracketed tags, lowercases ASCII,
// replaces non-alphanumeric separators with single spaces.
std::string normalizedArtName(std::string_view fileName, bool stripExt = true)
{
    std::string stem = stripExt ? stripLastExtension(fileName) : std::string(fileName);
    // Remove bracketed/parenthesized segments like [front] or (scan).
    std::string noBrackets;
    noBrackets.reserve(stem.size());
    int parenDepth = 0;
    int bracketDepth = 0;
    for (char c : stem) {
        if (c == '(') { ++parenDepth; continue; }
        if (c == ')' && parenDepth > 0) { --parenDepth; continue; }
        if (c == '[') { ++bracketDepth; continue; }
        if (c == ']' && bracketDepth > 0) { --bracketDepth; continue; }
        if (parenDepth == 0 && bracketDepth == 0) noBrackets.push_back(c);
    }

    std::string out;
    out.reserve(noBrackets.size());
    bool lastWasSpace = true;
    for (unsigned char uc : noBrackets) {
        if (uc >= 'A' && uc <= 'Z') {
            out.push_back(static_cast<char>(uc - 'A' + 'a'));
            lastWasSpace = false;
        } else if ((uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9') || uc >= 0x80) {
            out.push_back(static_cast<char>(uc));
            lastWasSpace = false;
        } else {
            if (!lastWasSpace) {
                out.push_back(' ');
                lastWasSpace = true;
            }
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

int artCandidateScore(std::string_view fileName, std::string_view albumHint)
{
    const std::string name = normalizedArtName(fileName, true);
    if (name.empty()) return 0;

    int score = 30;
    if (name == "cover" || name == "folder" || name == "front") {
        score = 100;
    } else if (name.starts_with("cover") || name.starts_with("front")) {
        score = 90;
    } else if (name.find("cover") != std::string::npos
               || name.find("front") != std::string::npos
               || name.find("folder") != std::string::npos
               || name.find("album") != std::string::npos
               || name.find("artwork") != std::string::npos) {
        score = 75;
    }
    if (!albumHint.empty()
        && (name == albumHint || name.find(albumHint) != std::string::npos
            || albumHint.find(name) != std::string::npos)) {
        score += 20;
    }
    if (name.find("back") != std::string::npos
        || name.find("booklet") != std::string::npos
        || name.find("obi") != std::string::npos
        || name.find("insert") != std::string::npos
        || name.find("scan") != std::string::npos) {
        score -= 25;
    }
    return std::max(1, score);
}

bool isLikelyArtSubdirName(std::string_view dirName)
{
    const std::string name = normalizedArtName(dirName, false);
    return name == "cover" || name == "covers"
        || name == "art" || name == "artwork"
        || name == "scan" || name == "scans"
        || name == "image" || name == "images"
        || name == "booklet" || name == "booklets"
        || name.starts_with("cover ") || name.starts_with("covers ");
}

std::string joinPath(const std::string &dir, std::string_view child)
{
    if (dir.empty()) return std::string(child);
    if (dir.back() == '/') return dir + std::string(child);
    return dir + "/" + std::string(child);
}

std::string bestImageInDir(const std::string &dirPath, std::string_view albumHint)
{
    DIR *d = ::opendir(dirPath.c_str());
    if (!d) return {};

    std::vector<std::string> names;
    while (struct dirent *ent = ::readdir(d)) {
        const std::string_view n(ent->d_name);
        if (n == "." || n == "..") continue;
        if (!isSupportedImageExtension(fileExtensionLower(n))) continue;
        names.emplace_back(n);
    }
    ::closedir(d);

    std::sort(names.begin(), names.end());

    std::string bestPath;
    int bestScore = 0;
    for (const std::string &name : names) {
        const std::string full = joinPath(dirPath, name);
        struct stat st{};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || ::access(full.c_str(), R_OK) != 0) {
            continue;
        }
        const int score = artCandidateScore(name, albumHint);
        if (score > bestScore) {
            bestScore = score;
            bestPath = full;
        }
    }
    return bestScore > 0 ? bestPath : std::string{};
}

// Probes `dirPath` on disk for folder art AND returns the `subdirsDigest`
// encoding all likely art subdirectories and their mtime_ns.
std::pair<std::string, std::string> probeFolderArtOnDisk(const std::string &dirPath)
{
    static constexpr std::array<std::string_view, 20> kPriorityCandidates = {
        "cover.jpg",   "Cover.jpg",   "cover.jpeg",  "Cover.jpeg",
        "cover.png",   "Cover.png",   "folder.jpg",  "Folder.jpg",
        "folder.png",  "Folder.png",  "front.jpg",   "Front.jpg",
        "front.jpeg",  "Front.jpeg",  "front.png",   "Front.png",
        "album.jpg",   "Album.jpg",   "artwork.jpg", "Artwork.jpg",
    };

    // Always inspect art subdirs to build subdirsDigest for reliable invalidation.
    std::vector<std::pair<std::string, std::int64_t>> artSubdirs;
    DIR *d = ::opendir(dirPath.c_str());
    if (d) {
        std::vector<std::string> subNames;
        while (struct dirent *ent = ::readdir(d)) {
            const std::string_view n(ent->d_name);
            if (n == "." || n == "..") continue;
            if (isLikelyArtSubdirName(n)) {
                subNames.emplace_back(n);
            }
        }
        ::closedir(d);
        std::sort(subNames.begin(), subNames.end());
        for (const std::string &name : subNames) {
            const std::string subPath = joinPath(dirPath, name);
            struct stat st{};
            if (::lstat(subPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && ::access(subPath.c_str(), R_OK | X_OK) == 0) {
                artSubdirs.emplace_back(name, statMtimeNs(st));
            }
        }
    }

    std::string subdirsDigest;
    for (const auto &[name, mtimeNs] : artSubdirs) {
        subdirsDigest += name;
        subdirsDigest.push_back('=');
        subdirsDigest += std::to_string(mtimeNs);
        subdirsDigest.push_back(';');
    }

    // 1. Priority filenames directly inside dirPath.
    for (std::string_view cand : kPriorityCandidates) {
        const std::string full = joinPath(dirPath, cand);
        struct stat st{};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(full.c_str(), R_OK) == 0) {
            return {full, std::move(subdirsDigest)};
        }
    }

    // 2. Best scored image directly in dirPath.
    const std::string dirBase = std::filesystem::path(dirPath).filename().string();
    const std::string albumHint = normalizedArtName(dirBase, false);
    if (std::string direct = bestImageInDir(dirPath, albumHint); !direct.empty()) {
        return {std::move(direct), std::move(subdirsDigest)};
    }

    // 3. Best scored image inside likely art subdirectories.
    for (const auto &[name, mtimeNs] : artSubdirs) {
        (void)mtimeNs;
        const std::string subPath = joinPath(dirPath, name);
        if (std::string nested = bestImageInDir(subPath, albumHint); !nested.empty()) {
            return {std::move(nested), std::move(subdirsDigest)};
        }
    }

    return {{}, std::move(subdirsDigest)};
}

// Verifies cached `subdirsDigest` (`name=mtime_ns;...`) against live `lstat()`
// without running `opendir(dirPath)` when `dir_mtime_ns` already matched!
bool verifySubdirsDigestLive(const std::string &dirPath, const std::string &subdirsDigest)
{
    if (subdirsDigest.empty()) return true;
    std::size_t pos = 0;
    while (pos < subdirsDigest.size()) {
        const std::size_t semi = subdirsDigest.find(';', pos);
        const std::size_t end = (semi == std::string::npos) ? subdirsDigest.size() : semi;
        const std::string_view token(subdirsDigest.data() + pos, end - pos);
        pos = (semi == std::string::npos) ? subdirsDigest.size() : semi + 1;
        if (token.empty()) continue;

        const std::size_t eq = token.rfind('=');
        if (eq == std::string_view::npos) return false;
        const std::string_view name = token.substr(0, eq);
        const std::string_view mtimeStr = token.substr(eq + 1);
        std::int64_t expectedMtime = 0;
        try {
            expectedMtime = std::stoll(std::string(mtimeStr));
        } catch (...) {
            return false;
        }
        const std::string subPath = joinPath(dirPath, name);
        struct stat st{};
        if (::lstat(subPath.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
        if (statMtimeNs(st) != expectedMtime) return false;
    }
    return true;
}

std::vector<std::uint8_t> extractEmbeddedPictureBytes(const std::string &filePath)
{
    if (filePath.empty()) return {};
    TagLib::FileRef file(filePath.c_str(), false);
    if (file.isNull()) return {};
    const auto pictures = file.complexProperties("PICTURE");
    if (pictures.isEmpty()) return {};
    const TagLib::VariantMap picture = pictures.front();
    const TagLib::ByteVector data = picture.value("data").value<TagLib::ByteVector>();
    if (data.isEmpty() || static_cast<std::uint64_t>(data.size()) > kMaxEncodedFileBytes) return {};
    std::vector<std::uint8_t> out(data.size());
    std::memcpy(out.data(), data.data(), data.size());
    return out;
}

std::vector<int> targetTiersFor(int requestedTier)
{
    std::vector<int> tiers;
    for (int t : ArtworkSizing::kCanonicalTiers) {
        if (t <= requestedTier) tiers.push_back(t);
    }
    if (std::find(tiers.begin(), tiers.end(), requestedTier) == tiers.end()) {
        tiers.push_back(requestedTier);
    }
    return tiers;
}

std::string renditionRelPath(const std::string &contentId, int tier, RenditionFormat fmt)
{
    const std::string ext = (fmt == RenditionFormat::Png) ? ".png" : ".jpg";
    return contentId.substr(0, 2) + "/" + contentId + "-" + std::to_string(tier) + ext;
}

} // namespace

ArtworkStore::ArtworkStore(StoreConfig config)
    : config_(std::move(config))
    , cacheDir_(config_.cacheDir)
    , storeDir_(joinPath(cacheDir_, "artwork-v2"))
    , dbPath_(joinPath(cacheDir_, "artwork-v2.sqlite"))
    , fixedBudgetBytes_(config_.fixedBudgetBytes > 0
                            ? std::max(config_.fixedBudgetBytes, config_.minFixedBudgetBytes)
                            : 0)
    , localAlbumCount_(std::max<std::int64_t>(0, config_.localAlbumCount))
    , gridTier_(ArtworkSizing::canonicalTier(config_.gridTier, false))
{
    initializeDb();

    int numThreads = config_.workerThreads;
    if (numThreads <= 0) {
        const unsigned int hw = std::thread::hardware_concurrency();
        numThreads = std::clamp(static_cast<int>(hw / 2U), 2, 4);
    }
    workers_.reserve(static_cast<std::size_t>(numThreads));
    for (int i = 0; i < numThreads; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }

    if (config_.runLegacyCleanup) {
        scheduleMaintenanceJob(JobKind::LegacyCleanup);
    }
    if (config_.runStartupSweep) {
        scheduleMaintenanceJob(JobKind::StartupSweep);
    }
}

ArtworkStore::~ArtworkStore()
{
    shutdown();
}

void ArtworkStore::initializeDb()
{
    std::scoped_lock lock(dbMutex_);
    if (cacheDir_.empty()) return;
    if (!ensureDirMode0700(cacheDir_) || !ensureDirMode0700(storeDir_)) return;
    openDbLocked();
}

bool ArtworkStore::openDbLocked()
{
    if (db_ != nullptr) return persistent_;

    // Pre-create DB file with 0600 permissions so SQLite sidecars inherit them.
    const int created = ::open(dbPath_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (created >= 0) ::close(created);

    const int rc = sqlite3_open_v2(
        dbPath_.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK || db_ == nullptr) {
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        persistent_ = false;
        return false;
    }

    auto execSql = [&](const char *sql) -> bool {
        char *err = nullptr;
        const int r = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
        if (err != nullptr) sqlite3_free(err);
        return r == SQLITE_OK;
    };

    int currentVersion = 0;
    {
        StmtGuard st;
        if (sqlite3_prepare_v2(db_, "PRAGMA user_version;", -1, &st.stmt, nullptr) == SQLITE_OK
            && sqlite3_step(st.stmt) == SQLITE_ROW) {
            currentVersion = sqlite3_column_int(st.stmt, 0);
        }
    }

    const bool ok =
        execSql("PRAGMA busy_timeout=50;")
        && execSql("PRAGMA journal_mode=WAL;")
        && execSql("PRAGMA synchronous=NORMAL;")
        && execSql("PRAGMA journal_size_limit=8388608;")
        && execSql(
            "CREATE TABLE IF NOT EXISTS source_alias ("
            "  source_key TEXT PRIMARY KEY,"
            "  mtime_ns INTEGER NOT NULL,"
            "  file_size INTEGER NOT NULL,"
            "  content_id TEXT NOT NULL,"
            "  updated_at INTEGER NOT NULL"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS folder_probe ("
            "  dir_path TEXT PRIMARY KEY,"
            "  dir_mtime_ns INTEGER NOT NULL,"
            "  subdirs_digest TEXT NOT NULL,"
            "  resolved_path TEXT NOT NULL,"
            "  updated_at INTEGER NOT NULL"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS ext_ref_alias ("
            "  extension_id TEXT NOT NULL,"
            "  connection_id TEXT NOT NULL,"
            "  artwork_ref TEXT NOT NULL,"
            "  content_id TEXT NOT NULL,"
            "  updated_at INTEGER NOT NULL,"
            "  PRIMARY KEY (extension_id, connection_id, artwork_ref)"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS ext_subject_alias ("
            "  extension_id TEXT NOT NULL,"
            "  connection_id TEXT NOT NULL,"
            "  subject_uri TEXT NOT NULL,"
            "  content_id TEXT NOT NULL,"
            "  source_ref TEXT NOT NULL DEFAULT '',"
            "  provisional INTEGER NOT NULL DEFAULT 0,"
            "  updated_at INTEGER NOT NULL,"
            "  PRIMARY KEY (extension_id, connection_id, subject_uri)"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS renditions ("
            "  content_id TEXT NOT NULL,"
            "  tier INTEGER NOT NULL,"
            "  format INTEGER NOT NULL,"
            "  rel_path TEXT NOT NULL,"
            "  bytes INTEGER NOT NULL,"
            "  opaque INTEGER NOT NULL,"
            "  avg_rgb INTEGER NOT NULL,"
            "  last_access INTEGER NOT NULL,"
            "  last_delivered_ext INTEGER NOT NULL DEFAULT 0,"
            "  PRIMARY KEY (content_id, tier)"
            ");")
        && execSql("CREATE INDEX IF NOT EXISTS idx_renditions_last_access "
                   "ON renditions(last_access, content_id, tier);")
        && (currentVersion >= 2 || execSql("PRAGMA user_version=2;"));

    if (!ok) {
        sqlite3_close(db_);
        db_ = nullptr;
        persistent_ = false;
        return false;
    }

    persistent_ = true;
    reloadPoolTotalsLocked();
    return true;
}

void ArtworkStore::reloadPoolTotalsLocked()
{
    poolBytes_ = 0;
    entryCount_ = 0;
    if (!persistent_ || db_ == nullptr) return;

    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT COUNT(*), COALESCE(SUM(bytes), 0), COALESCE(MAX(last_access), 0) FROM renditions",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st.stmt) == SQLITE_ROW) {
            entryCount_ = sqlite3_column_int64(st.stmt, 0);
            poolBytes_ = sqlite3_column_int64(st.stmt, 1);
            lastAccessCounter_ = std::max<std::int64_t>(lastAccessCounter_, sqlite3_column_int64(st.stmt, 2));
        }
    }
}

std::int64_t ArtworkStore::recentExtensionBytesLocked(std::int64_t nowSec) const
{
    if (!persistent_ || db_ == nullptr) return 0;
    const std::int64_t cutoff = nowSec - kThirtyDaysSeconds;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT COALESCE(SUM(bytes), 0) FROM renditions WHERE last_delivered_ext >= ?1 AND last_delivered_ext > 0",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_int64(st.stmt, 1, cutoff);
    if (sqlite3_step(st.stmt) == SQLITE_ROW) {
        return sqlite3_column_int64(st.stmt, 0);
    }
    return 0;
}

std::int64_t ArtworkStore::nextAccessLocked()
{
    const std::int64_t nowMs = nowEpochMillis();
    lastAccessCounter_ = std::max(lastAccessCounter_ + 1, nowMs);
    return lastAccessCounter_;
}

ArtworkSizing::PoolBudgetResult ArtworkStore::computeBudgetLocked(std::int64_t nowSec) const
{
    VolumeSpace space;
    if (config_.volumeSpaceProvider) {
        space = config_.volumeSpaceProvider(storeDir_);
    } else {
        space = queryVolumeSpacePosix(storeDir_);
    }

    ArtworkSizing::PoolBudgetInputs in;
    in.localAlbumCount = localAlbumCount_;
    in.gridTier = gridTier_;
    in.recentExtensionBytes30d = recentExtensionBytesLocked(nowSec);
    in.poolBytes = poolBytes_;
    in.volumeFreeBytes = space.freeBytes;
    in.volumeTotalBytes = space.totalBytes;
    in.fixedBudgetBytes = fixedBudgetBytes_;
    in.autoFloorBytes = config_.autoFloorBytes;
    in.minFixedBudgetBytes = config_.minFixedBudgetBytes;
    in.minFreeReserveBytes = config_.minFreeReserveBytes;
    return ArtworkSizing::computePoolBudget(in);
}

StoreStatus ArtworkStore::buildStatusLocked() const
{
    const auto budget = computeBudgetLocked(nowEpochSeconds());
    std::int64_t dbBytes = 0;
    struct stat st{};
    if (::stat(dbPath_.c_str(), &st) == 0) dbBytes += st.st_size;
    const std::string walPath = dbPath_ + "-wal";
    if (::stat(walPath.c_str(), &st) == 0) dbBytes += st.st_size;

    StoreStatus out;
    out.persistent = persistent_;
    out.isFixedBudget = budget.isFixed;
    out.effectiveBudgetBytes = budget.effectiveBudgetBytes;
    out.usedBytes = poolBytes_;
    out.diskBytes = poolBytes_ + dbBytes;
    out.entryCount = entryCount_;
    out.autoCeilingBytes = budget.autoCeilingBytes;
    out.fixedBudgetBytes = budget.fixedBudgetBytes;
    out.localAlbumCount = localAlbumCount_;
    out.gridTier = gridTier_;
    out.limitedByFreeSpace = budget.limitedByFreeSpace;
    return out;
}

void ArtworkStore::evictIfOverBudgetLocked(const std::string &protectedContentId)
{
    if (!persistent_ || db_ == nullptr) return;
    const auto budget = computeBudgetLocked(nowEpochSeconds());
    if (poolBytes_ <= budget.effectiveBudgetBytes) return;

    const std::int64_t targetBytes = (budget.effectiveBudgetBytes * 90LL) / 100LL;
    std::int64_t remainingBytes = poolBytes_;
    std::vector<std::tuple<std::string, int, std::string, std::int64_t>> victims;

    {
        StmtGuard st;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT content_id, tier, rel_path, bytes FROM renditions "
                "ORDER BY last_access ASC, content_id ASC, tier ASC",
                -1, &st.stmt, nullptr) != SQLITE_OK) {
            return;
        }
        while (remainingBytes > targetBytes && sqlite3_step(st.stmt) == SQLITE_ROW) {
            const char *cidPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 0));
            const int tier = sqlite3_column_int(st.stmt, 1);
            const char *relPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
            const std::int64_t bytes = sqlite3_column_int64(st.stmt, 3);
            std::string cid = cidPtr ? cidPtr : "";
            std::string rel = relPtr ? relPtr : "";
            if (!protectedContentId.empty() && cid == protectedContentId) continue;
            victims.emplace_back(std::move(cid), tier, std::move(rel), bytes);
            remainingBytes -= bytes;
        }
    }

    if (victims.empty()) return;

    // Unlink files on disk first, then delete index rows in a transaction.
    for (const auto &[cid, tier, rel, bytes] : victims) {
        (void)cid;
        (void)tier;
        (void)bytes;
        if (!rel.empty()) {
            ::unlink(joinPath(storeDir_, rel).c_str());
        }
    }

    char *err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return;
    }
    StmtGuard del;
    if (sqlite3_prepare_v2(db_, "DELETE FROM renditions WHERE content_id = ?1 AND tier = ?2", -1, &del.stmt, nullptr)
        == SQLITE_OK) {
        std::uint64_t evictedNow = 0;
        for (const auto &[cid, tier, rel, bytes] : victims) {
            (void)rel;
            sqlite3_reset(del.stmt);
            sqlite3_bind_text(del.stmt, 1, cid.c_str(), static_cast<int>(cid.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(del.stmt, 2, tier);
            if (sqlite3_step(del.stmt) == SQLITE_DONE) {
                poolBytes_ = std::max<std::int64_t>(0, poolBytes_ - bytes);
                entryCount_ = std::max<std::int64_t>(0, entryCount_ - 1);
                ++evictedNow;
            }
        }
        if (evictedNow > 0) {
            std::scoped_lock slock(statsMutex_);
            stats_.evictionCount += evictedNow;
        }
    }
    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
}

std::optional<ArtworkStore::RenditionRow> ArtworkStore::findRenditionLocked(
    const std::string &contentId, int tier) const
{
    if (!persistent_ || db_ == nullptr || contentId.empty()) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT format, rel_path, bytes, opaque, avg_rgb FROM renditions "
            "WHERE content_id = ?1 AND tier = ?2",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(st.stmt, 2, tier);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    RenditionRow row;
    row.contentId = contentId;
    row.tier = tier;
    row.format = (sqlite3_column_int(st.stmt, 0) == 1) ? RenditionFormat::Png : RenditionFormat::Jpeg;
    const char *rel = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
    row.relPath = rel ? rel : "";
    row.bytes = sqlite3_column_int64(st.stmt, 2);
    row.opaque = sqlite3_column_int(st.stmt, 3) != 0;
    row.avgRgb = static_cast<std::uint32_t>(sqlite3_column_int64(st.stmt, 4));
    return row;
}

int ArtworkStore::maxAvailableTierLocked(const std::string &contentId) const
{
    if (!persistent_ || db_ == nullptr || contentId.empty()) return 0;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT tier, rel_path FROM renditions WHERE content_id = ?1 ORDER BY tier DESC",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(st.stmt, 1, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(st.stmt) == SQLITE_ROW) {
        const int tier = sqlite3_column_int(st.stmt, 0);
        const char *relPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
        if (relPtr != nullptr && relPtr[0] != '\0'
            && fileExistsNonEmpty(joinPath(storeDir_, relPtr))) {
            return tier;
        }
    }
    return 0;
}

std::vector<int> ArtworkStore::missingCanonicalTiersLocked(const std::string &contentId, int requestedTier) const
{
    const auto targets = targetTiersFor(requestedTier);
    std::vector<int> missing;
    for (int t : targets) {
        auto row = findRenditionLocked(contentId, t);
        if (!row || !fileExistsNonEmpty(joinPath(storeDir_, row->relPath))) {
            missing.push_back(t);
        }
    }
    return missing;
}

void ArtworkStore::touchRenditionLocked(const std::string &contentId, int tier,
                                        bool isExtensionDelivery, std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr) return;
    const std::int64_t access = nextAccessLocked();
    StmtGuard st;
    if (isExtensionDelivery) {
        if (sqlite3_prepare_v2(
                db_,
                "UPDATE renditions SET last_access = ?1, last_delivered_ext = ?2 "
                "WHERE content_id = ?3 AND tier = ?4",
                -1, &st.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st.stmt, 1, access);
            sqlite3_bind_int64(st.stmt, 2, nowSec);
            sqlite3_bind_text(st.stmt, 3, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(st.stmt, 4, tier);
            sqlite3_step(st.stmt);
        }
    } else {
        if (sqlite3_prepare_v2(
                db_,
                "UPDATE renditions SET last_access = ?1 WHERE content_id = ?2 AND tier = ?3",
                -1, &st.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st.stmt, 1, access);
            sqlite3_bind_text(st.stmt, 2, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(st.stmt, 3, tier);
            sqlite3_step(st.stmt);
        }
    }
}

void ArtworkStore::upsertRenditionsLocked(const std::string &contentId,
                                          const std::vector<EncodedRendition> &emitted,
                                          const std::vector<std::string> &relPaths,
                                          bool isExtensionDelivery,
                                          std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr || emitted.empty()) return;

    char *err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return;
    }

    StmtGuard ins;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO renditions "
            "(content_id, tier, format, rel_path, bytes, opaque, avg_rgb, last_access, last_delivered_ext) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) "
            "ON CONFLICT(content_id, tier) DO UPDATE SET "
            "  format = excluded.format,"
            "  rel_path = excluded.rel_path,"
            "  bytes = excluded.bytes,"
            "  opaque = excluded.opaque,"
            "  avg_rgb = excluded.avg_rgb,"
            "  last_access = excluded.last_access,"
            "  last_delivered_ext = MAX(renditions.last_delivered_ext, excluded.last_delivered_ext)",
            -1, &ins.stmt, nullptr) == SQLITE_OK) {
        for (std::size_t i = 0; i < emitted.size(); ++i) {
            const auto &r = emitted[i];
            const std::string &rel = relPaths[i];
            const auto existing = findRenditionLocked(contentId, r.tier);
            const std::int64_t newBytes = static_cast<std::int64_t>(r.bytes.size());
            const std::int64_t access = nextAccessLocked();

            sqlite3_reset(ins.stmt);
            sqlite3_bind_text(ins.stmt, 1, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(ins.stmt, 2, r.tier);
            sqlite3_bind_int(ins.stmt, 3, r.format == RenditionFormat::Png ? 1 : 0);
            sqlite3_bind_text(ins.stmt, 4, rel.c_str(), static_cast<int>(rel.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(ins.stmt, 5, newBytes);
            sqlite3_bind_int(ins.stmt, 6, r.opaque ? 1 : 0);
            sqlite3_bind_int64(ins.stmt, 7, static_cast<std::int64_t>(r.avgRgb));
            sqlite3_bind_int64(ins.stmt, 8, access);
            sqlite3_bind_int64(ins.stmt, 9, isExtensionDelivery ? nowSec : 0);

            if (sqlite3_step(ins.stmt) == SQLITE_DONE) {
                if (existing) {
                    poolBytes_ += (newBytes - existing->bytes);
                } else {
                    poolBytes_ += newBytes;
                    entryCount_ += 1;
                }
            }
        }
    }

    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
}

std::optional<ArtworkStore::SourceAliasRow> ArtworkStore::lookupSourceAliasLocked(
    const std::string &sourceKey) const
{
    if (!persistent_ || db_ == nullptr) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT mtime_ns, file_size, content_id FROM source_alias WHERE source_key = ?1",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, sourceKey.c_str(), static_cast<int>(sourceKey.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    SourceAliasRow row;
    row.mtimeNs = sqlite3_column_int64(st.stmt, 0);
    row.fileSize = sqlite3_column_int64(st.stmt, 1);
    const char *cid = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
    row.contentId = cid ? cid : "";
    return row;
}

void ArtworkStore::upsertSourceAliasLocked(const std::string &sourceKey, std::int64_t mtimeNs,
                                           std::int64_t fileSize, const std::string &contentId,
                                           std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr) return;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO source_alias (source_key, mtime_ns, file_size, content_id, updated_at) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(source_key) DO UPDATE SET "
            "  mtime_ns = excluded.mtime_ns,"
            "  file_size = excluded.file_size,"
            "  content_id = excluded.content_id,"
            "  updated_at = excluded.updated_at",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st.stmt, 1, sourceKey.c_str(), static_cast<int>(sourceKey.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 2, mtimeNs);
        sqlite3_bind_int64(st.stmt, 3, fileSize);
        sqlite3_bind_text(st.stmt, 4, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 5, nowSec);
        sqlite3_step(st.stmt);
    }
}

std::optional<ArtworkStore::FolderProbeRow> ArtworkStore::lookupFolderProbeLocked(
    const std::string &dirPath) const
{
    if (!persistent_ || db_ == nullptr) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT dir_mtime_ns, subdirs_digest, resolved_path FROM folder_probe WHERE dir_path = ?1",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, dirPath.c_str(), static_cast<int>(dirPath.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    FolderProbeRow row;
    row.dirMtimeNs = sqlite3_column_int64(st.stmt, 0);
    const char *dig = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
    const char *res = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
    row.subdirsDigest = dig ? dig : "";
    row.resolvedPath = res ? res : "";
    return row;
}

void ArtworkStore::upsertFolderProbeLocked(const std::string &dirPath, std::int64_t dirMtimeNs,
                                           const std::string &subdirsDigest, const std::string &resolvedPath,
                                           std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr) return;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO folder_probe (dir_path, dir_mtime_ns, subdirs_digest, resolved_path, updated_at) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(dir_path) DO UPDATE SET "
            "  dir_mtime_ns = excluded.dir_mtime_ns,"
            "  subdirs_digest = excluded.subdirs_digest,"
            "  resolved_path = excluded.resolved_path,"
            "  updated_at = excluded.updated_at",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st.stmt, 1, dirPath.c_str(), static_cast<int>(dirPath.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 2, dirMtimeNs);
        sqlite3_bind_text(st.stmt, 3, subdirsDigest.c_str(), static_cast<int>(subdirsDigest.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 4, resolvedPath.c_str(), static_cast<int>(resolvedPath.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 5, nowSec);
        sqlite3_step(st.stmt);
    }
}

std::optional<std::string> ArtworkStore::lookupExtRefAliasLocked(
    const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef,
    bool allowConnectionFallback) const
{
    if (!persistent_ || db_ == nullptr || extensionId.empty() || artworkRef.empty()) return std::nullopt;
    {
        StmtGuard st;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT content_id FROM ext_ref_alias "
                "WHERE extension_id = ?1 AND connection_id = ?2 AND artwork_ref = ?3",
                -1, &st.stmt, nullptr) != SQLITE_OK) {
            return std::nullopt;
        }
        sqlite3_bind_text(st.stmt, 1, extensionId.c_str(), static_cast<int>(extensionId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 2, connectionId.c_str(), static_cast<int>(connectionId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 3, artworkRef.c_str(), static_cast<int>(artworkRef.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(st.stmt) == SQLITE_ROW) {
            const char *cid = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 0));
            if (cid && isValidSha256Hex(cid)) return std::string(cid);
        }
    }
    if (!allowConnectionFallback) return std::nullopt;

    // Public queue tracks carry an empty connection_id while catalogue pages cache aliases under
    // the active connection_id. Allow public lookups to reuse any cached alias for the same
    // (extension_id, artwork_ref), and allow scoped lookups to fall back to public ('') aliases
    // without crossing between two distinct non-empty connections.
    StmtGuard fb;
    const char *fallbackSql = connectionId.empty()
        ? "SELECT content_id FROM ext_ref_alias "
          "WHERE extension_id = ?1 AND artwork_ref = ?2 "
          "ORDER BY updated_at DESC LIMIT 1"
        : "SELECT content_id FROM ext_ref_alias "
          "WHERE extension_id = ?1 AND connection_id = '' AND artwork_ref = ?2 "
          "ORDER BY updated_at DESC LIMIT 1";
    if (sqlite3_prepare_v2(db_, fallbackSql, -1, &fb.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(fb.stmt, 1, extensionId.c_str(), static_cast<int>(extensionId.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(fb.stmt, 2, artworkRef.c_str(), static_cast<int>(artworkRef.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(fb.stmt) != SQLITE_ROW) return std::nullopt;
    const char *cid = reinterpret_cast<const char *>(sqlite3_column_text(fb.stmt, 0));
    if (!cid || !isValidSha256Hex(cid)) return std::nullopt;
    return std::string(cid);
}

void ArtworkStore::upsertExtRefAliasLocked(const std::string &extensionId,
                                           const std::string &connectionId,
                                           const std::string &artworkRef,
                                           const std::string &contentId,
                                           std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr || extensionId.empty() || artworkRef.empty() || contentId.empty()) return;
    if (auto existing = lookupExtRefAliasLocked(extensionId, connectionId, artworkRef,
                                                /*allowConnectionFallback=*/false)) {
        if (*existing != contentId) {
            const int existingMaxTier = maxAvailableTierLocked(*existing);
            const int candidateMaxTier = maxAvailableTierLocked(contentId);
            if (existingMaxTier > candidateMaxTier) {
                return;
            }
        }
    }
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO ext_ref_alias (extension_id, connection_id, artwork_ref, content_id, updated_at) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(extension_id, connection_id, artwork_ref) DO UPDATE SET "
            "  content_id = excluded.content_id,"
            "  updated_at = excluded.updated_at",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st.stmt, 1, extensionId.c_str(), static_cast<int>(extensionId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 2, connectionId.c_str(), static_cast<int>(connectionId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 3, artworkRef.c_str(), static_cast<int>(artworkRef.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 4, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 5, nowSec);
        sqlite3_step(st.stmt);
    }
}

std::optional<ArtworkStore::ExtSubjectAliasRow> ArtworkStore::lookupExtSubjectAliasExactLocked(
    const std::string &extensionId, const std::string &connectionId, const std::string &subjectUri) const
{
    if (!persistent_ || db_ == nullptr || extensionId.empty() || subjectUri.empty()) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT content_id, source_ref, provisional FROM ext_subject_alias "
            "WHERE extension_id = ?1 AND connection_id = ?2 AND subject_uri = ?3",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, extensionId.c_str(), static_cast<int>(extensionId.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st.stmt, 2, connectionId.c_str(), static_cast<int>(connectionId.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st.stmt, 3, subjectUri.c_str(), static_cast<int>(subjectUri.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    const char *cid = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 0));
    if (!cid || !isValidSha256Hex(cid)) return std::nullopt;
    const char *srcRef = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
    ExtSubjectAliasRow row;
    row.contentId = cid;
    row.sourceRef = srcRef ? srcRef : "";
    row.provisional = sqlite3_column_int(st.stmt, 2) != 0;
    return row;
}

void ArtworkStore::upsertExtSubjectAliasLocked(const std::string &extensionId,
                                               const std::string &connectionId,
                                               const std::string &subjectUri,
                                               const std::string &contentId,
                                               const std::string &sourceRef,
                                               bool provisional,
                                               std::int64_t nowSec)
{
    const std::string lowerContentId = toLowerAscii(contentId);
    if (!persistent_ || db_ == nullptr || extensionId.empty() || subjectUri.empty()
        || !isValidSha256Hex(lowerContentId)) {
        return;
    }

    std::string finalContentId = lowerContentId;
    std::string finalSourceRef = sourceRef;
    bool finalProvisional = provisional;

    if (const auto existing = lookupExtSubjectAliasExactLocked(extensionId, connectionId, subjectUri)) {
        if (provisional && !existing->provisional) {
            // Never overwrite a non-provisional subject alias with a provisional one.
            return;
        }
        if (!provisional && existing->provisional) {
            // Always upgrade a provisional row to the non-provisional binding.
            finalContentId = lowerContentId;
            finalSourceRef = sourceRef;
            finalProvisional = false;
        } else {
            const bool distinctNonEmptyRefs = !sourceRef.empty()
                && !existing->sourceRef.empty()
                && sourceRef != existing->sourceRef;
            if (distinctNonEmptyRefs) {
                // A distinct source ref of equal provisional class replaces the earlier binding.
                finalContentId = lowerContentId;
                finalSourceRef = sourceRef;
            } else if (existing->contentId == lowerContentId) {
                finalContentId = existing->contentId;
                finalSourceRef = !sourceRef.empty() ? sourceRef : existing->sourceRef;
            } else {
                const int existingMaxTier = maxAvailableTierLocked(existing->contentId);
                const int newMaxTier = maxAvailableTierLocked(lowerContentId);
                if (existingMaxTier > 0 && newMaxTier < existingMaxTier) {
                    finalContentId = existing->contentId;
                    if (existing->sourceRef.empty() && !sourceRef.empty()) {
                        finalSourceRef = sourceRef;
                    } else {
                        return;
                    }
                } else {
                    finalContentId = lowerContentId;
                    finalSourceRef = sourceRef;
                }
            }
        }
    }

    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO ext_subject_alias "
            "(extension_id, connection_id, subject_uri, content_id, source_ref, provisional, updated_at) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
            "ON CONFLICT(extension_id, connection_id, subject_uri) DO UPDATE SET "
            "  content_id = excluded.content_id,"
            "  source_ref = excluded.source_ref,"
            "  provisional = excluded.provisional,"
            "  updated_at = excluded.updated_at",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st.stmt, 1, extensionId.c_str(), static_cast<int>(extensionId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 2, connectionId.c_str(), static_cast<int>(connectionId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 3, subjectUri.c_str(), static_cast<int>(subjectUri.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 4, finalContentId.c_str(), static_cast<int>(finalContentId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 5, finalSourceRef.c_str(), static_cast<int>(finalSourceRef.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int(st.stmt, 6, finalProvisional ? 1 : 0);
        sqlite3_bind_int64(st.stmt, 7, nowSec);
        sqlite3_step(st.stmt);
    }
}

std::string ArtworkStore::resolveFolderArtPath(const std::string &dirPath, bool forceCheck)
{
    if (dirPath.empty()) return {};
    struct stat dirStat{};
    if (::stat(dirPath.c_str(), &dirStat) != 0 || !S_ISDIR(dirStat.st_mode)) return {};
    const std::int64_t dirMtimeNs = statMtimeNs(dirStat);

    if (!forceCheck) {
        std::optional<FolderProbeRow> cached;
        {
            std::scoped_lock lock(dbMutex_);
            cached = lookupFolderProbeLocked(dirPath);
        }
        if (cached && cached->dirMtimeNs == dirMtimeNs
            && verifySubdirsDigestLive(dirPath, cached->subdirsDigest)) {
            if (cached->resolvedPath.empty()) {
                std::scoped_lock slock(statsMutex_);
                ++stats_.folderProbeCacheHits;
                return {};
            }
            struct stat fileSt{};
            if (::stat(cached->resolvedPath.c_str(), &fileSt) == 0 && S_ISREG(fileSt.st_mode)
                && ::access(cached->resolvedPath.c_str(), R_OK) == 0) {
                std::scoped_lock slock(statsMutex_);
                ++stats_.folderProbeCacheHits;
                return cached->resolvedPath;
            }
        }
    }

    {
        std::scoped_lock slock(statsMutex_);
        ++stats_.folderProbeCount;
    }
    auto [resolvedPath, subdirsDigest] = probeFolderArtOnDisk(dirPath);
    {
        std::scoped_lock lock(dbMutex_);
        upsertFolderProbeLocked(dirPath, dirMtimeNs, subdirsDigest, resolvedPath, nowEpochSeconds());
    }
    return resolvedPath;
}

bool ArtworkStore::writeRenditionAtomic(const std::string &contentId, const EncodedRendition &rendition,
                                        std::string &relPathOut, std::string &absPathOut)
{
    if (contentId.size() < 2 || rendition.bytes.empty()) return false;
    const std::string shard = contentId.substr(0, 2);
    const std::string shardDir = joinPath(storeDir_, shard);
    if (!ensureDirMode0700(shardDir)) return false;

    relPathOut = renditionRelPath(contentId, rendition.tier, rendition.format);
    absPathOut = joinPath(storeDir_, relPathOut);

    const std::uint64_t seq = tmpSeq_.fetch_add(1, std::memory_order_relaxed);
    const std::string tmpPath = joinPath(
        shardDir, ".tmp." + contentId + "-" + std::to_string(rendition.tier) + "." + std::to_string(seq));

    const int fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const bool written = writeAllFd(fd, rendition.bytes);
    const bool closed = (::close(fd) == 0);
    if (!written || !closed) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    if (::rename(tmpPath.c_str(), absPathOut.c_str()) != 0) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

ResolveResult ArtworkStore::makeReadyResult(const RenditionRow &row, bool newlyMaterialized, bool readBytes) const
{
    ResolveResult res;
    res.status = ResolveStatus::Ready;
    res.contentId = row.contentId;
    res.tier = row.tier;
    res.width = row.tier;
    res.height = row.tier;
    res.format = row.format;
    res.opaque = row.opaque;
    res.avgRgb = row.avgRgb;
    res.path = joinPath(storeDir_, row.relPath);
    res.newlyMaterialized = newlyMaterialized;
    if (readBytes) {
        res.bytes = readRegularFileBytes(res.path, kMaxEncodedFileBytes);
    }
    return res;
}

ResolveResult ArtworkStore::materializeOrHitContent(const std::string &contentId,
                                                    std::span<const std::uint8_t> sourceBytes,
                                                    int requestedTier,
                                                    bool isExtensionDelivery,
                                                    std::uint64_t jobClearEpoch,
                                                    bool readBytes)
{
    if (!isValidSha256Hex(contentId)) {
        return {};
    }

    // 1. Check which canonical tiers (<= requestedTier) are missing.
    std::vector<int> missingTiers;
    std::optional<RenditionRow> existingRequested;
    {
        std::scoped_lock lock(dbMutex_);
        existingRequested = findRenditionLocked(contentId, requestedTier);
        if (existingRequested && !fileExistsNonEmpty(joinPath(storeDir_, existingRequested->relPath))) {
            existingRequested.reset();
        }
        missingTiers = missingCanonicalTiersLocked(contentId, requestedTier);
        if (existingRequested && missingTiers.empty()) {
            touchRenditionLocked(contentId, requestedTier, isExtensionDelivery, nowEpochSeconds());
            return makeReadyResult(*existingRequested, false, readBytes);
        }
    }

    if (sourceBytes.empty()) {
        // Cannot decode without source bytes; if requested tier exists, still serve it.
        if (existingRequested) {
            std::scoped_lock lock(dbMutex_);
            touchRenditionLocked(contentId, requestedTier, isExtensionDelivery, nowEpochSeconds());
            return makeReadyResult(*existingRequested, false, readBytes);
        }
        return {};
    }

    // 2. Single-decode source image ONCE off the DB lock.
    const RawImage decoded = decodeSourceBytes(sourceBytes, requestedTier);
    if (!decoded.valid()) return {};
    {
        std::scoped_lock slock(statsMutex_);
        ++stats_.decodeCount;
    }

    // 3. Emit every missing canonical tier (<= requestedTier).
    const std::vector<EncodedRendition> emitted = encodeTiers(decoded, missingTiers);
    if (emitted.empty()) return {};
    {
        std::scoped_lock slock(statsMutex_);
        stats_.encodeCount += emitted.size();
    }

    // 4. Write all emitted renditions atomically (tmp + rename, NO fsync).
    std::vector<EncodedRendition> written;
    std::vector<std::string> relPaths;
    std::vector<std::string> absPaths;
    written.reserve(emitted.size());
    relPaths.reserve(emitted.size());
    absPaths.reserve(emitted.size());

    for (const EncodedRendition &r : emitted) {
        std::string rel, abs;
        if (writeRenditionAtomic(contentId, r, rel, abs)) {
            written.push_back(r);
            relPaths.push_back(std::move(rel));
            absPaths.push_back(std::move(abs));
        }
    }

    // Guard against concurrent clear() invalidating this in-flight decode.
    if (clearEpoch_.load(std::memory_order_acquire) != jobClearEpoch) {
        for (const std::string &abs : absPaths) ::unlink(abs.c_str());
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        return sup;
    }

    if (written.empty()) return {};

    // 5. Commit metadata rows and enforce unified pool budget via LRU eviction.
    std::optional<RenditionRow> finalRow;
    {
        std::scoped_lock lock(dbMutex_);
        if (clearEpoch_.load(std::memory_order_acquire) != jobClearEpoch) {
            for (const std::string &abs : absPaths) ::unlink(abs.c_str());
            ResolveResult sup;
            sup.status = ResolveStatus::Superseded;
            return sup;
        }
        const std::int64_t nowSec = nowEpochSeconds();
        upsertRenditionsLocked(contentId, written, relPaths, isExtensionDelivery, nowSec);
        finalRow = findRenditionLocked(contentId, requestedTier);
        evictIfOverBudgetLocked(contentId);
    }

    if (finalRow && fileExistsNonEmpty(joinPath(storeDir_, finalRow->relPath))) {
        const bool newlyMaterialized = !existingRequested.has_value();
        return makeReadyResult(*finalRow, newlyMaterialized, readBytes);
    }
    return {};
}

void ArtworkStore::executeLocalResolve(const Job &job, ResolveResult &out)
{
    const int tier = job.tier;
    const std::string dir = !job.directory.empty()
        ? job.directory
        : (!job.filePath.empty() ? std::filesystem::path(job.filePath).parent_path().string() : std::string{});

    // Helper: try resolving a single source (folder image file or embedded audio file).
    auto trySource = [&](const std::string &sourceKey, const std::string &fsPath, bool isEmbedded) -> bool {
        struct stat st{};
        if (::stat(fsPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || ::access(fsPath.c_str(), R_OK) != 0) {
            return false;
        }
        const std::int64_t mtimeNs = statMtimeNs(st);
        const std::int64_t fileSize = static_cast<std::int64_t>(st.st_size);

        // Fast path: check source_alias without reading file / invoking TagLib.
        if (!job.forceCheck) {
            std::optional<SourceAliasRow> alias;
            {
                std::scoped_lock lock(dbMutex_);
                alias = lookupSourceAliasLocked(sourceKey);
            }
            if (alias && alias->mtimeNs == mtimeNs && alias->fileSize == fileSize) {
                if (alias->contentId.empty()) {
                    // Negative cached embedded art probe for this exact (mtime_ns, file_size).
                    return false;
                }
                std::scoped_lock lock(dbMutex_);
                auto rend = findRenditionLocked(alias->contentId, tier);
                if (rend && fileExistsNonEmpty(joinPath(storeDir_, rend->relPath))) {
                    touchRenditionLocked(alias->contentId, tier, false, nowEpochSeconds());
                    out = makeReadyResult(*rend, false, job.readBytes);
                    out.localSourceKind = isEmbedded ? LocalArtSourceKind::Embedded : LocalArtSourceKind::Sidecar;
                    out.localSourcePath = fsPath;
                    return true;
                }
            }
        }

        // Cold path (or missing higher tier): read original bytes and hash SHA-256.
        std::vector<std::uint8_t> raw = isEmbedded
            ? extractEmbeddedPictureBytes(fsPath)
            : readRegularFileBytes(fsPath, kMaxEncodedFileBytes);
        if (raw.empty()) {
            if (isEmbedded) {
                std::scoped_lock lock(dbMutex_);
                upsertSourceAliasLocked(sourceKey, mtimeNs, fileSize, "", nowEpochSeconds());
            }
            return false;
        }

        const std::string contentId = sha256Hex(raw);
        {
            std::scoped_lock lock(dbMutex_);
            upsertSourceAliasLocked(sourceKey, mtimeNs, fileSize, contentId, nowEpochSeconds());
        }

        ResolveResult res = materializeOrHitContent(
            contentId, raw, tier, /*isExtensionDelivery=*/false, job.clearEpoch, job.readBytes);
        if (res.status == ResolveStatus::Ready || res.status == ResolveStatus::Superseded) {
            if (res.status == ResolveStatus::Ready) {
                res.localSourceKind = isEmbedded ? LocalArtSourceKind::Embedded : LocalArtSourceKind::Sidecar;
                res.localSourcePath = fsPath;
            }
            out = std::move(res);
            return true;
        }
        return false;
    };

    // 1. Folder art first (preferred, shared across all tracks in album dir).
    if (!dir.empty()) {
        const std::string folderImg = resolveFolderArtPath(dir, job.forceCheck);
        if (!folderImg.empty() && trySource("file:" + folderImg, folderImg, /*isEmbedded=*/false)) {
            return;
        }
    }

    // 2. Embedded art fallback (TagLib PICTURE).
    if (!job.filePath.empty()) {
        if (trySource("embedded:" + job.filePath, job.filePath, /*isEmbedded=*/true)) {
            return;
        }
    }

    // 3. Classify miss: definitive if target file/dir exists and is readable, transient otherwise.
    struct stat fSt{}, dSt{};
    const bool hasFile = !job.filePath.empty();
    const bool hasDir = !dir.empty();
    const bool filePresent = hasFile && ::stat(job.filePath.c_str(), &fSt) == 0 && S_ISREG(fSt.st_mode);
    const bool dirPresent = hasDir && ::stat(dir.c_str(), &dSt) == 0 && S_ISDIR(dSt.st_mode);
    const bool fileOk = !hasFile || (filePresent && ::access(job.filePath.c_str(), R_OK) == 0);
    const bool dirOk = !hasDir || (dirPresent && ::access(dir.c_str(), R_OK | X_OK) == 0);
    const bool definitive = (filePresent || dirPresent) && fileOk && dirOk;

    out = {};
    out.status = definitive ? ResolveStatus::DefinitiveMissing : ResolveStatus::TransientMissing;
}

void ArtworkStore::executeExtensionLookup(const Job &job, ResolveResult &out)
{
    out = {};
    out.status = ResolveStatus::DefinitiveMissing;

    std::string contentId;
    const std::string lowerSha = toLowerAscii(job.sha256Hex);
    const bool hasValidSha = isValidSha256Hex(lowerSha);

    std::scoped_lock lock(dbMutex_);
    std::optional<RenditionRow> rend;
    if (hasValidSha) {
        if (auto direct = findRenditionLocked(lowerSha, job.tier);
            direct && fileExistsNonEmpty(joinPath(storeDir_, direct->relPath))) {
            contentId = lowerSha;
            rend = std::move(direct);
        }
    }
    if (!rend && !job.extensionId.empty() && !job.artworkRef.empty()) {
        if (auto alias = lookupExtRefAliasLocked(job.extensionId, job.connectionId, job.artworkRef)) {
            if (auto aliased = findRenditionLocked(*alias, job.tier);
                aliased && fileExistsNonEmpty(joinPath(storeDir_, aliased->relPath))) {
                contentId = std::move(*alias);
                rend = std::move(aliased);
            }
        }
    }

    if (contentId.empty() || !rend) return;

    const std::int64_t nowSec = nowEpochSeconds();
    if (!job.extensionId.empty() && !job.artworkRef.empty()) {
        upsertExtRefAliasLocked(job.extensionId, job.connectionId, job.artworkRef, contentId, nowSec);
    }
    touchRenditionLocked(contentId, job.tier, /*isExtensionDelivery=*/true, nowSec);
    out = makeReadyResult(*rend, false, job.readBytes);
}

void ArtworkStore::executeExtensionIngest(const Job &job, ResolveResult &out)
{
    out = {};
    out.status = ResolveStatus::TransientMissing;
    if (job.rawBytes.empty()) return;

    const std::string contentId = sha256Hex(job.rawBytes);
    if (!job.sha256Hex.empty()) {
        const std::string expected = toLowerAscii(job.sha256Hex);
        if (isValidSha256Hex(expected) && expected != contentId) {
            return;
        }
    }

    ResolveResult res = materializeOrHitContent(
        contentId, job.rawBytes, job.tier, /*isExtensionDelivery=*/true, job.clearEpoch, job.readBytes);
    if (res.status == ResolveStatus::Ready) {
        if (!job.extAliases.empty() && !res.contentId.empty()) {
            std::scoped_lock lock(dbMutex_);
            if (persistent_ && db_ != nullptr
                && clearEpoch_.load(std::memory_order_acquire) == job.clearEpoch) {
                const std::int64_t nowSec = nowEpochSeconds();
                char *err = nullptr;
                const bool inTx = (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) == SQLITE_OK);
                if (err) {
                    sqlite3_free(err);
                    err = nullptr;
                }
                for (const Job::ExtAliasRequest &req : job.extAliases) {
                    if (req.extensionId.empty()) continue;
                    if (!req.artworkRef.empty()) {
                        upsertExtRefAliasLocked(req.extensionId, req.connectionId, req.artworkRef,
                                                res.contentId, nowSec);
                    }
                    if (!req.subjectUri.empty()) {
                        upsertExtSubjectAliasLocked(req.extensionId, req.subjectConnectionId,
                                                    req.subjectUri, res.contentId, req.artworkRef,
                                                    req.subjectProvisional, nowSec);
                    }
                }
                if (inTx) {
                    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err);
                    if (err) sqlite3_free(err);
                }
            }
        }
        out = std::move(res);
    } else if (res.status == ResolveStatus::Superseded) {
        out = std::move(res);
    }
}

void ArtworkStore::executeTrimBudget()
{
    std::scoped_lock lock(dbMutex_);
    evictIfOverBudgetLocked({});
}

void ArtworkStore::executeLegacyCleanup()
{
    if (!cacheDir_.empty()) {
        // Disposable migration: unlink legacy artwork.sqlite* and remove artwork-files/ asynchronously.
        for (const char *suffix : {"artwork.sqlite", "artwork.sqlite-wal", "artwork.sqlite-shm", "artwork.sqlite-journal"}) {
            const std::string p = joinPath(cacheDir_, suffix);
            ::unlink(p.c_str());
        }
        const std::string legacyFilesDir = joinPath(cacheDir_, "artwork-files");
        std::error_code ec;
        if (std::filesystem::exists(legacyFilesDir, ec)) {
            std::filesystem::remove_all(legacyFilesDir, ec);
        }
    }
    std::scoped_lock slock(statsMutex_);
    stats_.legacyCleanupDone = true;
}

void ArtworkStore::executeStartupSweep()
{
    std::unordered_set<std::string> liveRelPaths;
    std::vector<std::pair<std::string, int>> staleRows;

    {
        std::scoped_lock lock(dbMutex_);
        if (persistent_ && db_ != nullptr) {
            StmtGuard st;
            if (sqlite3_prepare_v2(db_, "SELECT content_id, tier, rel_path FROM renditions", -1, &st.stmt, nullptr)
                == SQLITE_OK) {
                while (sqlite3_step(st.stmt) == SQLITE_ROW) {
                    const char *cidPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 0));
                    const int tier = sqlite3_column_int(st.stmt, 1);
                    const char *relPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
                    const std::string cid = cidPtr ? cidPtr : "";
                    const std::string rel = relPtr ? relPtr : "";
                    if (rel.empty() || !fileExistsNonEmpty(joinPath(storeDir_, rel))) {
                        staleRows.emplace_back(cid, tier);
                    } else {
                        liveRelPaths.insert(rel);
                    }
                }
            }

            if (!staleRows.empty()) {
                char *err = nullptr;
                if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) == SQLITE_OK) {
                    StmtGuard del;
                    if (sqlite3_prepare_v2(db_, "DELETE FROM renditions WHERE content_id = ?1 AND tier = ?2",
                                           -1, &del.stmt, nullptr) == SQLITE_OK) {
                        for (const auto &[cid, tier] : staleRows) {
                            sqlite3_reset(del.stmt);
                            sqlite3_bind_text(del.stmt, 1, cid.c_str(), static_cast<int>(cid.size()), SQLITE_TRANSIENT);
                            sqlite3_bind_int(del.stmt, 2, tier);
                            sqlite3_step(del.stmt);
                        }
                    }
                    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err);
                }
                if (err) sqlite3_free(err);
                reloadPoolTotalsLocked();
            }
        }
    }

    // Walk shard directories to remove orphan files not referenced by `renditions`.
    std::uint64_t orphansRemoved = 0;
    std::error_code ec;
    const auto nowTime = std::time(nullptr);
    if (std::filesystem::is_directory(storeDir_, ec)) {
        for (const auto &shardEnt : std::filesystem::directory_iterator(storeDir_, ec)) {
            if (!shardEnt.is_directory(ec)) continue;
            const std::string shardName = shardEnt.path().filename().string();
            for (const auto &fileEnt : std::filesystem::directory_iterator(shardEnt.path(), ec)) {
                if (!fileEnt.is_regular_file(ec)) continue;
                const std::string fileName = fileEnt.path().filename().string();
                const std::string rel = shardName + "/" + fileName;
                if (fileName.starts_with(".tmp.")) {
                    // Only unlink stale temp files older than 60s so active writers aren't disturbed.
                    struct stat st{};
                    if (::stat(fileEnt.path().c_str(), &st) == 0 && (nowTime - st.st_mtime) > 60) {
                        if (::unlink(fileEnt.path().c_str()) == 0) ++orphansRemoved;
                    }
                    continue;
                }
                if (!liveRelPaths.contains(rel)) {
                    // Double-check under DB lock in case a concurrent worker just inserted it!
                    bool insertedConcurrently = false;
                    {
                        std::scoped_lock lock(dbMutex_);
                        if (persistent_ && db_ != nullptr) {
                            StmtGuard chk;
                            if (sqlite3_prepare_v2(db_, "SELECT 1 FROM renditions WHERE rel_path = ?1 LIMIT 1",
                                                   -1, &chk.stmt, nullptr) == SQLITE_OK) {
                                sqlite3_bind_text(chk.stmt, 1, rel.c_str(), static_cast<int>(rel.size()), SQLITE_TRANSIENT);
                                insertedConcurrently = (sqlite3_step(chk.stmt) == SQLITE_ROW);
                            }
                        }
                    }
                    if (!insertedConcurrently && ::unlink(fileEnt.path().c_str()) == 0) {
                        ++orphansRemoved;
                    }
                }
            }
        }
    }

    {
        std::scoped_lock lock(dbMutex_);
        evictIfOverBudgetLocked({});
    }

    {
        std::scoped_lock slock(statsMutex_);
        stats_.staleRowsPurged += staleRows.size();
        stats_.orphanFilesRemoved += orphansRemoved;
        stats_.startupSweepDone = true;
    }
}

void ArtworkStore::workerLoop()
{
    for (;;) {
        Job job;
        {
            std::unique_lock lock(queueMutex_);
            queueCv_.wait(lock, [this] { return stopping_ || !pendingJobs_.empty(); });
            if (stopping_ && pendingJobs_.empty()) return;

            // Select highest-priority (lowest Priority enum value), oldest seq job.
            auto best = std::min_element(
                pendingJobs_.begin(), pendingJobs_.end(),
                [](const Job &a, const Job &b) {
                    if (a.priority != b.priority) {
                        return static_cast<std::uint8_t>(a.priority) < static_cast<std::uint8_t>(b.priority);
                    }
                    return a.seq < b.seq;
                });
            job = std::move(*best);
            pendingJobs_.erase(best);
            ++activeWorkers_;
        }

        ResolveResult result;
        switch (job.kind) {
        case JobKind::LocalResolve:
            executeLocalResolve(job, result);
            break;
        case JobKind::ExtensionLookup:
            executeExtensionLookup(job, result);
            break;
        case JobKind::ExtensionIngest:
            executeExtensionIngest(job, result);
            break;
        case JobKind::TrimBudget:
            executeTrimBudget();
            break;
        case JobKind::LegacyCleanup:
            executeLegacyCleanup();
            break;
        case JobKind::StartupSweep:
            executeStartupSweep();
            break;
        }

        for (auto &w : job.waiters) {
            if (!w.callback) continue;
            if (job.waiters.size() == 1) {
                if (w.readBytes && result.status == ResolveStatus::Ready && result.bytes.empty() && !result.path.empty()) {
                    result.bytes = readRegularFileBytes(result.path, kMaxEncodedFileBytes);
                }
                w.callback(std::move(result));
            } else {
                ResolveResult copy = result;
                if (w.readBytes && copy.status == ResolveStatus::Ready && copy.bytes.empty() && !copy.path.empty()) {
                    copy.bytes = readRegularFileBytes(copy.path, kMaxEncodedFileBytes);
                } else if (!w.readBytes) {
                    copy.bytes.clear();
                }
                w.callback(std::move(copy));
            }
        }

        {
            std::scoped_lock lock(queueMutex_);
            --activeWorkers_;
            if (activeWorkers_ == 0 && pendingJobs_.empty()) {
                idleCv_.notify_all();
            }
        }
    }
}

JobId ArtworkStore::enqueueJob(Job job)
{
    ResolveCallback immediateCancel;
    JobId assignedId = 0;
    {
        std::scoped_lock lock(queueMutex_);
        if (stopping_) {
            if (!job.waiters.empty()) immediateCancel = std::move(job.waiters.front().callback);
        } else {
            assignedId = nextJobId_++;
            job.id = assignedId;
            job.seq = nextSeq_++;
            job.clearEpoch = clearEpoch_.load(std::memory_order_acquire);
            if (!job.waiters.empty()) job.waiters.front().id = assignedId;

            // Deduplicate pending jobs by dedupKey (coalescing waiters & promoting priority).
            bool coalesced = false;
            if (!job.dedupKey.empty()) {
                for (Job &existing : pendingJobs_) {
                    if (existing.dedupKey == job.dedupKey && existing.kind == job.kind) {
                        if (static_cast<std::uint8_t>(job.priority) < static_cast<std::uint8_t>(existing.priority)) {
                            existing.priority = job.priority;
                        }
                        if (job.forceCheck) existing.forceCheck = true;
                        if (job.readBytes) existing.readBytes = true;
                        if (existing.rawBytes.empty() && !job.rawBytes.empty()) {
                            existing.rawBytes = std::move(job.rawBytes);
                        }
                        for (auto &w : job.waiters) existing.waiters.push_back(std::move(w));
                        for (auto &a : job.extAliases) existing.extAliases.push_back(std::move(a));
                        coalesced = true;
                        break;
                    }
                }
            }
            if (!coalesced) {
                pendingJobs_.push_back(std::move(job));
            }
            queueCv_.notify_one();
        }
    }
    if (immediateCancel) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        immediateCancel(std::move(sup));
    }
    return assignedId;
}

void ArtworkStore::scheduleMaintenanceJob(JobKind kind)
{
    Job job;
    job.kind = kind;
    job.priority = Priority::Prefetch;
    job.dedupKey = "maint:" + std::to_string(static_cast<int>(kind));
    enqueueJob(std::move(job));
}

std::string ArtworkStore::localJobKey(std::string_view directory, std::string_view filePath, int tier)
{
    std::string out;
    out.reserve(8 + directory.size() + filePath.size() + 12);
    out += "local:";
    out += directory;
    out.push_back('|');
    out += filePath;
    out.push_back(':');
    out += std::to_string(tier);
    return out;
}

std::string ArtworkStore::extensionLookupJobKey(std::string_view extensionId,
                                                std::string_view connectionId,
                                                std::string_view artworkRef,
                                                std::string_view sha256Hex,
                                                int tier)
{
    std::string out;
    out.reserve(14 + extensionId.size() + connectionId.size() + artworkRef.size() + sha256Hex.size() + 12);
    out += "extlookup:";
    out += extensionId;
    out.push_back('|');
    out += connectionId;
    out.push_back('|');
    out += artworkRef;
    out.push_back('|');
    out += sha256Hex;
    out.push_back(':');
    out += std::to_string(tier);
    return out;
}

std::string ArtworkStore::extensionIngestJobKey(std::string_view sha256Hex, int tier)
{
    if (sha256Hex.empty()) return {};
    std::string out;
    out.reserve(12 + sha256Hex.size() + 12);
    out += "extingest:";
    out += sha256Hex;
    out.push_back(':');
    out += std::to_string(tier);
    return out;
}

ProbeResult ArtworkStore::probeLocal(std::string_view directory,
                                     std::string_view filePath,
                                     int requestedPx,
                                     bool allowNowPlaying1024) const
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    const std::string dir = !directory.empty()
        ? std::string(directory)
        : (!filePath.empty() ? std::filesystem::path(filePath).parent_path().string() : std::string{});

    std::scoped_lock lock(dbMutex_);
    if (!persistent_ || db_ == nullptr) return {};

    auto tryAlias = [&](const std::string &sourceKey) -> ProbeResult {
        const auto alias = lookupSourceAliasLocked(sourceKey);
        if (!alias || alias->contentId.empty()) return {};
        const auto rend = findRenditionLocked(alias->contentId, tier);
        if (!rend || rend->relPath.empty()) return {};
        const std::string absPath = joinPath(storeDir_, rend->relPath);
        if (!fileExistsNonEmpty(absPath)) return {};
        ProbeResult out;
        out.hit = true;
        out.path = absPath;
        out.contentId = rend->contentId;
        out.tier = rend->tier;
        out.format = rend->format;
        out.opaque = rend->opaque;
        out.avgRgb = rend->avgRgb;
        return out;
    };

    if (!dir.empty()) {
        if (const auto probe = lookupFolderProbeLocked(dir); probe && !probe->resolvedPath.empty()) {
            if (ProbeResult hit = tryAlias("file:" + probe->resolvedPath); hit.hit) {
                return hit;
            }
        }
    }

    if (!filePath.empty()) {
        if (ProbeResult hit = tryAlias("embedded:" + std::string(filePath)); hit.hit) {
            return hit;
        }
    }

    return {};
}

ProbeResult ArtworkStore::probeContentIdLocked(const std::string &lowerSha,
                                               int tier,
                                               bool allowLowerTierFallback) const
{
    if (!persistent_ || db_ == nullptr || !isValidSha256Hex(lowerSha)) return {};

    auto rend = findRenditionLocked(lowerSha, tier);
    std::string absPath;
    if (rend) {
        if (rend->relPath.empty()) {
            rend.reset();
        } else {
            absPath = joinPath(storeDir_, rend->relPath);
            if (!fileExistsNonEmpty(absPath)) {
                rend.reset();
                absPath.clear();
            }
        }
    }

    if (!rend && allowLowerTierFallback) {
        // Select the largest live on-disk rendition at or below the requested tier,
        // falling back to the largest live rendition overall when only higher tiers exist.
        StmtGuard st;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT tier, format, rel_path, bytes, opaque, avg_rgb FROM renditions "
                "WHERE content_id = ?1 ORDER BY tier DESC",
                -1, &st.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st.stmt, 1, lowerSha.c_str(), static_cast<int>(lowerSha.size()), SQLITE_TRANSIENT);
            std::optional<RenditionRow> bestHigher;
            std::string bestHigherPath;
            while (sqlite3_step(st.stmt) == SQLITE_ROW) {
                const int rowTier = sqlite3_column_int(st.stmt, 0);
                const char *rel = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
                if (rel == nullptr || rel[0] == '\0') continue;
                std::string candidatePath = joinPath(storeDir_, rel);
                if (!fileExistsNonEmpty(candidatePath)) continue;

                RenditionRow row;
                row.contentId = lowerSha;
                row.tier = rowTier;
                row.format = (sqlite3_column_int(st.stmt, 1) == 1) ? RenditionFormat::Png : RenditionFormat::Jpeg;
                row.relPath = rel;
                row.bytes = sqlite3_column_int64(st.stmt, 3);
                row.opaque = sqlite3_column_int(st.stmt, 4) != 0;
                row.avgRgb = static_cast<std::uint32_t>(sqlite3_column_int64(st.stmt, 5));

                if (rowTier <= tier) {
                    rend = std::move(row);
                    absPath = std::move(candidatePath);
                    break;
                }
                if (!bestHigher) {
                    bestHigher = std::move(row);
                    bestHigherPath = std::move(candidatePath);
                }
            }
            if (!rend && bestHigher) {
                rend = std::move(bestHigher);
                absPath = std::move(bestHigherPath);
            }
        }
    }

    if (!rend) return {};

    ProbeResult out;
    out.hit = true;
    out.path = std::move(absPath);
    out.contentId = rend->contentId;
    out.tier = rend->tier;
    out.format = rend->format;
    out.opaque = rend->opaque;
    out.avgRgb = rend->avgRgb;
    return out;
}

ProbeResult ArtworkStore::probeExtension(std::string_view extensionId,
                                         std::string_view connectionId,
                                         std::string_view artworkRef,
                                         std::string_view sha256Hex,
                                         int requestedPx,
                                         bool allowNowPlaying1024,
                                         bool allowLowerTierFallback) const
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    const std::string lowerSha = toLowerAscii(sha256Hex);
    const bool hasValidSha = isValidSha256Hex(lowerSha);

    std::scoped_lock lock(dbMutex_);
    if (!persistent_ || db_ == nullptr) return {};

    if (hasValidSha) {
        if (ProbeResult hit = probeContentIdLocked(lowerSha, tier, allowLowerTierFallback); hit.hit) {
            return hit;
        }
    }
    if (!extensionId.empty() && !artworkRef.empty()) {
        if (auto alias = lookupExtRefAliasLocked(std::string(extensionId),
                                                 std::string(connectionId),
                                                 std::string(artworkRef))) {
            if (ProbeResult hit = probeContentIdLocked(*alias, tier, allowLowerTierFallback); hit.hit) {
                return hit;
            }
        }
    }
    return {};
}

ProbeResult ArtworkStore::probeExtensionSubject(std::string_view extensionId,
                                                std::string_view connectionId,
                                                std::string_view subjectUri,
                                                int requestedPx,
                                                bool allowNowPlaying1024,
                                                bool allowLowerTierFallback) const
{
    if (extensionId.empty() || subjectUri.empty()) return {};
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);

    std::scoped_lock lock(dbMutex_);
    if (!persistent_ || db_ == nullptr) return {};

    const std::string extId(extensionId);
    const std::string subj(subjectUri);

    if (!connectionId.empty()) {
        if (const auto exact = lookupExtSubjectAliasExactLocked(extId, std::string(connectionId), subj)) {
            if (ProbeResult hit = probeContentIdLocked(exact->contentId, tier, allowLowerTierFallback); hit.hit) {
                return hit;
            }
        }
    }

    if (const auto pub = lookupExtSubjectAliasExactLocked(extId, std::string{}, subj)) {
        if (ProbeResult hit = probeContentIdLocked(pub->contentId, tier, allowLowerTierFallback); hit.hit) {
            return hit;
        }
    }

    return {};
}

void ArtworkStore::recordExtensionSubjectAlias(const std::string &extensionId,
                                               const std::string &connectionId,
                                               const std::string &subjectUri,
                                               const std::string &contentId,
                                               const std::string &sourceRef,
                                               bool provisional)
{
    if (extensionId.empty() || subjectUri.empty() || contentId.empty()) return;
    std::scoped_lock lock(dbMutex_);
    upsertExtSubjectAliasLocked(extensionId, connectionId, subjectUri, contentId, sourceRef,
                                provisional, nowEpochSeconds());
}

ProbeResult ArtworkStore::probeByContentId(std::string_view sha256Hex,
                                           int requestedPx,
                                           bool allowNowPlaying1024,
                                           bool allowLowerTierFallback) const
{
    const std::string lowerSha = toLowerAscii(sha256Hex);
    if (!isValidSha256Hex(lowerSha)) return {};
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);

    std::scoped_lock lock(dbMutex_);
    return probeContentIdLocked(lowerSha, tier, allowLowerTierFallback);
}

std::vector<std::uint8_t> ArtworkStore::readLocalArtworkSourceBytes(
    LocalArtSourceKind kind, const std::string &sourcePath)
{
    if (sourcePath.empty()) return {};
    switch (kind) {
    case LocalArtSourceKind::Sidecar:
        return readRegularFileBytes(sourcePath, kMaxEncodedFileBytes);
    case LocalArtSourceKind::Embedded:
        return extractEmbeddedPictureBytes(sourcePath);
    case LocalArtSourceKind::None:
        return {};
    }
    return {};
}

std::size_t ArtworkStore::touchRenditions(std::span<const std::pair<std::string, int>> contentAndTier,
                                          bool isExtensionDelivery)
{
    if (contentAndTier.empty()) return 0;

    static constexpr std::int64_t kTouchThrottleSeconds = 60;
    static constexpr std::size_t kMaxTouchCacheEntries = 16384;

    std::scoped_lock lock(dbMutex_);
    if (!persistent_ || db_ == nullptr) return 0;

    const std::int64_t nowSec = nowEpochSeconds();
    struct DueTouch {
        std::string_view contentId;
        int tier;
        std::string cacheKey;
    };
    std::vector<DueTouch> due;
    due.reserve(contentAndTier.size());
    std::unordered_set<std::string> batchSeen;
    batchSeen.reserve(contentAndTier.size());
    for (const auto &[contentId, tier] : contentAndTier) {
        if (contentId.empty() || tier <= 0) continue;
        std::string cacheKey;
        cacheKey.reserve(contentId.size() + 16);
        cacheKey.append(contentId);
        cacheKey.push_back(':');
        cacheKey.append(std::to_string(tier));
        cacheKey.push_back(isExtensionDelivery ? 'e' : 'l');
        if (const auto it = lastTouchSec_.find(cacheKey);
            it != lastTouchSec_.end() && (nowSec - it->second) < kTouchThrottleSeconds) {
            continue;
        }
        if (!batchSeen.insert(cacheKey).second) continue;
        due.push_back({contentId, tier, std::move(cacheKey)});
    }
    if (due.empty()) return 0;

    char *err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return 0;
    }

    std::size_t touched = 0;
    StmtGuard st;
    const char *sql = isExtensionDelivery
        ? "UPDATE renditions SET last_access = ?1, last_delivered_ext = MAX(last_delivered_ext, ?2) "
          "WHERE content_id = ?3 AND tier = ?4"
        : "UPDATE renditions SET last_access = ?1 WHERE content_id = ?2 AND tier = ?3";

    std::vector<std::string> touchedKeys;
    touchedKeys.reserve(due.size());
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) == SQLITE_OK) {
        for (auto &item : due) {
            const std::int64_t access = nextAccessLocked();
            sqlite3_reset(st.stmt);
            sqlite3_bind_int64(st.stmt, 1, access);
            if (isExtensionDelivery) {
                sqlite3_bind_int64(st.stmt, 2, nowSec);
                sqlite3_bind_text(st.stmt, 3, item.contentId.data(), static_cast<int>(item.contentId.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(st.stmt, 4, item.tier);
            } else {
                sqlite3_bind_text(st.stmt, 2, item.contentId.data(), static_cast<int>(item.contentId.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(st.stmt, 3, item.tier);
            }
            if (sqlite3_step(st.stmt) == SQLITE_DONE) {
                const int changes = std::max(0, sqlite3_changes(db_));
                touched += static_cast<std::size_t>(changes);
                if (changes > 0) {
                    touchedKeys.push_back(std::move(item.cacheKey));
                }
            }
        }
    }

    const bool committed = (sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err) == SQLITE_OK);
    if (err) sqlite3_free(err);
    if (committed) {
        if (lastTouchSec_.size() + touchedKeys.size() > kMaxTouchCacheEntries) {
            std::erase_if(lastTouchSec_, [nowSec](const auto &kv) {
                return (nowSec - kv.second) >= kTouchThrottleSeconds;
            });
            if (lastTouchSec_.size() + touchedKeys.size() > kMaxTouchCacheEntries) {
                lastTouchSec_.clear();
            }
        }
        for (auto &key : touchedKeys) {
            lastTouchSec_[std::move(key)] = nowSec;
        }
    }
    return committed ? touched : 0;
}

JobId ArtworkStore::resolveLocalAsync(std::string directory,
                                      std::string filePath,
                                      int requestedPx,
                                      bool allowNowPlaying1024,
                                      Priority priority,
                                      bool forceCheck,
                                      bool readBytes,
                                      ResolveCallback callback)
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    Job job;
    job.kind = JobKind::LocalResolve;
    job.priority = priority;
    job.directory = std::move(directory);
    job.filePath = std::move(filePath);
    job.tier = tier;
    job.forceCheck = forceCheck;
    job.readBytes = readBytes;
    job.dedupKey = localJobKey(job.directory, job.filePath, tier);
    if (callback) {
        job.waiters.push_back({0, readBytes, std::move(callback)});
    }
    return enqueueJob(std::move(job));
}

JobId ArtworkStore::lookupExtensionAsync(std::string extensionId,
                                         std::string connectionId,
                                         std::string artworkRef,
                                         std::string sha256Hex,
                                         int requestedPx,
                                         bool allowNowPlaying1024,
                                         Priority priority,
                                         bool readBytes,
                                         ResolveCallback callback)
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    Job job;
    job.kind = JobKind::ExtensionLookup;
    job.priority = priority;
    job.extensionId = std::move(extensionId);
    job.connectionId = std::move(connectionId);
    job.artworkRef = std::move(artworkRef);
    job.sha256Hex = std::move(sha256Hex);
    job.tier = tier;
    job.readBytes = readBytes;
    job.dedupKey = extensionLookupJobKey(job.extensionId, job.connectionId, job.artworkRef, job.sha256Hex, tier);
    if (callback) {
        job.waiters.push_back({0, readBytes, std::move(callback)});
    }
    return enqueueJob(std::move(job));
}

JobId ArtworkStore::ingestExtensionBytesAsync(std::string extensionId,
                                              std::string connectionId,
                                              std::string artworkRef,
                                              std::vector<std::uint8_t> rawBytes,
                                              std::string expectedSha256Hex,
                                              int requestedPx,
                                              bool allowNowPlaying1024,
                                              Priority priority,
                                              bool readBytes,
                                              ResolveCallback callback,
                                              std::string subjectUri,
                                              bool subjectProvisional,
                                              std::string subjectConnectionId)
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    Job job;
    job.kind = JobKind::ExtensionIngest;
    job.priority = priority;
    job.rawBytes = std::move(rawBytes);
    job.sha256Hex = std::move(expectedSha256Hex);
    job.tier = tier;
    job.readBytes = readBytes;
    if (!extensionId.empty() && (!artworkRef.empty() || !subjectUri.empty())) {
        Job::ExtAliasRequest req;
        req.extensionId = std::move(extensionId);
        req.connectionId = std::move(connectionId);
        req.artworkRef = std::move(artworkRef);
        req.subjectConnectionId = std::move(subjectConnectionId);
        req.subjectUri = std::move(subjectUri);
        req.subjectProvisional = subjectProvisional;
        job.extAliases.push_back(std::move(req));
    }
    // Dedup only if expectedSha256Hex is known (avoid conflating different payloads for the same ref).
    if (!job.sha256Hex.empty()) {
        job.dedupKey = extensionIngestJobKey(job.sha256Hex, tier);
    }
    if (callback) {
        job.waiters.push_back({0, readBytes, std::move(callback)});
    }
    return enqueueJob(std::move(job));
}

bool ArtworkStore::cancelJob(JobId id)
{
    if (id == 0) return false;
    ResolveCallback canceledCb;
    {
        std::scoped_lock lock(queueMutex_);
        for (auto it = pendingJobs_.begin(); it != pendingJobs_.end(); ++it) {
            for (auto wit = it->waiters.begin(); wit != it->waiters.end(); ++wit) {
                if (wit->id == id) {
                    canceledCb = std::move(wit->callback);
                    it->waiters.erase(wit);
                    if (it->waiters.empty()) {
                        pendingJobs_.erase(it);
                    }
                    goto found;
                }
            }
        }
        return false;
    }
found:
    if (canceledCb) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        canceledCb(std::move(sup));
    }
    return true;
}

std::size_t ArtworkStore::reconcileDesiredKeys(const std::unordered_set<std::string> &desiredKeys,
                                               bool preserveCritical)
{
    std::vector<ResolveCallback> canceledCallbacks;
    {
        std::scoped_lock lock(queueMutex_);
        for (auto it = pendingJobs_.begin(); it != pendingJobs_.end(); ) {
            const bool isMaintenance = (it->kind == JobKind::TrimBudget
                                        || it->kind == JobKind::LegacyCleanup
                                        || it->kind == JobKind::StartupSweep);
            const bool isAnonymousIngest = (it->kind == JobKind::ExtensionIngest && it->dedupKey.empty());
            if (isMaintenance || isAnonymousIngest || (preserveCritical && it->priority == Priority::Critical)
                || desiredKeys.contains(it->dedupKey)) {
                ++it;
                continue;
            }
            for (auto &w : it->waiters) {
                if (w.callback) canceledCallbacks.push_back(std::move(w.callback));
            }
            it = pendingJobs_.erase(it);
        }
        if (activeWorkers_ == 0 && pendingJobs_.empty()) {
            idleCv_.notify_all();
        }
    }
    for (auto &cb : canceledCallbacks) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        cb(std::move(sup));
    }
    return canceledCallbacks.size();
}

StoreStatus ArtworkStore::setFixedBudgetBytes(std::int64_t fixedBytes)
{
    StoreStatus snap;
    bool needsTrim = false;
    {
        std::scoped_lock lock(dbMutex_);
        fixedBudgetBytes_ = fixedBytes > 0 ? std::max(fixedBytes, config_.minFixedBudgetBytes) : 0;
        snap = buildStatusLocked();
        needsTrim = (poolBytes_ > snap.effectiveBudgetBytes);
    }
    if (needsTrim) {
        scheduleMaintenanceJob(JobKind::TrimBudget);
    }
    return snap;
}

void ArtworkStore::setLibraryMetrics(std::int64_t localAlbumCount, int gridTier)
{
    bool needsTrim = false;
    {
        std::scoped_lock lock(dbMutex_);
        localAlbumCount_ = std::max<std::int64_t>(0, localAlbumCount);
        gridTier_ = ArtworkSizing::canonicalTier(gridTier, false);
        const auto budget = computeBudgetLocked(nowEpochSeconds());
        needsTrim = (poolBytes_ > budget.effectiveBudgetBytes);
    }
    if (needsTrim) {
        scheduleMaintenanceJob(JobKind::TrimBudget);
    }
}

StoreStatus ArtworkStore::status() const
{
    std::scoped_lock lock(dbMutex_);
    return buildStatusLocked();
}

StoreStats ArtworkStore::stats() const
{
    std::scoped_lock lock(statsMutex_);
    return stats_;
}

int ArtworkStore::clear()
{
    clearEpoch_.fetch_add(1, std::memory_order_acq_rel);

    // Cancel queued resolve/ingest jobs so they don't repopulate immediately.
    std::vector<ResolveCallback> canceledCallbacks;
    {
        std::scoped_lock lock(queueMutex_);
        for (auto it = pendingJobs_.begin(); it != pendingJobs_.end(); ) {
            if (it->kind == JobKind::LocalResolve || it->kind == JobKind::ExtensionLookup
                || it->kind == JobKind::ExtensionIngest) {
                for (auto &w : it->waiters) {
                    if (w.callback) canceledCallbacks.push_back(std::move(w.callback));
                }
                it = pendingJobs_.erase(it);
            } else {
                ++it;
            }
        }
    }

    int removedFiles = 0;
    {
        std::scoped_lock lock(dbMutex_);
        std::error_code ec;
        if (std::filesystem::is_directory(storeDir_, ec)) {
            for (const auto &shardEnt : std::filesystem::directory_iterator(storeDir_, ec)) {
                if (!shardEnt.is_directory(ec)) continue;
                for (const auto &fileEnt : std::filesystem::directory_iterator(shardEnt.path(), ec)) {
                    if (!fileEnt.is_regular_file(ec)) continue;
                    if (::unlink(fileEnt.path().c_str()) == 0) {
                        ++removedFiles;
                    }
                }
            }
        }
        if (persistent_ && db_ != nullptr) {
            char *err = nullptr;
            sqlite3_exec(db_,
                         "BEGIN IMMEDIATE;"
                         "DELETE FROM renditions;"
                         "DELETE FROM source_alias;"
                         "DELETE FROM folder_probe;"
                         "DELETE FROM ext_ref_alias;"
                         "DELETE FROM ext_subject_alias;"
                         "COMMIT;",
                         nullptr, nullptr, &err);
            if (err) sqlite3_free(err);
        }
        poolBytes_ = 0;
        entryCount_ = 0;
        lastTouchSec_.clear();
    }

    for (auto &cb : canceledCallbacks) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        cb(std::move(sup));
    }
    return removedFiles;
}

void ArtworkStore::waitForIdle()
{
    std::unique_lock lock(queueMutex_);
    idleCv_.wait(lock, [this] { return pendingJobs_.empty() && activeWorkers_ == 0; });
}

void ArtworkStore::shutdown()
{
    std::vector<ResolveCallback> canceledCallbacks;
    {
        std::scoped_lock lock(queueMutex_);
        if (stopping_ && workers_.empty()) return;
        stopping_ = true;
        for (Job &job : pendingJobs_) {
            for (auto &w : job.waiters) {
                if (w.callback) canceledCallbacks.push_back(std::move(w.callback));
            }
        }
        pendingJobs_.clear();
        queueCv_.notify_all();
    }

    for (auto &cb : canceledCallbacks) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        cb(std::move(sup));
    }

    for (std::thread &t : workers_) {
        if (t.joinable()) t.join();
    }
    workers_.clear();

    std::scoped_lock lock(dbMutex_);
    lastTouchSec_.clear();
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    persistent_ = false;
}

} // namespace muzaiten::artwork
