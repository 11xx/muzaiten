#include "scanner/ArtworkCache.h"

#include "db/SqlUtil.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Utf8.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkSizing.h"

#include <taglib/fileref.h>
#include <taglib/tlist.h>
#include <taglib/tvariant.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr int kSourceFolder = 0;
constexpr int kSourceEmbedded = 1;
constexpr int kSourceExtension = 2;
constexpr std::int64_t kReclaimPagesPerPass = 256;
// Writes since the last checkpoint are checkpointed once the worker has been
// idle this long, or at once when the WAL reaches a quarter of its brake.
constexpr int kIdleCheckpointMs = 1000;
constexpr int kCheckpointRetryMs = 1000;
// Another connection's write lock is waited on briefly, then the write is
// retried on a later worker turn.
constexpr int kBusyTimeoutMs = 50;
constexpr int kBusyRetryMs = 250;
constexpr int kInitializeRetryMs = 1000;
constexpr std::size_t kMaxPendingAdmissions = 16;

using FileIdentity = std::pair<std::uint64_t, std::uint64_t>;

FileIdentity identity(const struct stat &file)
{
    return {static_cast<std::uint64_t>(file.st_dev), static_cast<std::uint64_t>(file.st_ino)};
}

std::string cleanNativePath(const std::filesystem::path &path)
{
    std::string normalized = path.lexically_normal().string();
    while (normalized.size() > 2 && normalized.ends_with("/.")) {
        normalized.resize(normalized.size() - 2);
    }
    if (normalized == "/.") {
        normalized = "/";
    }
    while (normalized.size() > 1 && normalized.ends_with('/')) {
        normalized.pop_back();
    }
    return normalized;
}

std::int64_t fileSizeOrZero(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    return ec ? 0 : static_cast<std::int64_t>(sz);
}

std::optional<FileIdentity> cacheFileIdentity(const std::string &path)
{
    struct stat file{};
    if (::lstat(path.c_str(), &file) == 0 && S_ISREG(file.st_mode)) return identity(file);
    return {};
}

bool privateCache(const std::string &path, const std::optional<FileIdentity> &openedFile)
{
    if (!openedFile) return false;
    const std::filesystem::path fsPath(path);
    if (!fsPath.is_absolute() || cleanNativePath(fsPath) != path) return false;
    const std::filesystem::path directory = fsPath.parent_path();
    std::error_code ec;
    const std::filesystem::path canonicalDir = std::filesystem::canonical(directory, ec);
    if (ec || cleanNativePath(canonicalDir) != cleanNativePath(directory)) return false;
    struct stat info{};
    const std::string dirStr = directory.string();
    if (::lstat(dirStr.c_str(), &info) != 0
        || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 0022)) return false;
    const bool privateDirectory = !(info.st_mode & 0077);
    for (const char *suffix : {"", "-wal", "-shm", "-journal"}) {
        const std::string candidate = path + suffix;
        if (::lstat(candidate.c_str(), &info) != 0) {
            if (*suffix != '\0' && errno == ENOENT) continue;
            return false;
        }
        if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1
            || (info.st_mode & (privateDirectory ? 0022 : 0077))) return false;
        if (*suffix == '\0' && identity(info) != *openedFile) return false;
    }
    return true;
}

std::string extensionBlobKey(const ExtensionArtworkCacheKey &key)
{
    return "extension:1:" + key.digest;
}

const std::vector<std::string> &folderArtCandidates()
{
    static const std::vector<std::string> candidates = {
        "cover.jpg",  "Cover.jpg",  "cover.jpeg",
        "Cover.jpeg", "cover.png",  "Cover.png",
        "folder.jpg", "Folder.jpg", "folder.png",
        "Folder.png", "front.jpg",  "Front.jpg",
        "front.jpeg", "Front.jpeg", "front.png",
        "Front.png",  "album.jpg",  "Album.jpg",
        "artwork.jpg", "Artwork.jpg",
    };
    return candidates;
}

std::string normalizedArtName(std::string text)
{
    const std::size_t slash = text.rfind('/');
    if (slash != std::string::npos) {
        text = text.substr(slash + 1);
    }
    const std::size_t dot = text.rfind('.');
    if (dot != std::string::npos) {
        text.resize(dot);
    }
    text = muzaiten::native::toLowerUnicode(text);

    // Strip bracketed/parenthesized segments: [\[ (][^\])]*[\])]
    std::size_t offset = 0;
    while (offset < text.size()) {
        std::size_t open = std::string::npos;
        for (std::size_t i = offset; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '[' || c == '(') {
                open = i;
                break;
            }
        }
        if (open == std::string::npos) break;
        std::size_t close = std::string::npos;
        for (std::size_t i = open + 1; i < text.size(); ++i) {
            const char c = text[i];
            if (c == ']' || c == ')') {
                close = i;
                break;
            }
        }
        if (close == std::string::npos) break;
        text.erase(open, close - open + 1);
        offset = open;
    }

    // Replace non-alphanumeric runs with a single space and trim.
    std::string out;
    out.reserve(text.size());
    bool lastWasSpace = true;
    std::size_t pos = 0;
    while (pos < text.size()) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(text, pos, cp);
        pos += step > 0 ? step : 1;
        if (muzaiten::native::isUnicodeLetterOrNumber(cp)) {
            muzaiten::native::appendUtf8(out, cp);
            lastWasSpace = false;
        } else if (!lastWasSpace) {
            out.push_back(' ');
            lastWasSpace = true;
        }
    }
    return muzaiten::native::trimUnicode(out);
}

bool isSupportedImageFile(const std::filesystem::path &path)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return false;
    }
    if (::access(path.c_str(), R_OK) != 0) {
        return false;
    }
    const std::string name = path.filename().string();
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos) {
        return false;
    }
    const std::string ext = muzaiten::native::toLowerAscii(
        std::string_view(name.data() + dot + 1, name.size() - dot - 1));
    return ArtworkCodec::supportedImageExtensions().contains(ext);
}

int artCandidateScore(const std::string &fileName, const std::string &albumHint)
{
    const std::string name = normalizedArtName(fileName);
    if (name.empty()) {
        return 0;
    }

    int score = 1; // any image in the album dir is a last-resort fallback
    if (name == "cover" || name == "folder" || name == "front") {
        score = 100;
    } else if (name.starts_with("cover") || name.starts_with("front")) {
        score = 90;
    } else if (name.find("cover") != std::string::npos || name.find("front") != std::string::npos
               || name.find("folder") != std::string::npos || name.find("album") != std::string::npos
               || name.find("artwork") != std::string::npos) {
        score = 75;
    }
    if (!albumHint.empty()
        && (name == albumHint || name.find(albumHint) != std::string::npos || albumHint.find(name) != std::string::npos)) {
        score += 20;
    }
    if (name.find("back") != std::string::npos || name.find("booklet") != std::string::npos
        || name.find("obi") != std::string::npos || name.find("insert") != std::string::npos
        || name.find("scan") != std::string::npos) {
        score -= 25;
    }
    return score;
}

std::string bestImageInDirectory(const std::filesystem::path &dir, const std::string &albumHint)
{
    std::error_code ec;
    std::vector<std::filesystem::path> entries;
    for (std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        entries.push_back(it->path());
    }
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return a.filename().string() < b.filename().string();
    });

    std::filesystem::path bestPath;
    std::string bestFileName;
    int bestScore = 0;
    for (const auto &entry : entries) {
        if (!isSupportedImageFile(entry)) {
            continue;
        }
        const std::string fileName = entry.filename().string();
        const int score = artCandidateScore(fileName, albumHint);
        if (score > bestScore || (score == bestScore && !bestPath.empty() && fileName < bestFileName)) {
            bestPath = entry;
            bestFileName = fileName;
            bestScore = score;
        }
    }
    if (bestScore <= 0) {
        return {};
    }
    const std::filesystem::path abs = std::filesystem::absolute(bestPath, ec);
    return (ec ? bestPath : abs).string();
}

bool isLikelyArtDirectory(const std::filesystem::path &path)
{
    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_directory(st)) {
        return false;
    }
    if (::access(path.c_str(), R_OK) != 0) {
        return false;
    }
    const std::string name = normalizedArtName(path.filename().string());
    return name == "cover" || name == "covers"
        || name == "art" || name == "artwork"
        || name == "scan" || name == "scans"
        || name == "image" || name == "images"
        || name == "booklet" || name == "booklets"
        || name.starts_with("cover ") || name.starts_with("covers ");
}

std::string folderArtPath(const std::string &directory)
{
    if (directory.empty()) {
        return {};
    }
    const std::filesystem::path dirFs(directory);
    std::error_code ec;
    for (const std::string &name : folderArtCandidates()) {
        const std::filesystem::path candidate = dirFs / name;
        if (std::filesystem::is_regular_file(candidate, ec) && !ec
            && ::access(candidate.c_str(), R_OK) == 0) {
            const std::filesystem::path abs = std::filesystem::absolute(candidate, ec);
            return (ec ? candidate : abs).string();
        }
    }
    const std::filesystem::path cleanDir(cleanNativePath(dirFs));
    const std::string albumHint = normalizedArtName(cleanDir.filename().string());
    const std::string direct = bestImageInDirectory(dirFs, albumHint);
    if (!direct.empty()) {
        return direct;
    }
    std::vector<std::filesystem::path> subdirs;
    for (std::filesystem::directory_iterator it(dirFs, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        subdirs.push_back(it->path());
    }
    std::sort(subdirs.begin(), subdirs.end(), [](const auto &a, const auto &b) {
        return a.filename().string() < b.filename().string();
    });
    for (const auto &subdir : subdirs) {
        if (!isLikelyArtDirectory(subdir)) {
            continue;
        }
        const std::string nested = bestImageInDirectory(subdir, albumHint);
        if (!nested.empty()) {
            return nested;
        }
    }
    return {};
}

std::string cacheKeyFor(const std::string &path, char kind, int artSize)
{
    const std::filesystem::path raw(path);
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(raw, ec);
    const std::string absStr = (ec ? raw : abs).lexically_normal().string();
    struct stat st{};
    std::int64_t mtimeSecs = 0;
    std::int64_t fileSize = 0;
    if (::stat(absStr.c_str(), &st) == 0) {
        mtimeSecs = static_cast<std::int64_t>(st.st_mtim.tv_sec);
        fileSize = static_cast<std::int64_t>(st.st_size);
    }
    std::string input;
    input.reserve(absStr.size() + 48);
    input.append(absStr);
    input.append(std::to_string(mtimeSecs));
    input.append(std::to_string(fileSize));
    input.push_back(kind);
    input.append(std::to_string(artSize)); // size is part of the identity
    return muzaiten::native::sha256Hex(input);
}

ArtworkImage embeddedArt(const std::string &filePath, int maxDim)
{
    if (filePath.empty()) {
        return {};
    }
    TagLib::FileRef file(filePath.c_str(), false);
    if (file.isNull()) {
        return {};
    }
    const auto pictures = file.complexProperties("PICTURE");
    if (pictures.isEmpty()) {
        return {};
    }
    const TagLib::VariantMap picture = pictures.front();
    const TagLib::ByteVector data = picture.value("data").value<TagLib::ByteVector>();
    if (data.isEmpty()) {
        return {};
    }
    return ArtworkCodec::decodeBytes(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(data.data()), data.size()),
        maxDim);
}

} // namespace

ArtworkCacheWorker::ArtworkCacheWorker(std::string dbPath)
    : m_dbPath(std::move(dbPath))
    , m_checkpointTimer(m_workerLoop)
    , m_maintenanceTimer(m_workerLoop)
    , m_initRetryTimer(m_workerLoop)
    , m_limits{.payloadBytes = std::numeric_limits<std::int64_t>::max(), .rows = std::numeric_limits<std::int64_t>::max(),
               .fileBytes = std::numeric_limits<std::int64_t>::max()}
{
    start();
}

ArtworkCacheWorker::ArtworkCacheWorker(std::string dbPath, ArtworkRetentionLimits limits)
    : m_dbPath(std::move(dbPath))
    , m_checkpointTimer(m_workerLoop)
    , m_maintenanceTimer(m_workerLoop)
    , m_initRetryTimer(m_workerLoop)
    , m_budgetKnown(true)
    , m_limits(limits)
{
    start();
}

void ArtworkCacheWorker::start()
{
    m_checkpointTimer.setSingleShot(true);
    m_checkpointTimer.setInterval(kIdleCheckpointMs);
    m_checkpointTimer.onTimeout([this] {
        if (m_stopping.load() || !m_persistent || !m_db.isOpen()) return;
        if (checkpoint() && m_persistent && m_db.isOpen()) {
            m_checkpointTimer.start(kCheckpointRetryMs);
        }
    });

    m_maintenanceTimer.setSingleShot(true);
    m_maintenanceTimer.onTimeout([this] {
        m_maintenanceScheduled = false;
        maintainStorage();
    });

    m_initRetryTimer.setSingleShot(true);
    m_initRetryTimer.onTimeout([this] {
        if (!m_db.isOpen() && !m_stopping.load() && m_error.empty()) initialize();
    });

    m_workerLoop.post([this] { initialize(); });
    m_thread = std::jthread([this] {
        ::pthread_setname_np(::pthread_self(), "mzt-artwork");
        m_workerLoop.run();
        shutdown();
        stopped();
    });
}

ArtworkCacheWorker::~ArtworkCacheWorker()
{
    m_alive.invalidate();
    beginShutdown();
    if (m_thread.joinable() && std::this_thread::get_id() != m_thread.get_id()) {
        m_thread.join();
    }
}

void ArtworkCacheWorker::beginShutdown()
{
    if (m_stopping.exchange(true)) return;
    m_workerLoop.post([this] {
        shutdown();
        m_workerLoop.quit();
    });
}

void ArtworkCacheWorker::shutdown()
{
    if (m_persistent && m_db.isOpen()) {
        flushPendingAccess();
    }
    m_checkpointTimer.stop();
    m_maintenanceTimer.stop();
    m_initRetryTimer.stop();
    m_maintenanceScheduled = false;
    m_db.close();
    m_persistent = false;
    m_walDirty = false;
    m_cacheFileIdentity.reset();
    m_dataVersion.reset();
    m_pendingAdmissions.clear();
    m_pendingAccess.clear();
}

bool ArtworkCacheWorker::loadLedgerState(SqlError *error)
{
    std::int64_t version = 0;
    std::int64_t rows = 0;
    std::int64_t payloadBytes = 0;
    std::int64_t dbAccess = 0;
    std::unordered_map<int, ArtworkSizing::SizeSample> sizes;
    {
        auto dv = m_db.prepare("PRAGMA data_version;");
        if (!dv) {
            *error = {m_db.lastErrorCode(), dv.error()};
            return false;
        }
        auto row = dv->step();
        if (!row) {
            *error = {m_db.lastErrorCode(), row.error()};
            return false;
        }
        if (!*row) {
            *error = {m_db.lastErrorCode(), "PRAGMA data_version returned no row"};
            return false;
        }
        version = dv->columnInt64(0);
    }
    {
        // Overall retention totals and local-cover samples for the recommendation.
        auto stmt = m_db.prepare(
            "SELECT coalesce(b.width, 0), coalesce(b.source, -1), count(*), coalesce(sum(r.blob_bytes), 0) "
            "FROM artwork_retention r LEFT JOIN artwork_blobs b ON b.cache_key = r.cache_key GROUP BY 1, 2;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), stmt.error()};
            return false;
        }
        while (true) {
            auto row = stmt->step();
            if (!row) {
                *error = {m_db.lastErrorCode(), row.error()};
                return false;
            }
            if (!*row) break;
            const std::int64_t covers = stmt->columnInt64(2), bytes = stmt->columnInt64(3);
            if (stmt->columnInt(1) != kSourceExtension) {
                auto &sample = sizes[stmt->columnInt(0)];
                sample.covers += covers;
                sample.bytes += bytes;
            }
            rows += covers;
            payloadBytes += bytes;
        }
    }
    {
        auto stmt = m_db.prepare("SELECT coalesce(max(last_access), 0) FROM artwork_retention;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), stmt.error()};
            return false;
        }
        auto row = stmt->step();
        if (!row) {
            *error = {m_db.lastErrorCode(), row.error()};
            return false;
        }
        if (!*row) {
            *error = {m_db.lastErrorCode(), "Failed reading artwork_retention max access"};
            return false;
        }
        dbAccess = stmt->columnInt64(0);
    }
    m_rows = rows;
    m_payloadBytes = payloadBytes;
    m_sizes = std::move(sizes);
    if (m_pendingAccess.empty()) {
        m_access = std::max(m_access, dbAccess);
    } else {
        std::vector<std::pair<std::int64_t, std::string>> ordered;
        ordered.reserve(m_pendingAccess.size());
        for (const auto &[k, v] : m_pendingAccess) {
            ordered.emplace_back(v, k);
        }
        std::sort(ordered.begin(), ordered.end());
        m_access = std::max(m_access, dbAccess);
        for (const auto &[oldAccess, key] : ordered) {
            (void)oldAccess;
            m_pendingAccess[key] = ++m_access;
        }
    }
    m_dataVersion = version;
    return true;
}

bool ArtworkCacheWorker::syncLedgerInTransaction(SqlError *error)
{
    std::int64_t version = 0;
    {
        auto stmt = m_db.prepare("PRAGMA data_version;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), stmt.error()};
            return false;
        }
        auto row = stmt->step();
        if (!row) {
            *error = {m_db.lastErrorCode(), row.error()};
            return false;
        }
        if (!*row) {
            *error = {m_db.lastErrorCode(), "PRAGMA data_version returned no row"};
            return false;
        }
        version = stmt->columnInt64(0);
    }
    if (m_dataVersion && version == *m_dataVersion) return true;
    return loadLedgerState(error);
}

bool ArtworkCacheWorker::refreshLedgerIfChanged()
{
    if (!m_persistent || !m_db.isOpen()) return false;
    std::int64_t version = 0;
    SqlError error;
    {
        auto stmt = m_db.prepare("PRAGMA data_version;");
        if (!stmt) {
            error = {m_db.lastErrorCode(), stmt.error()};
        } else if (auto row = stmt->step(); !row) {
            error = {m_db.lastErrorCode(), row.error()};
        } else if (!*row) {
            error = {m_db.lastErrorCode(), "PRAGMA data_version returned no row"};
        } else {
            version = stmt->columnInt64(0);
        }
    }
    if (error.isValid()) {
        writeFailed(error);
        return false;
    }
    if (m_dataVersion && version == *m_dataVersion) return true;
    if (auto res = m_db.exec("BEGIN;"); !res) {
        writeFailed({m_db.lastErrorCode(), res.error()});
        return false;
    }
    bool committed = false;
    if (syncLedgerInTransaction(&error)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), res.error()};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return false;
    }
    return true;
}

void ArtworkCacheWorker::initialize()
{
    if (m_stopping.load()) return;
    if (m_dbPath.empty()) return;
    const std::filesystem::path dbFsPath(m_dbPath);
    std::error_code dirEc;
    const std::filesystem::path parentDir = std::filesystem::absolute(dbFsPath, dirEc).parent_path();
    if (!parentDir.empty()) {
        (void)muzaiten::native::ensureDir(parentDir);
    }

    std::string openError;
    const auto openCache = [&] {
        m_dataVersion.reset();
        m_db.close();
        // SQLite creates its sidecars with the main file's permissions.
        const int created = ::open(dbFsPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (created >= 0) ::close(created);
        const auto beforeOpen = cacheFileIdentity(m_dbPath);
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = kBusyTimeoutMs;
        auto opened = muzaiten::native::SqliteDb::open(dbFsPath, opts);
        if (!opened) {
            openError = opened.error();
            return false;
        }
        m_db = std::move(*opened);
        m_cacheFileIdentity = beforeOpen == cacheFileIdentity(m_dbPath) ? beforeOpen : std::nullopt;
        return true;
    };
    if (!openCache()) {
        m_error = openError;
        return;
    }

    auto execute = [&](std::string_view sql) {
        if (auto res = m_db.exec(sql); res) return true;
        else {
            initializationFailed({m_db.lastErrorCode(), res.error()});
            return false;
        }
    };
    auto readPragma = [&](std::string_view sql, std::int64_t *value) {
        auto stmt = m_db.prepare(sql);
        if (!stmt) {
            initializationFailed({m_db.lastErrorCode(), stmt.error()});
            return false;
        }
        auto row = stmt->step();
        if (!row) {
            initializationFailed({m_db.lastErrorCode(), row.error()});
            return false;
        }
        if (!*row) {
            initializationFailed({m_db.lastErrorCode(), "PRAGMA returned no row"});
            return false;
        }
        *value = stmt->columnInt64(0);
        return true;
    };
    std::int64_t version = 0;
    if (!readPragma("PRAGMA user_version;", &version)) return;
    if (version > 1) {
        disablePersistence("Unsupported artwork cache schema version: " + std::to_string(version));
        return;
    }
    std::int64_t pageCount = 0;
    if (!readPragma("PRAGMA page_count;", &pageCount)) return;
    std::int64_t vacuumMode = 0;
    if (!readPragma("PRAGMA auto_vacuum;", &vacuumMode)) return;
    // A store without retention, or without incremental auto-vacuum, holds
    // covers at one size the views no longer request; converting it would
    // rewrite gigabytes, so it is replaced by an empty store.
    if (pageCount > 0 && (version == 0 || vacuumMode != 2)) {
        m_db.close();
        m_dataVersion.reset();
        for (const char *suffix : {"", "-wal", "-shm", "-journal"}) {
            std::error_code rmEc;
            std::filesystem::remove(std::filesystem::path(dbFsPath.string() + suffix), rmEc);
        }
        std::error_code existsEc;
        if (std::filesystem::exists(dbFsPath, existsEc) || !openCache()) {
            disablePersistence("Cannot replace legacy artwork cache");
            return;
        }
    }
    // A short busy timeout keeps optional cache work from waiting long behind another connection.
    if (!execute("PRAGMA busy_timeout=" + std::to_string(kBusyTimeoutMs) + ";")
        || !execute("PRAGMA auto_vacuum=INCREMENTAL;")
        || !execute("PRAGMA journal_mode=WAL;")
        || !execute("PRAGMA synchronous=NORMAL;")
        || !execute("PRAGMA journal_size_limit=8388608;")
        // Zeroing evicted covers would write their payload a second time.
        || !execute("PRAGMA secure_delete=FAST;")) return;

    SqlError beginError;
    if (!beginWrite(&beginError)) {
        initializationFailed(beginError);
        return;
    }
    auto execInTx = [&](std::string_view sql) {
        if (auto res = m_db.exec(sql); res) return true;
        else {
            beginError = {m_db.lastErrorCode(), res.error()};
            return false;
        }
    };
    const bool schemaReady =
        execInTx("CREATE TABLE IF NOT EXISTS artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, "
                 "width INTEGER, height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL);")
        && execInTx("CREATE TABLE IF NOT EXISTS artwork_retention (cache_key TEXT PRIMARY KEY, "
                    "last_access INTEGER NOT NULL, blob_bytes INTEGER NOT NULL) WITHOUT ROWID;")
        && execInTx("CREATE INDEX IF NOT EXISTS artwork_lru ON artwork_retention(last_access, cache_key);")
        && execInTx("PRAGMA user_version=1;");
    bool committed = false;
    if (schemaReady && loadLedgerState(&beginError)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            beginError = {m_db.lastErrorCode(), res.error()};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        initializationFailed(beginError);
        return;
    }
    std::int64_t pageSize = 4096;
    if (!readPragma("PRAGMA page_size;", &pageSize)) return;
    m_pageSize = std::max<std::int64_t>(512, pageSize);
    if (!applyFileLimit()) return;
    m_persistent = true;
    m_walDirty = true;
    applyBudget();
    emitUsageIfChanged();
    scheduleMaintenance();
}

bool ArtworkCacheWorker::applyFileLimit()
{
    if (!m_db.isOpen()) return false;
    // SQLite page numbers are 32-bit; it keeps the limit at or above the current size.
    const std::int64_t pages = std::min<std::int64_t>(m_limits.fileBytes / m_pageSize, 0xfffffffeLL);
    if (auto res = m_db.exec("PRAGMA max_page_count=" + std::to_string(pages) + ";"); res) return true;
    else {
        disablePersistence(res.error());
        return false;
    }
}

void ArtworkCacheWorker::setBudgetInputs(const ArtworkBudgetInputs &inputs)
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this, inputs] {
        if (m_stopping.load()) return;
        m_inputs = inputs;
        m_inputsKnown = true;
        applyBudget();
        emitUsageIfChanged();
        scheduleMaintenance();
    });
}

void ArtworkCacheWorker::requestUsage()
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this] {
        if (m_stopping.load()) return;
        if (m_persistent && m_db.isOpen()) {
            refreshLedgerIfChanged();
        }
        m_lastUsage = usage();
        usageChanged(m_lastUsage);
    });
}

void ArtworkCacheWorker::applyBudget()
{
    if (!m_inputsKnown) return;
    constexpr std::int64_t kFreeSpaceRefreshMs = 10000;
    const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    if (m_freeBytes < 0 || now - m_freeBytesCheckedMs >= kFreeSpaceRefreshMs) {
        std::error_code ec;
        const std::filesystem::path dirPath = std::filesystem::absolute(std::filesystem::path(m_dbPath), ec).parent_path();
        struct statvfs vfs{};
        if (!dirPath.empty() && ::statvfs(dirPath.c_str(), &vfs) == 0) {
            m_freeBytes = static_cast<std::int64_t>(vfs.f_bavail) * static_cast<std::int64_t>(vfs.f_frsize);
        } else {
            m_freeBytes = -1;
        }
        m_freeBytesCheckedMs = now;
    }
    const auto sampleFor = [this](int sz) -> ArtworkSizing::SizeSample {
        const auto it = m_sizes.find(sz);
        return it != m_sizes.end() ? it->second : ArtworkSizing::SizeSample{};
    };
    const ArtworkSizing::BudgetInputs budget{
        .albumCount = m_inputs.albumCount,
        .gridSize = m_inputs.gridSize,
        .grid = sampleFor(m_inputs.gridSize),
        .nowPlayingSize = m_inputs.nowPlayingSize,
        .nowPlaying = sampleFor(m_inputs.nowPlayingSize),
        // The cache can reuse the space its own covers hold.
        .availableBytes = m_freeBytes >= 0 ? m_freeBytes + m_payloadBytes : -1,
    };
    m_recommendation = ArtworkSizing::recommendBudget(budget);
    const std::int64_t payload = m_inputs.userBudgetBytes > 0 ? m_inputs.userBudgetBytes : m_recommendation.bytes;
    if (m_budgetKnown && payload == m_limits.payloadBytes) return;
    const std::int64_t walBytes = m_limits.walBytes;
    m_limits = ArtworkRetentionLimits::forBudget(payload);
    m_limits.walBytes = walBytes;
    m_budgetKnown = true;
    if (m_persistent && m_db.isOpen()) applyFileLimit();
}

bool ArtworkCacheWorker::trimBatch()
{
    constexpr std::int64_t kTrimBatch = 256;
    // Deleting never grows the file, so a file over a lowered cap is trimmed too.
    if (!m_budgetKnown || (m_rows <= m_limits.rows && m_payloadBytes <= m_limits.payloadBytes)
        || !m_persistent || !m_db.isOpen() || walOverBrake()) {
        return false;
    }
    SqlError error;
    if (!beginWrite(&error)) {
        writeFailed(error);
        return false;
    }
    std::int64_t freedRows = 0;
    std::int64_t freedBytes = 0;
    std::unordered_map<int, ArtworkSizing::SizeSample> freedBySize;
    bool committed = false;
    if (syncLedgerInTransaction(&error)
        && writePendingAccess(&error)
        && evict(m_rows, m_payloadBytes, {}, kTrimBatch, &freedRows, &freedBytes, &freedBySize, &error)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), res.error()};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return false;
    }
    m_pendingAccess.clear();
    m_rows -= freedRows;
    m_payloadBytes -= freedBytes;
    for (const auto &[sz, freed] : freedBySize) {
        ArtworkSizing::SizeSample &sample = m_sizes[sz];
        sample.covers -= freed.covers;
        sample.bytes -= freed.bytes;
        if (sample.covers <= 0) m_sizes.erase(sz);
    }
    m_walDirty = true;
    return m_rows > m_limits.rows || m_payloadBytes > m_limits.payloadBytes;
}

ArtworkCacheUsage ArtworkCacheWorker::usage() const
{
    return {
        .persistent = m_persistent,
        .covers = m_rows,
        .payloadBytes = m_payloadBytes,
        .diskBytes = fileSizeOrZero(m_dbPath) + fileSizeOrZero(m_dbPath + "-wal"),
        .budgetBytes = m_budgetKnown && m_inputsKnown ? m_limits.payloadBytes : 0,
        .inputs = m_inputs,
        .recommendation = m_recommendation,
    };
}

void ArtworkCacheWorker::emitUsageIfChanged()
{
    const ArtworkCacheUsage current = usage();
    const auto same = [](const ArtworkCacheUsage &a, const ArtworkCacheUsage &b) {
        return a.persistent == b.persistent && a.covers == b.covers && a.payloadBytes == b.payloadBytes
            && a.budgetBytes == b.budgetBytes && a.inputs == b.inputs
            && a.recommendation.bytes == b.recommendation.bytes
            && a.recommendation.gridCoverBytes == b.recommendation.gridCoverBytes
            && a.recommendation.limitedByFreeSpace == b.recommendation.limitedByFreeSpace;
    };
    if (same(current, m_lastUsage)) return;
    m_lastUsage = current;
    usageChanged(current);
}

void ArtworkCacheWorker::reportStatus()
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this] {
        if (m_stopping.load()) return;
        if (!m_error.empty()) cacheUnavailable(m_dbPath, m_error);
    });
}

void ArtworkCacheWorker::releaseCacheMemory()
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this] {
        if (m_stopping.load() || !m_persistent || !m_db.isOpen()) {
            return;
        }
        (void)m_db.exec("PRAGMA shrink_memory;");
    });
}

void ArtworkCacheWorker::clearCache()
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this] {
        if (m_stopping.load()) return;
        m_pendingAdmissions.clear();
        m_pendingAccess.clear();
        if (m_persistent && m_db.isOpen()) {
            SqlError error;
            if (beginWrite(&error)) {
                auto execInTx = [&](std::string_view sql) {
                    if (auto res = m_db.exec(sql); res) return true;
                    else {
                        error = {m_db.lastErrorCode(), res.error()};
                        return false;
                    }
                };
                bool committed = false;
                if (execInTx("DELETE FROM artwork_blobs;") && execInTx("DELETE FROM artwork_retention;")) {
                    if (auto res = m_db.exec("COMMIT;"); res) {
                        committed = true;
                    } else {
                        error = {m_db.lastErrorCode(), res.error()};
                    }
                }
                if (committed) {
                    m_rows = 0;
                    m_payloadBytes = 0;
                    m_sizes.clear();
                    m_walDirty = true;
                    scheduleMaintenance();
                } else {
                    (void)m_db.exec("ROLLBACK;");
                    writeFailed(error);
                }
            } else {
                writeFailed(error);
            }
        }
        emitUsageIfChanged();
    });
}

void ArtworkCacheWorker::requestArtwork(const std::string &token, const std::string &directory,
                                        const std::string &filePath, int pixelSize, std::uint64_t generation)
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this, token, directory, filePath, pixelSize, generation] {
        handleRequest(token, directory, filePath, pixelSize, generation);
    });
}

void ArtworkCacheWorker::requestArtworkPng(const std::string &token, const std::string &directory,
                                           const std::string &filePath, int pixelSize, std::uint64_t generation)
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this, token, directory, filePath, pixelSize, generation] {
        handleRequestPng(token, directory, filePath, pixelSize, generation);
    });
}

void ArtworkCacheWorker::handleRequest(const std::string &token, const std::string &directory,
                                       const std::string &filePath, int pixelSize, std::uint64_t generation)
{
    if (m_stopping.load()) return;
    const int artSize = std::clamp(pixelSize, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize);

    // Folder art first (preferred, shared across an album's tracks).
    const std::string folder = folderArtPath(directory);
    if (!folder.empty()) {
        const std::string key = cacheKeyFor(folder, 'f', artSize);
        ArtworkImage cached = lookupBlob(key);
        if (cached.isNull()) {
            cached = ArtworkCodec::squareArt(ArtworkCodec::decodeFile(folder, artSize), artSize);
            if (!cached.isNull()) {
                storeBlob(key, kSourceFolder, cached.width, cached.height, ArtworkCodec::encodePng(cached));
            }
        }
        if (!cached.isNull()) {
            artworkReady(token, std::move(cached), generation);
            return;
        }
    }

    // Embedded art fallback (lazy; only on navigation, never during scans).
    if (!filePath.empty()) {
        const std::string key = cacheKeyFor(filePath, 'e', artSize);
        ArtworkImage cached = lookupBlob(key);
        if (cached.isNull()) {
            cached = ArtworkCodec::squareArt(embeddedArt(filePath, artSize), artSize);
            if (!cached.isNull()) {
                storeBlob(key, kSourceEmbedded, cached.width, cached.height, ArtworkCodec::encodePng(cached));
            }
        }
        if (!cached.isNull()) {
            artworkReady(token, std::move(cached), generation);
            return;
        }
    }

    artworkMissing(token, generation);
}

void ArtworkCacheWorker::handleRequestPng(const std::string &token, const std::string &directory,
                                          const std::string &filePath, int pixelSize, std::uint64_t generation)
{
    if (m_stopping.load()) return;
    const int artSize = std::clamp(pixelSize, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize);

    // Folder art first (preferred, shared across an album's tracks).
    const std::string folder = folderArtPath(directory);
    if (!folder.empty()) {
        const std::string key = cacheKeyFor(folder, 'f', artSize);
        if (auto cached = lookupBlobPng(key)) {
            if (m_persistent) {
                m_pendingAccess[key] = ++m_access;
                scheduleMaintenance();
            }
            artworkPngReady(token, key, cached->width, cached->height, std::move(cached->png), generation);
            return;
        }
        const ArtworkImage rendered = ArtworkCodec::squareArt(ArtworkCodec::decodeFile(folder, artSize), artSize);
        if (!rendered.isNull()) {
            auto png = ArtworkCodec::encodePng(rendered);
            if (!png.empty()) {
                storeBlob(key, kSourceFolder, rendered.width, rendered.height, png);
                artworkPngReady(token, key, rendered.width, rendered.height, std::move(png), generation);
                return;
            }
        }
    }

    // Embedded art fallback (lazy; only on navigation, never during scans).
    if (!filePath.empty()) {
        const std::string key = cacheKeyFor(filePath, 'e', artSize);
        if (auto cached = lookupBlobPng(key)) {
            if (m_persistent) {
                m_pendingAccess[key] = ++m_access;
                scheduleMaintenance();
            }
            artworkPngReady(token, key, cached->width, cached->height, std::move(cached->png), generation);
            return;
        }
        const ArtworkImage rendered = ArtworkCodec::squareArt(embeddedArt(filePath, artSize), artSize);
        if (!rendered.isNull()) {
            auto png = ArtworkCodec::encodePng(rendered);
            if (!png.empty()) {
                storeBlob(key, kSourceEmbedded, rendered.width, rendered.height, png);
                artworkPngReady(token, key, rendered.width, rendered.height, std::move(png), generation);
                return;
            }
        }
    }

    artworkPngMissing(token, generation);
}

std::optional<ArtworkCacheWorker::CachedBlob> ArtworkCacheWorker::lookupBlobPng(const std::string &cacheKey)
{
    if (!m_persistent || !m_db.isOpen()) return std::nullopt;
    auto stmt = m_db.prepare("SELECT data FROM artwork_blobs WHERE cache_key = ?;");
    if (!stmt) return std::nullopt;
    SqlUtil::bindText(*stmt, 1, cacheKey);
    std::optional<CachedBlob> result;
    if (auto row = stmt->step(); row && *row) {
        auto data = SqlUtil::columnBytes(*stmt, 0);
        if (const auto dims = ArtworkCodec::decodePngSize(data)) {
            result = CachedBlob{dims->width, dims->height, std::move(data)};
        }
    }
    return result;
}

ArtworkImage ArtworkCacheWorker::lookupBlob(const std::string &cacheKey)
{
    const auto blob = lookupBlobPng(cacheKey);
    if (!blob) return {};
    ArtworkImage image = ArtworkCodec::decodePng(blob->png);
    if (!image.isNull() && m_persistent) {
        // Recency is written in one transaction per worker turn, not per hit.
        m_pendingAccess[cacheKey] = ++m_access;
        scheduleMaintenance();
    }
    return image;
}

void ArtworkCacheWorker::lookupExtensionRendition(std::string route, std::uint64_t token,
                                                  const ExtensionArtworkCacheKey &key)
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this, route = std::move(route), token, key]() mutable {
        handleLookupExtensionRendition(std::move(route), token, key);
    });
}

void ArtworkCacheWorker::handleLookupExtensionRendition(std::string route, std::uint64_t token,
                                                        const ExtensionArtworkCacheKey &key)
{
    ArtworkImage image;
    if (m_persistent && privateCache(m_dbPath, m_cacheFileIdentity)) {
        const int side = key.side;
        const auto blob = extensionBlobKey(key);
        if (auto stmt = m_db.prepare("SELECT data FROM artwork_blobs WHERE cache_key=? AND source=? "
                                     "AND width=? AND height=? AND length(data)<=?;")) {
            SqlUtil::bindText(*stmt, 1, blob);
            stmt->bind(2, kSourceExtension);
            stmt->bind(3, side);
            stmt->bind(4, side);
            stmt->bind(5, side * side * 5 + 1024);
            if (auto row = stmt->step(); row && *row) {
                const auto data = SqlUtil::columnBytes(*stmt, 0);
                if (ArtworkCodec::decodePngSize(data) == ArtworkSize{side, side}) {
                    ArtworkImage decoded = ArtworkCodec::decodePng(data);
                    if (decoded.size() == ArtworkSize{side, side}) image = std::move(decoded);
                }
            }
        }
        if (!image.isNull()) {
            m_pendingAccess[blob] = ++m_access;
            scheduleMaintenance();
        }
    }
    extensionRenditionReady(route, token, std::move(image));
}

void ArtworkCacheWorker::lookupExtensionRenditionPng(std::string route, std::uint64_t token,
                                                     const ExtensionArtworkCacheKey &key)
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this, route = std::move(route), token, key]() mutable {
        handleLookupExtensionRenditionPng(std::move(route), token, key);
    });
}

void ArtworkCacheWorker::handleLookupExtensionRenditionPng(std::string route, std::uint64_t token,
                                                           const ExtensionArtworkCacheKey &key)
{
    std::string cacheKey;
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> png;
    if (m_persistent && privateCache(m_dbPath, m_cacheFileIdentity)) {
        const int side = key.side;
        const auto blob = extensionBlobKey(key);
        if (auto stmt = m_db.prepare("SELECT data FROM artwork_blobs WHERE cache_key=? AND source=? "
                                     "AND width=? AND height=? AND length(data)<=?;")) {
            SqlUtil::bindText(*stmt, 1, blob);
            stmt->bind(2, kSourceExtension);
            stmt->bind(3, side);
            stmt->bind(4, side);
            stmt->bind(5, side * side * 5 + 1024);
            if (auto row = stmt->step(); row && *row) {
                auto data = SqlUtil::columnBytes(*stmt, 0);
                if (ArtworkCodec::decodePngSize(data) == ArtworkSize{side, side}) {
                    cacheKey = blob;
                    width = side;
                    height = side;
                    png = std::move(data);
                    m_pendingAccess[blob] = ++m_access;
                    scheduleMaintenance();
                }
            }
        }
    }
    extensionRenditionPngReady(route, token, std::move(cacheKey), width, height, std::move(png));
}

void ArtworkCacheWorker::storeExtensionRendition(const ExtensionArtworkCacheKey &key, const ArtworkImage &image)
{
    if (m_stopping.load()) return;
    muzaiten::native::postGuarded(m_workerLoop, m_alive.token(), [this, key, image] {
        handleStoreExtensionRendition(key, image);
    });
}

void ArtworkCacheWorker::handleStoreExtensionRendition(const ExtensionArtworkCacheKey &key, const ArtworkImage &image)
{
    const int side = key.side;
    if (m_budgetKnown && !image.isNull() && image.size() == ArtworkSize{side, side}
        && canWrite() && privateCache(m_dbPath, m_cacheFileIdentity)) {
        storeBlob(extensionBlobKey(key), kSourceExtension, image.width, image.height,
                  ArtworkCodec::encodePng(image));
    }
}

void ArtworkCacheWorker::storeExtensionRenditionRgba(const ExtensionArtworkCacheKey &key, int side,
                                                     const std::vector<std::uint8_t> &rgba)
{
    if (side <= 0
        || static_cast<std::uint64_t>(rgba.size()) != static_cast<std::uint64_t>(side) * static_cast<std::uint64_t>(side) * 4ULL) {
        return;
    }
    storeExtensionRendition(key, ArtworkImage{side, side, ArtworkImage::Format::Rgba8888, rgba});
}

bool ArtworkCacheWorker::canWrite() const
{
    return m_persistent && m_db.isOpen() && fileSizeOrZero(m_dbPath) <= m_limits.fileBytes && !walOverBrake();
}

bool ArtworkCacheWorker::walOverBrake() const
{
    return fileSizeOrZero(m_dbPath + "-wal") >= m_limits.walBytes;
}

bool ArtworkCacheWorker::beginWrite(SqlError *error)
{
    if (auto res = m_db.exec("BEGIN IMMEDIATE;"); res) return true;
    else {
        *error = {m_db.lastErrorCode(), res.error()};
        return false;
    }
}

void ArtworkCacheWorker::writeFailed(const SqlError &error)
{
    if (error.isBusy()) {
        scheduleMaintenance(kBusyRetryMs);
        return;
    }
    disablePersistence(error.text);
}

void ArtworkCacheWorker::initializationFailed(const SqlError &error)
{
    if (!error.isBusy()) {
        disablePersistence(error.text);
        return;
    }
    // Lookups bypass the closed store until another connection lets it open.
    m_dataVersion.reset();
    m_db.close();
    m_initRetryTimer.start(kInitializeRetryMs);
}

void ArtworkCacheWorker::retryPendingAdmissions()
{
    const auto pending = std::exchange(m_pendingAdmissions, {});
    for (const PendingAdmission &admission : pending) {
        if (!m_persistent || !m_db.isOpen()) break;
        storeBlob(admission.key, admission.source, admission.width, admission.height, admission.png);
    }
}

void ArtworkCacheWorker::disablePersistence(const std::string &error)
{
    const bool wasPersistent = m_persistent;
    m_persistent = false;
    m_walDirty = false;
    m_pendingAdmissions.clear();
    m_pendingAccess.clear();
    m_cacheFileIdentity.reset();
    m_dataVersion.reset();
    m_checkpointTimer.stop();
    if (m_db.isOpen()) {
        m_db.close();
    }
    if (m_error.empty()) {
        m_error = error;
        cacheUnavailable(m_dbPath, m_error);
    }
    if (wasPersistent && !m_stopping.load()) {
        emitUsageIfChanged();
    }
}

bool ArtworkCacheWorker::evict(std::int64_t rows, std::int64_t bytes, const std::string &protectedKey,
                               std::int64_t maxVictims, std::int64_t *freedRows, std::int64_t *freedBytes,
                               std::unordered_map<int, ArtworkSizing::SizeSample> *freedBySize, SqlError *error)
{
    *freedRows = 0;
    *freedBytes = 0;
    if (rows <= m_limits.rows && bytes <= m_limits.payloadBytes) return true;
    std::vector<std::string> victims;
    {
        auto stmt = m_db.prepare(
            "SELECT r.cache_key, r.blob_bytes, coalesce(b.width, 0), coalesce(b.source, -1) FROM artwork_retention r "
            "LEFT JOIN artwork_blobs b ON b.cache_key = r.cache_key WHERE r.cache_key != ? "
            "ORDER BY r.last_access, r.cache_key;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), stmt.error()};
            return false;
        }
        SqlUtil::bindText(*stmt, 1, protectedKey);
        while ((rows - *freedRows > m_limits.rows || bytes - *freedBytes > m_limits.payloadBytes)
               && static_cast<std::int64_t>(victims.size()) < maxVictims) {
            auto row = stmt->step();
            if (!row) {
                *error = {m_db.lastErrorCode(), row.error()};
                return false;
            }
            if (!*row) break;
            victims.push_back(SqlUtil::columnString(*stmt, 0));
            const std::int64_t victimBytes = stmt->columnInt64(1);
            if (stmt->columnInt(3) != kSourceExtension) {
                ArtworkSizing::SizeSample &freed = (*freedBySize)[stmt->columnInt(2)];
                ++freed.covers;
                freed.bytes += victimBytes;
            }
            *freedBytes += victimBytes;
            ++*freedRows;
        }
    }
    if (!victims.empty()) {
        auto delBlob = m_db.prepare("DELETE FROM artwork_blobs WHERE cache_key=?;");
        auto delRet = m_db.prepare("DELETE FROM artwork_retention WHERE cache_key=?;");
        if (!delBlob || !delRet) {
            *error = {m_db.lastErrorCode(), !delBlob ? delBlob.error() : delRet.error()};
            return false;
        }
        for (const std::string &key : victims) {
            delBlob->resetAndClear();
            SqlUtil::bindText(*delBlob, 1, key);
            if (auto res = delBlob->exec(); !res) {
                *error = {m_db.lastErrorCode(), res.error()};
                return false;
            }
            delRet->resetAndClear();
            SqlUtil::bindText(*delRet, 1, key);
            if (auto res = delRet->exec(); !res) {
                *error = {m_db.lastErrorCode(), res.error()};
                return false;
            }
            m_pendingAccess.erase(key);
        }
    }
    return true;
}

bool ArtworkCacheWorker::writePendingAccess(SqlError *error)
{
    if (m_pendingAccess.empty()) return true;
    auto stmt = m_db.prepare("UPDATE artwork_retention SET last_access=? WHERE cache_key=?;");
    if (!stmt) {
        *error = {m_db.lastErrorCode(), stmt.error()};
        return false;
    }
    for (const auto &[k, v] : m_pendingAccess) {
        stmt->resetAndClear();
        stmt->bind(1, v);
        SqlUtil::bindText(*stmt, 2, k);
        if (auto res = stmt->exec(); !res) {
            *error = {m_db.lastErrorCode(), res.error()};
            return false;
        }
    }
    return true;
}

void ArtworkCacheWorker::flushPendingAccess()
{
    if (m_pendingAccess.empty() || !canWrite()) return;
    SqlError error;
    if (!beginWrite(&error)) {
        writeFailed(error);
        return;
    }
    bool committed = false;
    if (syncLedgerInTransaction(&error) && writePendingAccess(&error)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), res.error()};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return;
    }
    m_pendingAccess.clear();
    m_walDirty = true;
}

void ArtworkCacheWorker::storeBlob(const std::string &cacheKey, int source, int width, int height,
                                   const std::vector<std::uint8_t> &png)
{
    if (!canWrite() || png.empty() || static_cast<std::int64_t>(png.size()) > m_limits.payloadBytes) return;
    if (source == kSourceExtension && !privateCache(m_dbPath, m_cacheFileIdentity)) return;
    SqlError error;
    bool stored = beginWrite(&error);
    if (!stored) {
        if (error.isBusy()) {
            std::erase_if(m_pendingAdmissions, [&](const PendingAdmission &pending) { return pending.key == cacheKey; });
            if (m_pendingAdmissions.size() >= kMaxPendingAdmissions) m_pendingAdmissions.erase(m_pendingAdmissions.begin());
            m_pendingAdmissions.push_back({cacheKey, source, width, height, png});
        }
        writeFailed(error);
        return;
    }
    stored = syncLedgerInTransaction(&error);
    bool replacing = false;
    std::int64_t replacedBytes = 0;
    std::int64_t rows = 0;
    std::int64_t bytes = 0;
    std::int64_t freedRows = 0;
    std::int64_t freedBytes = 0;
    std::unordered_map<int, ArtworkSizing::SizeSample> freedBySize;
    if (stored) {
        {
            auto stmt = m_db.prepare("SELECT blob_bytes FROM artwork_retention WHERE cache_key=?;");
            if (!stmt) {
                stored = false;
                error = {m_db.lastErrorCode(), stmt.error()};
            } else {
                SqlUtil::bindText(*stmt, 1, cacheKey);
                auto row = stmt->step();
                if (!row) {
                    stored = false;
                    error = {m_db.lastErrorCode(), row.error()};
                } else {
                    replacing = *row;
                    replacedBytes = replacing ? stmt->columnInt64(0) : 0;
                }
            }
        }
        rows = m_rows + (replacing ? 0 : 1);
        bytes = m_payloadBytes - replacedBytes + static_cast<std::int64_t>(png.size());
        // Recency goes first so eviction sees every hit of this turn.
        stored = stored && writePendingAccess(&error)
            && evict(rows, bytes, cacheKey, std::numeric_limits<std::int64_t>::max(), &freedRows, &freedBytes, &freedBySize,
                     &error);
        if (stored && (rows - freedRows > m_limits.rows || bytes - freedBytes > m_limits.payloadBytes)) {
            stored = false;
            error = {0, "Cannot enforce artwork cache budget"};
        }
        if (stored) {
            auto blobStmt = m_db.prepare(
                "INSERT INTO artwork_blobs(cache_key, source, width, height, format, data, updated_at) "
                "VALUES(?, ?, ?, ?, 0, ?, datetime('now')) "
                "ON CONFLICT(cache_key) DO UPDATE SET source=excluded.source, width=excluded.width, "
                "height=excluded.height, data=excluded.data, updated_at=excluded.updated_at;");
            if (!blobStmt) {
                stored = false;
                error = {m_db.lastErrorCode(), blobStmt.error()};
            } else {
                SqlUtil::bindText(*blobStmt, 1, cacheKey);
                blobStmt->bind(2, source);
                blobStmt->bind(3, width);
                blobStmt->bind(4, height);
                SqlUtil::bindBlob(*blobStmt, 5, png);
                if (auto res = blobStmt->exec(); !res) {
                    stored = false;
                    error = {m_db.lastErrorCode(), res.error()};
                }
            }
            if (stored) {
                auto retStmt = m_db.prepare(
                    "INSERT INTO artwork_retention VALUES(?, ?, ?) ON CONFLICT(cache_key) DO UPDATE SET "
                    "last_access=excluded.last_access, blob_bytes=excluded.blob_bytes;");
                if (!retStmt) {
                    stored = false;
                    error = {m_db.lastErrorCode(), retStmt.error()};
                } else {
                    SqlUtil::bindText(*retStmt, 1, cacheKey);
                    retStmt->bind(2, m_access + 1);
                    retStmt->bind(3, static_cast<std::int64_t>(png.size()));
                    if (auto res = retStmt->exec(); !res) {
                        stored = false;
                        error = {m_db.lastErrorCode(), res.error()};
                    }
                }
            }
        }
    }
    bool committed = false;
    if (stored) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), res.error()};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return;
    }
    ++m_access;
    m_pendingAccess.clear();
    m_rows = rows - freedRows;
    m_payloadBytes = bytes - freedBytes;
    if (source != kSourceExtension) {
        ArtworkSizing::SizeSample &admitted = m_sizes[width];
        admitted.covers += replacing ? 0 : 1;
        admitted.bytes += static_cast<std::int64_t>(png.size()) - replacedBytes;
    }
    for (const auto &[sz, freed] : freedBySize) {
        ArtworkSizing::SizeSample &sample = m_sizes[sz];
        sample.covers -= freed.covers;
        sample.bytes -= freed.bytes;
        if (sample.covers <= 0) m_sizes.erase(sz);
    }
    m_walDirty = true;
    scheduleMaintenance();
}

void ArtworkCacheWorker::scheduleMaintenance(int delayMs)
{
    if (m_stopping.load() || m_maintenanceScheduled || !m_persistent || !m_db.isOpen()) return;
    m_maintenanceScheduled = true;
    m_maintenanceTimer.start(delayMs);
}

bool ArtworkCacheWorker::checkpoint()
{
    if (!m_persistent || !m_db.isOpen()) return false;
    bool busy = false;
    bool ok = false;
    SqlError error;
    {
        auto stmt = m_db.prepare("PRAGMA wal_checkpoint(TRUNCATE);");
        if (!stmt) {
            error = {m_db.lastErrorCode(), stmt.error()};
        } else if (auto row = stmt->step(); !row) {
            error = {m_db.lastErrorCode(), row.error()};
        } else if (!*row) {
            error = {m_db.lastErrorCode(), "PRAGMA wal_checkpoint returned no row"};
        } else {
            busy = stmt->columnInt(0) != 0;
            ok = true;
        }
    }
    if (!ok) {
        if (error.isBusy()) return true;
        disablePersistence(error.text);
        return false;
    }
    if (!busy) m_walDirty = false;
    return busy;
}

void ArtworkCacheWorker::maintainStorage()
{
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    flushPendingAccess();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    retryPendingAdmissions();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    if (!refreshLedgerIfChanged()) return;
    applyBudget();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    const bool overBudget = trimBatch();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    emitUsageIfChanged();
    if (overBudget) scheduleMaintenance();
    std::int64_t freelistCount = 0;
    SqlError freelistError;
    {
        auto stmt = m_db.prepare("PRAGMA freelist_count;");
        if (!stmt) {
            freelistError = {m_db.lastErrorCode(), stmt.error()};
        } else if (auto row = stmt->step(); !row) {
            freelistError = {m_db.lastErrorCode(), row.error()};
        } else if (!*row) {
            freelistError = {m_db.lastErrorCode(), "PRAGMA freelist_count returned no row"};
        } else {
            freelistCount = stmt->columnInt64(0);
        }
    }
    if (freelistError.isValid()) {
        writeFailed(freelistError);
        return;
    }
    const std::int64_t batch = std::min(freelistCount, kReclaimPagesPerPass);
    // Relocating pages writes the WAL, so reclamation waits out the brake with admission.
    const bool reclaim = batch > 0 && !walOverBrake();
    if (reclaim) {
        SqlError error;
        if (!beginWrite(&error)) {
            writeFailed(error);
            return;
        }
        bool reclaimed = true;
        {
            auto stmt = m_db.prepare("PRAGMA incremental_vacuum(1);");
            if (!stmt) {
                reclaimed = false;
                error = {m_db.lastErrorCode(), stmt.error()};
            } else {
                for (std::int64_t page = 0; page < batch && reclaimed; ++page) {
                    stmt->reset();
                    if (auto res = stmt->exec(); !res) {
                        reclaimed = false;
                        error = {m_db.lastErrorCode(), res.error()};
                    }
                }
            }
        }
        bool committed = false;
        if (reclaimed) {
            if (auto res = m_db.exec("COMMIT;"); res) {
                committed = true;
            } else {
                error = {m_db.lastErrorCode(), res.error()};
            }
        }
        if (!committed) {
            (void)m_db.exec("ROLLBACK;");
            writeFailed(error);
            return;
        }
        m_walDirty = true;
    }
    // Hits and admissions leave their WAL to an idle checkpoint; reclamation,
    // pending free pages and a large WAL are checkpointed at once.
    const bool walLarge = fileSizeOrZero(m_dbPath + "-wal") >= m_limits.walBytes / 4;
    if (!reclaim && batch == 0 && !walLarge) {
        if (m_walDirty && m_persistent && m_db.isOpen()) {
            m_checkpointTimer.start(kIdleCheckpointMs);
        }
        return;
    }
    m_checkpointTimer.stop();
    const bool busy = checkpoint();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    bool morePages = false;
    SqlError morePagesError;
    {
        auto stmt = m_db.prepare("PRAGMA freelist_count;");
        if (!stmt) {
            morePagesError = {m_db.lastErrorCode(), stmt.error()};
        } else if (auto row = stmt->step(); !row) {
            morePagesError = {m_db.lastErrorCode(), row.error()};
        } else if (!*row) {
            morePagesError = {m_db.lastErrorCode(), "PRAGMA freelist_count returned no row"};
        } else {
            morePages = stmt->columnInt64(0) > 0;
        }
    }
    if (morePagesError.isValid()) {
        writeFailed(morePagesError);
        return;
    }
    // Reclaimed pages lower the file below the limit SQLite last kept.
    if (!morePages && !applyFileLimit()) return;
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    if (busy || morePages) scheduleMaintenance(busy ? kCheckpointRetryMs : 0);
}

ArtworkCache::ArtworkCache(std::string dbPath)
    : m_ownerLoop(&muzaiten::native::EventLoop::requireCurrent())
{
    attach(std::make_unique<ArtworkCacheWorker>(std::move(dbPath)));
}

ArtworkCache::ArtworkCache(std::string dbPath, ArtworkRetentionLimits limits)
    : m_ownerLoop(&muzaiten::native::EventLoop::requireCurrent())
{
    attach(std::make_unique<ArtworkCacheWorker>(std::move(dbPath), limits));
}

void ArtworkCache::attach(std::unique_ptr<ArtworkCacheWorker> worker)
{
    m_worker = std::move(worker);
    const auto token = m_alive.token();
    auto *loop = m_ownerLoop;
    m_worker->cacheUnavailable.connect(token, [this, loop, token](std::string path, std::string error) {
        muzaiten::native::postGuarded(*loop, token, [this, path = std::move(path), error = std::move(error)]() mutable {
            cacheUnavailable(std::move(path), std::move(error));
        });
    });
    m_worker->artworkReady.connect(token, [this, loop, token](std::string t, ArtworkImage image, std::uint64_t generation) {
        muzaiten::native::postGuarded(*loop, token, [this, t = std::move(t), image = std::move(image), generation]() mutable {
            artworkReady(std::move(t), std::move(image), generation);
        });
    });
    m_worker->artworkMissing.connect(token, [this, loop, token](std::string t, std::uint64_t generation) {
        muzaiten::native::postGuarded(*loop, token, [this, t = std::move(t), generation]() mutable {
            artworkMissing(std::move(t), generation);
        });
    });
    m_worker->artworkPngReady.connect(token, [this, loop, token](std::string t, std::string cacheKey, int width, int height,
                                                                 std::vector<std::uint8_t> png, std::uint64_t generation) {
        muzaiten::native::postGuarded(*loop, token, [this, t = std::move(t), cacheKey = std::move(cacheKey),
                                                     width, height, png = std::move(png), generation]() mutable {
            artworkPngReady(std::move(t), std::move(cacheKey), width, height, std::move(png), generation);
        });
    });
    m_worker->artworkPngMissing.connect(token, [this, loop, token](std::string t, std::uint64_t generation) {
        muzaiten::native::postGuarded(*loop, token, [this, t = std::move(t), generation]() mutable {
            artworkPngMissing(std::move(t), generation);
        });
    });
    m_worker->extensionRenditionReady.connect(token, [this, loop, token](std::string route, std::uint64_t t, ArtworkImage image) {
        muzaiten::native::postGuarded(*loop, token, [this, route = std::move(route), t, image = std::move(image)]() mutable {
            extensionRenditionReady(std::move(route), t, std::move(image));
        });
    });
    m_worker->extensionRenditionPngReady.connect(token, [this, loop, token](std::string route, std::uint64_t t, std::string cacheKey,
                                                                            int width, int height, std::vector<std::uint8_t> png) {
        muzaiten::native::postGuarded(*loop, token, [this, route = std::move(route), t, cacheKey = std::move(cacheKey),
                                                     width, height, png = std::move(png)]() mutable {
            extensionRenditionPngReady(std::move(route), t, std::move(cacheKey), width, height, std::move(png));
        });
    });
    m_worker->usageChanged.connect(token, [this, loop, token](ArtworkCacheUsage u) {
        muzaiten::native::postGuarded(*loop, token, [this, u = std::move(u)]() mutable {
            usageChanged(std::move(u));
        });
    });
    m_worker->stopped.connect(token, [this, loop, token]() {
        muzaiten::native::postGuarded(*loop, token, [this]() {
            stopped();
        });
    });
}

ArtworkCache::~ArtworkCache()
{
    m_alive.invalidate();
    beginShutdown();
    m_worker.reset();
}

void ArtworkCache::setBudgetInputs(const ArtworkBudgetInputs &inputs)
{
    if (m_worker && !m_stopping.load()) m_worker->setBudgetInputs(inputs);
}

void ArtworkCache::requestUsage()
{
    if (m_worker && !m_stopping.load()) m_worker->requestUsage();
}

void ArtworkCache::requestArtwork(const std::string &token, const std::string &directory,
                                  const std::string &filePath, int pixelSize, std::uint64_t generation)
{
    if (m_worker && !m_stopping.load()) m_worker->requestArtwork(token, directory, filePath, pixelSize, generation);
}

void ArtworkCache::requestArtworkPng(const std::string &token, const std::string &directory,
                                     const std::string &filePath, int pixelSize, std::uint64_t generation)
{
    if (m_worker && !m_stopping.load()) m_worker->requestArtworkPng(token, directory, filePath, pixelSize, generation);
}

void ArtworkCache::reportStatus()
{
    if (m_worker && !m_stopping.load()) m_worker->reportStatus();
}

void ArtworkCache::lookupExtensionRendition(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key)
{
    if (!m_worker || m_stopping.load()) {
        extensionRenditionReady(route, token, {});
        return;
    }
    m_worker->lookupExtensionRendition(std::move(route), token, key);
}

void ArtworkCache::lookupExtensionRenditionPng(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key)
{
    if (!m_worker || m_stopping.load()) {
        extensionRenditionPngReady(route, token, {}, 0, 0, {});
        return;
    }
    m_worker->lookupExtensionRenditionPng(std::move(route), token, key);
}

void ArtworkCache::storeExtensionRendition(const ExtensionArtworkCacheKey &key, const ArtworkImage &image)
{
    if (m_worker && !m_stopping.load()) m_worker->storeExtensionRendition(key, image);
}

void ArtworkCache::storeExtensionRenditionRgba(const ExtensionArtworkCacheKey &key, int side,
                                               const std::vector<std::uint8_t> &rgba)
{
    if (m_worker && !m_stopping.load()) m_worker->storeExtensionRenditionRgba(key, side, rgba);
}

void ArtworkCache::releaseCacheMemory()
{
    if (m_worker && !m_stopping.load()) m_worker->releaseCacheMemory();
}

void ArtworkCache::clearCache()
{
    if (m_worker && !m_stopping.load()) m_worker->clearCache();
}

void ArtworkCache::beginShutdown()
{
    if (m_stopping.exchange(true)) return;
    if (m_worker) m_worker->beginShutdown();
    else muzaiten::native::postGuarded(*m_ownerLoop, m_alive.token(), [this] { stopped(); });
}
