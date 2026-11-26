#include "domain/HistoryStore.h"

#include "app/StorePathChecks.h"
#include "domain/LegacyPreparation.h"
#include "musicdata/Cbor.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"

#include <QFile>
#include <QUrl>

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <set>
#include <span>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace muzaiten::domain {
namespace {
namespace fs = std::filesystem;
using musicdata::TypeId;

QString displayPath(const fs::path &path)
{
    return QFile::decodeName(path.c_str());
}

fs::path checkedDirectory(const QString &name, const fs::path &root)
{
    const auto path = StorePaths::contained(name, root);
    if (name.isEmpty() || StorePaths::absolute(name) != path || displayPath(path) != name)
        throw StorePaths::Refusal(name, QStringLiteral("Core directory must use its canonical path"));
    return path;
}

void checkPrivateDirectories(const fs::path &root, const fs::path &directory)
{
    for (auto path = directory;; path = path.parent_path()) {
        struct stat info {};
        const int result = ::lstat(path.c_str(), &info);
        if ((result == 0 && (!S_ISDIR(info.st_mode) || info.st_uid != geteuid()
                                || (info.st_mode & (S_IWGRP | S_IWOTH))))
            || (result != 0 && errno != ENOENT)) {
            throw StorePaths::Refusal(displayPath(path), QStringLiteral("Core directory is not private"));
        }
        if (path == root)
            return;
    }
}

std::pair<fs::path, fs::path> checkedProfileData(const AppPaths::Profile &profile)
{
    if (profile.root.isEmpty()) {
        const auto data = StorePaths::ordinaryDataRoot(profile);
        return {data, data};
    }
    const auto root = StorePaths::isolatedRoot(profile);
    checkedDirectory(profile.root, root);
    const auto data = checkedDirectory(profile.data, root);
    if (data == root)
        throw StorePaths::Refusal(profile.data, QStringLiteral("Core data must be below the isolated root"));
    for (const auto &category : {profile.state, profile.cache, profile.config}) {
        const auto sibling = checkedDirectory(category, root);
        if (StorePaths::within(data, sibling) || StorePaths::within(sibling, data))
            throw StorePaths::Refusal(category, QStringLiteral("Core data overlaps another profile category"));
        checkPrivateDirectories(root, sibling);
    }
    return {root, data};
}
CoreResult<fs::path> generationPointerFile(const AppPaths::Profile &profile, const char *name,
    const QString &aliasMessage)
{
    try {
        const auto [root, data] = checkedProfileData(profile);
        const auto generations = data / "generations";
        checkedDirectory(displayPath(generations), data);
        checkPrivateDirectories(root, generations);
        const auto file = generations / name;
        const auto text = displayPath(file);
        const auto resolved = StorePaths::contained(text, data);
        if (StorePaths::absolute(text) != resolved)
            throw StorePaths::Refusal(text, aliasMessage);
        return file;
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<SelectedGenerationRecord> readGenerationPointer(const AppPaths::Profile &profile, const char *name,
    const QString &aliasMessage, const char *missingMessage, const char *label)
{
    const auto path = generationPointerFile(profile, name, aliasMessage);
    if (!path) return std::unexpected(path.error());
    const int fd = ::open(path->c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT)
            return std::unexpected(CoreError{CoreErrorCode::Unopened, missingMessage});
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            std::string("Cannot open ") + label});
    }
    struct Guard {
        int descriptor;
        ~Guard() { ::close(descriptor); }
    } guard{fd};

    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || info.st_nlink != 1 || (info.st_mode & 077) || info.st_size <= 0 || info.st_size > 4096)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, std::string("Invalid ") + label});

    musicdata::Bytes raw(static_cast<std::size_t>(info.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            return std::unexpected(CoreError{CoreErrorCode::Storage, std::string("Cannot read ") + label});
        offset += static_cast<std::size_t>(count);
    }

    try {
        using namespace musicdata;
        const auto saved = decodeRecord(raw, 4096);
        const auto *entries = std::get_if<Value::Map>(&saved.data);
        if (!entries)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, std::string("Malformed ") + label});
        const auto findMember = [&](std::string_view key) -> const Value * {
            for (const auto &[k, v] : *entries) {
                if (const auto *entryName = std::get_if<std::string>(&k.data); entryName && *entryName == key)
                    return &v;
            }
            return nullptr;
        };
        const auto textOf = [&](std::string_view key) -> std::string_view {
            if (const auto *val = findMember(key)) {
                if (const auto *s = std::get_if<std::string>(&val->data)) return *s;
            }
            return {};
        };
        const auto *versionVal = findMember("version");
        const auto *version = versionVal ? std::get_if<std::uint64_t>(&versionVal->data) : nullptr;
        const auto genText = textOf("generation");
        const auto operation = textOf("operation");
        const auto priorText = textOf("prior_generation");
        if (!version || *version != 1)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, std::string("Unsupported ") + label});
        const auto generation = GenerationId::parse(genText);
        if (!generation) return std::unexpected(generation.error());
        if (!priorText.empty()) {
            const auto prior = GenerationId::parse(priorText);
            if (!prior || prior->text() == generation->text())
                return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid prior generation in selection pointer"});
        }
        if (operation.size() > 128)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid operation ID in selection pointer"});

        Value::Map expectedEntries;
        expectedEntries.emplace_back(Value{std::string("version")}, Value{std::uint64_t(1)});
        expectedEntries.emplace_back(Value{std::string("generation")}, Value{generation->text()});
        if (!operation.empty())
            expectedEntries.emplace_back(Value{std::string("operation")}, Value{std::string(operation)});
        if (!priorText.empty())
            expectedEntries.emplace_back(Value{std::string("prior_generation")}, Value{std::string(priorText)});
        if (!std::ranges::equal(encodeRecord(Value{std::move(expectedEntries)}), raw))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, std::string("Non-canonical ") + label});

        return SelectedGenerationRecord{*generation, std::string(operation), std::string(priorText)};
    } catch (const musicdata::CodecError &error) {
        return std::unexpected(CoreError{CoreErrorCode::Rejected, error.what()});
    }
}

struct SqliteConnection {
    fs::path scratchDir;
    sqlite3 *db = nullptr;

    void reset()
    {
        if (db) {
            sqlite3_close_v2(db);
            db = nullptr;
        }
        if (!scratchDir.empty()) {
            const auto base = scratchDir / "store.sqlite";
            for (const auto *suffix : {"", "-journal", "-wal", "-shm"})
                (void)::unlink((base.native() + suffix).c_str());
            (void)::rmdir(scratchDir.c_str());
            scratchDir.clear();
        }
    }

    ~SqliteConnection() { reset(); }
    SqliteConnection(const SqliteConnection &) = delete;
    SqliteConnection &operator=(const SqliteConnection &) = delete;
    SqliteConnection() = default;
};

struct SqliteStatement {
    sqlite3_stmt *stmt = nullptr;
    ~SqliteStatement() { if (stmt) sqlite3_finalize(stmt); }
    SqliteStatement(const SqliteStatement &) = delete;
    SqliteStatement &operator=(const SqliteStatement &) = delete;
    SqliteStatement() = default;
};

bool statUnchanged(const struct stat &before, const struct stat &after)
{
    return before.st_dev == after.st_dev && before.st_ino == after.st_ino
        && before.st_size == after.st_size && before.st_mode == after.st_mode
        && before.st_mtim.tv_sec == after.st_mtim.tv_sec
        && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec;
}

bool copyStoreFileToScratch(const fs::path &source, const struct stat &expectedStat, const fs::path &destination)
{
    const int src = ::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (src < 0) return false;
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } srcGuard{src};

    struct stat openedStat{};
    if (::fstat(src, &openedStat) != 0 || !statUnchanged(expectedStat, openedStat))
        return false;

    const int dst = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (dst < 0) return false;
    FdGuard dstGuard{dst};

    std::array<char, 65536> buffer{};
    std::uint64_t copied = 0;
    const auto expectedBytes = static_cast<std::uint64_t>(expectedStat.st_size);
    while (copied < expectedBytes) {
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), expectedBytes - copied));
        const auto count = ::pread(src, buffer.data(), chunk, static_cast<off_t>(copied));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        for (ssize_t written = 0; written < count;) {
            const auto out = ::write(dst, buffer.data() + written, static_cast<std::size_t>(count - written));
            if (out < 0 && errno == EINTR) continue;
            if (out <= 0) return false;
            written += out;
        }
        copied += static_cast<std::uint64_t>(count);
    }
    char extra = 0;
    return ::pread(src, &extra, 1, static_cast<off_t>(copied)) == 0;
}

bool hasSqliteMagicHeader(const fs::path &file, const struct stat &expectedStat)
{
    if (expectedStat.st_size < 100) return false;
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } guard{fd};
    struct stat openedStat{};
    if (::fstat(fd, &openedStat) != 0 || !statUnchanged(expectedStat, openedStat))
        return false;
    std::array<char, 16> magic{};
    std::size_t offset = 0;
    while (offset < magic.size()) {
        const auto count = ::pread(fd, magic.data() + offset, magic.size() - offset, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<std::size_t>(count);
    }
    constexpr std::string_view expected("SQLite format 3\0", 16);
    return std::ranges::equal(expected, magic);
}

bool openRecoveredScratchSqlite(const fs::path &file, const struct stat &mainInfo,
    const std::optional<struct stat> &journalInfo, const std::optional<struct stat> &walInfo,
    std::uint32_t expectedAppId, SqliteConnection &out)
{
    out.reset();
    constexpr std::uint64_t maxCopyBytes = 1ULL << 30;
    const std::uint64_t totalBytes = static_cast<std::uint64_t>(mainInfo.st_size)
        + (journalInfo ? static_cast<std::uint64_t>(journalInfo->st_size) : 0)
        + (walInfo ? static_cast<std::uint64_t>(walInfo->st_size) : 0);
    if (totalBytes > maxCopyBytes || !hasSqliteMagicHeader(file, mainInfo))
        return false;

    fs::path tempBase;
    try {
        tempBase = fs::temp_directory_path();
    } catch (const fs::filesystem_error &) {
        tempBase = "/tmp";
    }
    std::string dirTemplate = (tempBase / "muzaiten-id-XXXXXX").native();
    std::vector<char> mutableTemplate(dirTemplate.begin(), dirTemplate.end());
    mutableTemplate.push_back('\0');
    if (!::mkdtemp(mutableTemplate.data()))
        return false;
    out.scratchDir = fs::path(mutableTemplate.data());

    const auto scratchDb = out.scratchDir / "store.sqlite";
    const auto journalFile = fs::path(file.native() + "-journal");
    const auto walFile = fs::path(file.native() + "-wal");
    if (!copyStoreFileToScratch(file, mainInfo, scratchDb)) {
        out.reset();
        return false;
    }
    if (journalInfo && !copyStoreFileToScratch(journalFile, *journalInfo, fs::path(scratchDb.native() + "-journal"))) {
        out.reset();
        return false;
    }
    if (walInfo && !copyStoreFileToScratch(walFile, *walInfo, fs::path(scratchDb.native() + "-wal"))) {
        out.reset();
        return false;
    }

    try {
        const auto afterMain = StorePaths::privateFile(file);
        const auto afterJournal = StorePaths::privateFile(journalFile);
        const auto afterWal = StorePaths::privateFile(walFile);
        if (!afterMain || !statUnchanged(mainInfo, *afterMain)
            || journalInfo.has_value() != afterJournal.has_value()
            || (journalInfo && !statUnchanged(*journalInfo, *afterJournal))
            || walInfo.has_value() != afterWal.has_value()
            || (walInfo && !statUnchanged(*walInfo, *afterWal))) {
            out.reset();
            return false;
        }
    } catch (const StorePaths::Refusal &) {
        out.reset();
        return false;
    }

    int flags = SQLITE_OPEN_READWRITE;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    if (sqlite3_open_v2(scratchDb.c_str(), &out.db, flags, nullptr) != SQLITE_OK || !out.db) {
        out.reset();
        return false;
    }
    if (sqlite3_busy_timeout(out.db, 1500) != SQLITE_OK
        || sqlite3_db_config(out.db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK
        || sqlite3_db_config(out.db, SQLITE_DBCONFIG_DQS_DML, 0, nullptr) != SQLITE_OK) {
        out.reset();
        return false;
    }
    // Reading application_id on the read-write scratch copy rolls back any hot
    // rollback journal or recovers an uncheckpointed WAL without touching the real store.
    {
        SqliteStatement appCheck;
        if (sqlite3_prepare_v3(out.db, "PRAGMA application_id", -1, SQLITE_PREPARE_NO_VTAB, &appCheck.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(appCheck.stmt) != SQLITE_ROW) {
            out.reset();
            return false;
        }
        const auto appRow = sqlite3_column_int64(appCheck.stmt, 0);
        if (appRow < 0 || static_cast<std::uint64_t>(appRow) != expectedAppId) {
            out.reset();
            return false;
        }
    }
    {
        SqliteStatement integrity;
        if (sqlite3_prepare_v3(out.db, "PRAGMA quick_check", -1, SQLITE_PREPARE_NO_VTAB, &integrity.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(integrity.stmt) != SQLITE_ROW) {
            out.reset();
            return false;
        }
        const auto *okText = reinterpret_cast<const char *>(sqlite3_column_text(integrity.stmt, 0));
        const int okLen = sqlite3_column_bytes(integrity.stmt, 0);
        if (sqlite3_column_type(integrity.stmt, 0) != SQLITE_TEXT || !okText || okLen != 2
            || std::string_view(okText, 2) != "ok" || sqlite3_step(integrity.stmt) != SQLITE_DONE) {
            out.reset();
            return false;
        }
    }
    if (sqlite3_exec(out.db, "PRAGMA query_only=ON;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        out.reset();
        return false;
    }
    return true;
}

bool checkSqliteApplicationId(const fs::path &file, std::uint32_t expectedAppId)
{
    auto *vfs = sqlite3_vfs_find(nullptr);
    if (!vfs) return false;
    auto name = file.native();
    name.append(3, '\0');
    const auto dispose = [](sqlite3_file *raw) {
        if (raw && raw->pMethods) raw->pMethods->xClose(raw);
        sqlite3_free(raw);
    };
    std::unique_ptr<sqlite3_file, decltype(dispose)> raw(
        static_cast<sqlite3_file *>(sqlite3_malloc(vfs->szOsFile)), dispose);
    if (!raw) return false;
    raw->pMethods = nullptr;
    int flags = SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_READONLY;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    if (vfs->xOpen(vfs, name.c_str(), raw.get(), flags, nullptr) != SQLITE_OK)
        return false;
    std::array<unsigned char, 100> header{};
    if (raw->pMethods->xRead(raw.get(), header.data(), static_cast<int>(header.size()), 0) != SQLITE_OK)
        return false;
    constexpr std::string_view magic("SQLite format 3\0", 16);
    if (!std::ranges::equal(magic, std::span(header).first(16)))
        return false;
    std::uint32_t appId = 0;
    for (const auto byte : std::span(header).subspan(68, 4))
        appId = (appId << 8) | static_cast<std::uint32_t>(byte);
    return appId == expectedAppId;
}

bool openReadOnlySqlite(const fs::path &file, std::uint32_t expectedAppId, SqliteConnection &out)
{
    out.reset();
    std::optional<struct stat> mainInfo;
    std::optional<struct stat> journalInfo;
    std::optional<struct stat> walInfo;
    try {
        mainInfo = StorePaths::privateFile(file);
        journalInfo = StorePaths::privateFile(file.native() + "-journal");
        walInfo = StorePaths::privateFile(file.native() + "-wal");
        (void)StorePaths::privateFile(file.native() + "-shm");
    } catch (const StorePaths::Refusal &) {
        return false;
    }
    if (!mainInfo)
        return false;
    if (journalInfo.has_value() || walInfo.has_value())
        return openRecoveredScratchSqlite(file, *mainInfo, journalInfo, walInfo, expectedAppId, out);

    if (checkSqliteApplicationId(file, expectedAppId)) {
        const auto encoded = QUrl::toPercentEncoding(displayPath(file), "/");
        const std::string uri = "file:" + encoded.toStdString() + "?mode=ro&immutable=1";
        int flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_URI;
#ifdef SQLITE_OPEN_NOFOLLOW
        flags |= SQLITE_OPEN_NOFOLLOW;
#endif
        if (sqlite3_open_v2(uri.c_str(), &out.db, flags, nullptr) == SQLITE_OK && out.db
            && sqlite3_busy_timeout(out.db, 1500) == SQLITE_OK
            && sqlite3_db_config(out.db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) == SQLITE_OK
            && sqlite3_db_config(out.db, SQLITE_DBCONFIG_DQS_DML, 0, nullptr) == SQLITE_OK
            && sqlite3_exec(out.db, "PRAGMA query_only=ON;", nullptr, nullptr, nullptr) == SQLITE_OK) {
            SqliteStatement appCheck;
            if (sqlite3_prepare_v3(out.db, "PRAGMA application_id", -1, SQLITE_PREPARE_NO_VTAB, &appCheck.stmt, nullptr) == SQLITE_OK
                && sqlite3_step(appCheck.stmt) == SQLITE_ROW) {
                const auto appRow = sqlite3_column_int64(appCheck.stmt, 0);
                if (appRow >= 0 && static_cast<std::uint64_t>(appRow) == expectedAppId)
                    return true;
            }
        }
        out.reset();
    }
    return false;
}

bool columnTextEquals(sqlite3_stmt *stmt, int col, std::string_view expected)
{
    if (sqlite3_column_type(stmt, col) != SQLITE_TEXT) return false;
    const auto *raw = reinterpret_cast<const char *>(sqlite3_column_text(stmt, col));
    const int len = sqlite3_column_bytes(stmt, col);
    if (!raw || len < 0) return false;
    return std::string_view(raw, static_cast<std::size_t>(len)) == expected;
}

bool verifyInstalledPairIdentity(const fs::path &coreFile, const fs::path &historyFile,
    std::string_view expectedGeneration, std::string_view expectedListener,
    std::string_view expectedCoreOrigin, std::string_view expectedHistoryOrigin)
{
    constexpr std::uint32_t coreApplicationId = 0x4d5a434f;
    constexpr std::uint32_t historyApplicationId = 0x4d5a4849;

    SqliteConnection coreDb;
    if (!openReadOnlySqlite(coreFile, coreApplicationId, coreDb))
        return false;
    {
        SqliteStatement row;
        if (sqlite3_prepare_v2(coreDb.db,
                "SELECT local_generation,listener_id,writer_origin FROM core_meta WHERE singleton=1",
                -1, &row.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(row.stmt) != SQLITE_ROW)
            return false;
        if (!columnTextEquals(row.stmt, 0, expectedGeneration)
            || !columnTextEquals(row.stmt, 1, expectedListener)
            || !columnTextEquals(row.stmt, 2, expectedCoreOrigin))
            return false;
    }

    SqliteConnection historyDb;
    if (!openReadOnlySqlite(historyFile, historyApplicationId, historyDb))
        return false;
    {
        SqliteStatement row;
        if (sqlite3_prepare_v2(historyDb.db,
                "SELECT local_generation,listener_id,writer_origin,core_writer_origin FROM history_meta WHERE singleton=1",
                -1, &row.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(row.stmt) != SQLITE_ROW)
            return false;
        if (!columnTextEquals(row.stmt, 0, expectedGeneration)
            || !columnTextEquals(row.stmt, 1, expectedListener)
            || !columnTextEquals(row.stmt, 2, expectedHistoryOrigin)
            || !columnTextEquals(row.stmt, 3, expectedCoreOrigin))
            return false;
    }
    return true;
}

bool isRecognizedAncestorStoreEntry(std::string_view name)
{
    for (const std::string_view base : {"core.sqlite", "history.sqlite"}) {
        if (name == base) return true;
        if (name.starts_with(base)) {
            const auto suffix = name.substr(base.size());
            if (suffix == "-wal" || suffix == "-shm" || suffix == "-journal" || suffix == ".lock"
                || suffix == ".accepted" || suffix.starts_with(".accepted.") || suffix.starts_with("-mj"))
                return true;
        }
    }
    return false;
}

bool verifyFreshRestoreRootStores(const fs::path &coreFile, const fs::path &historyFile,
    const FreshRestoreSelectionReceipt &restored)
{
    return verifyInstalledPairIdentity(coreFile, historyFile, restored.installedGeneration.text(),
        restored.localListener, restored.coreOrigin, restored.historyOrigin);
}
}

GenerationId GenerationId::mint()
{
    return GenerationId(TypeId::mint("localgen").format());
}

CoreResult<GenerationId> GenerationId::parse(std::string_view value)
{
    try {
        const auto decoded = TypeId::parse(value);
        if (decoded.prefix == "localgen" && decoded.uuid[6] >> 4 == 7
            && decoded.uuid[8] >> 6 == 2 && decoded.format() == value)
            return GenerationId(std::string(value));
    } catch (const musicdata::CodecError &) {
    }
    return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid local generation ID"});
}

bool isCanonicalTypeId(std::string_view value, std::string_view expectedPrefix)
{
    try {
        const auto decoded = TypeId::parse(value);
        return decoded.prefix == expectedPrefix && decoded.format() == value;
    } catch (const musicdata::CodecError &) {
        return false;
    }
}

bool isConsistentActivationReconciliation(std::string_view reconciliation,
    std::string_view reconciledListener, std::string_view explicitListener)
{
    if (reconciliation == "link")
        return !reconciledListener.empty() && (explicitListener.empty() || reconciledListener == explicitListener);
    if (reconciliation == "none")
        return reconciledListener.empty();
    if (reconciliation == "keep-separate")
        return reconciledListener.empty() && explicitListener.empty();
    return false;
}

bool isCanonicalReceiptLineage(std::string_view sourceInstallation,
    std::string_view sourceCoreOrigin, std::string_view sourceHistoryOrigin,
    std::string_view installedInstallation,
    std::string_view installedCoreOrigin, std::string_view installedHistoryOrigin,
    std::string_view pointGeneration)
{
    return GenerationId::parse(sourceInstallation).has_value()
        && GenerationId::parse(installedInstallation).has_value()
        && isCanonicalTypeId(pointGeneration, "generation")
        && isCanonicalTypeId(sourceCoreOrigin, "origin")
        && isCanonicalTypeId(sourceHistoryOrigin, "origin")
        && sourceCoreOrigin != sourceHistoryOrigin
        && isCanonicalTypeId(installedCoreOrigin, "origin")
        && isCanonicalTypeId(installedHistoryOrigin, "origin")
        && installedCoreOrigin != installedHistoryOrigin
        && installedCoreOrigin != sourceCoreOrigin
        && installedCoreOrigin != sourceHistoryOrigin
        && installedHistoryOrigin != sourceCoreOrigin
        && installedHistoryOrigin != sourceHistoryOrigin;
}

CoreResult<CorePath> CorePath::checked(const AppPaths::Profile &profile, const GenerationId &generation,
    const QString &explicitFile)
{
    if (const auto valid = GenerationId::parse(generation.text()); !valid)
        return std::unexpected(valid.error());
    try {
        const auto [root, data] = checkedProfileData(profile);
        const auto directory = data / "generations" / generation.text();
        checkedDirectory(displayPath(directory), data);
        checkPrivateDirectories(root, directory);
        const auto file = directory / "core.sqlite";
        if (!explicitFile.isEmpty() && explicitFile != displayPath(file))
            throw StorePaths::Refusal(explicitFile, QStringLiteral("Explicit Core path differs from the selected generation"));
        StorePaths::checkDatabase(displayPath(file), data, true);
        return CorePath(profile, generation, file);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<CorePath> CorePath::checkedStaging(const AppPaths::Profile &profile, const GenerationId &generation,
    std::string_view stageDirectory)
{
    const auto valid = GenerationId::parse(generation.text());
    if (!valid)
        return std::unexpected(valid.error());
    const std::string expectedStage = ".muzaiten-stage-" + valid->text();
    if (stageDirectory != expectedStage)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid activation staging directory name"});
    try {
        const auto [root, data] = checkedProfileData(profile);
        const auto directory = data / "generations" / expectedStage;
        checkedDirectory(displayPath(directory), data);
        checkPrivateDirectories(root, directory);
        const auto file = directory / "core.sqlite";
        StorePaths::checkDatabase(displayPath(file), data, true);
        return CorePath(profile, generation, file, StageKind::UsedGeneration);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<CorePath> CorePath::checkedFreshStaging(const AppPaths::Profile &profile, const GenerationId &generation)
{
    const auto valid = GenerationId::parse(generation.text());
    if (!valid)
        return std::unexpected(valid.error());
    if (profile.root.isEmpty())
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Fresh restore staging requires an isolated profile"});
    try {
        const auto [root, data] = checkedProfileData(profile);
        const std::string expectedRoot = ".muzaiten-restore-" + valid->text();
        if (root.filename().string() != expectedRoot)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid fresh restore staging directory name"});
        const auto directory = data / "generations" / valid->text();
        checkedDirectory(displayPath(directory), data);
        checkPrivateDirectories(root, directory);
        const auto file = directory / "core.sqlite";
        StorePaths::checkDatabase(displayPath(file), data, true);
        return CorePath(profile, generation, file, StageKind::FreshProfile);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<void> CorePath::recheck() const
{
    if (stageKind == StageKind::UsedGeneration) {
        const auto verified = checkedStaging(profile, generation, file.parent_path().filename().string());
        if (!verified) return std::unexpected(verified.error());
        if (verified->file != file)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Staging Core path changed"});
        return {};
    }
    if (stageKind == StageKind::FreshProfile) {
        const auto verified = checkedFreshStaging(profile, generation);
        if (!verified) return std::unexpected(verified.error());
        if (verified->file != file)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Staging Core path changed"});
        return {};
    }
    const auto verified = checked(profile, generation, displayPath(file));
    if (!verified) return std::unexpected(verified.error());
    return {};
}

CoreResult<fs::path> HistoryPath::selectedFile(const AppPaths::Profile &profile)
{
    return generationPointerFile(profile, "selected.cbor",
        QStringLiteral("Selected generation pointer uses an alias"));
}

CoreResult<SelectedGenerationRecord> HistoryPath::readSelectedGeneration(const AppPaths::Profile &profile)
{
    return readGenerationPointer(profile, "selected.cbor",
        QStringLiteral("Selected generation pointer uses an alias"),
        "No selected store generation is configured",
        "selected store generation pointer");
}

CoreResult<SelectedGenerationRecord> HistoryPath::readLegacyRollback(const AppPaths::Profile &profile)
{
    return readGenerationPointer(profile, legacyRollbackName,
        QStringLiteral("Legacy rollback receipt uses an alias"),
        "No legacy rollback receipt is configured",
        "legacy rollback receipt");
}

CoreResult<ActivationSelectionReceipt> HistoryPath::readActivationSelectionReceipt(
    const AppPaths::Profile &profile, const GenerationId &generation)
{
    const auto validGen = GenerationId::parse(generation.text());
    if (!validGen) return std::unexpected(validGen.error());
    fs::path dirPath;
    try {
        const auto [root, data] = checkedProfileData(profile);
        const auto generations = data / "generations";
        checkedDirectory(displayPath(generations), data);
        checkPrivateDirectories(root, generations);
        dirPath = generations / validGen->text();
        checkedDirectory(displayPath(dirPath), data);
        checkPrivateDirectories(root, dirPath);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }

    struct Guard {
        int descriptor;
        ~Guard() { if (descriptor >= 0) ::close(descriptor); }
    };
    const Guard dirFd{::open(dirPath.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    if (dirFd.descriptor < 0) {
        if (errno == ENOENT)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected generation directory does not exist"});
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open activation generation directory"});
    }
    struct stat dirInfo{};
    if (::fstat(dirFd.descriptor, &dirInfo) != 0 || !S_ISDIR(dirInfo.st_mode)
        || dirInfo.st_uid != geteuid() || (dirInfo.st_mode & 077))
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid activation generation directory"});

    const Guard fileFd{::openat(dirFd.descriptor, "activation-receipt.cbor",
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (fileFd.descriptor < 0) {
        if (errno == ENOENT)
            return std::unexpected(CoreError{CoreErrorCode::Unopened, "Missing activation receipt"});
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open activation receipt"});
    }
    struct stat fileInfo{};
    if (::fstat(fileFd.descriptor, &fileInfo) != 0 || !S_ISREG(fileInfo.st_mode)
        || fileInfo.st_uid != geteuid() || fileInfo.st_nlink != 1 || (fileInfo.st_mode & 077)
        || fileInfo.st_size <= 0 || fileInfo.st_size > 8192)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid activation receipt"});

    musicdata::Bytes raw(static_cast<std::size_t>(fileInfo.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fileFd.descriptor, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            return std::unexpected(CoreError{CoreErrorCode::Storage, "Cannot read activation receipt"});
        offset += static_cast<std::size_t>(count);
    }

    try {
        using namespace musicdata;
        const auto saved = decodeRecord(raw, 32768);
        const auto *entries = std::get_if<Value::Map>(&saved.data);
        if (!entries)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Malformed activation receipt"});
        const auto findMember = [&](std::string_view key) -> const Value * {
            for (const auto &[k, v] : *entries) {
                if (const auto *entryName = std::get_if<std::string>(&k.data); entryName && *entryName == key)
                    return &v;
            }
            return nullptr;
        };
        const auto requiredText = [&](std::string_view key) -> const std::string * {
            const auto *val = findMember(key);
            return val ? std::get_if<std::string>(&val->data) : nullptr;
        };
        const auto requiredLineage = [&](std::string_view key) -> std::optional<Value::Array> {
            const auto *val = findMember(key);
            const auto *arr = val ? std::get_if<Value::Array>(&val->data) : nullptr;
            if (!arr || arr->size() != 3) return std::nullopt;
            Value::Array out;
            out.reserve(3);
            for (const auto &item : *arr) {
                const auto *s = std::get_if<std::string>(&item.data);
                if (!s) return std::nullopt;
                out.push_back(Value{*s});
            }
            return out;
        };
        const auto *versionVal = findMember("version");
        const auto *version = versionVal ? std::get_if<std::uint64_t>(&versionVal->data) : nullptr;
        const auto *acceptPrefixVal = findMember("accept_prefix");
        const auto *acceptPrefix = acceptPrefixVal ? std::get_if<bool>(&acceptPrefixVal->data) : nullptr;
        const auto *digestVal = findMember("digest");
        const auto *digestBytes = digestVal ? std::get_if<Bytes>(&digestVal->data) : nullptr;
        const auto *operation = requiredText("operation");
        const auto *priorText = requiredText("prior_generation");
        const auto *localListener = requiredText("local_listener");
        const auto *reconciledListener = requiredText("reconciled_listener");
        const auto *reconciliation = requiredText("reconciliation");
        const auto *pointGen = requiredText("generation");
        const auto *explicitListener = requiredText("explicit_listener");
        auto source = requiredLineage("source");
        auto installed = requiredLineage("installed");
        const auto *priorOperationVal = findMember("prior_operation");
        const auto *priorOperation = priorOperationVal ? std::get_if<std::string>(&priorOperationVal->data) : nullptr;
        const auto *legacyAdoptionVal = findMember("legacy_adoption");
        const auto *legacyAdoption = legacyAdoptionVal ? std::get_if<std::string>(&legacyAdoptionVal->data) : nullptr;

        if (!version || (*version != 1 && *version != 2) || !acceptPrefix || !digestBytes || digestBytes->size() != 32
            || !operation || !priorText || !localListener || !reconciledListener || !reconciliation
            || !pointGen || !explicitListener || !source || !installed
            || (*version == 1 && priorOperationVal)
            || (priorOperationVal && (!priorOperation || priorOperation->empty()))
            || (legacyAdoptionVal && (!legacyAdoption || legacyAdoption->empty())))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Malformed activation receipt"});

        if (operation->empty() || operation->size() > 128
            || operation->find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid operation ID in activation receipt"});
        if (priorOperation && (priorOperation->size() > 128
                || priorOperation->find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos
                || *priorOperation == *operation))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid prior operation ID in activation receipt"});
        if (*reconciliation != "none" && *reconciliation != "link" && *reconciliation != "keep-separate")
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid listener reconciliation record"});
        if (!isCanonicalTypeId(*localListener, "listener")
            || (!reconciledListener->empty() && !isCanonicalTypeId(*reconciledListener, "listener"))
            || (!explicitListener->empty() && !isCanonicalTypeId(*explicitListener, "listener")))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid listener ID in activation receipt"});
        if (!isConsistentActivationReconciliation(*reconciliation, *reconciledListener, *explicitListener))
            return std::unexpected(CoreError{CoreErrorCode::Rejected,
                "Inconsistent listener reconciliation in activation receipt"});

        const auto priorGen = GenerationId::parse(*priorText);
        const std::string sourceInstallation = std::get<std::string>((*source)[0].data);
        const std::string sourceCoreOrigin = std::get<std::string>((*source)[1].data);
        const std::string sourceHistoryOrigin = std::get<std::string>((*source)[2].data);
        const std::string installedInstallation = std::get<std::string>((*installed)[0].data);
        const std::string installedCoreOrigin = std::get<std::string>((*installed)[1].data);
        const std::string installedHistoryOrigin = std::get<std::string>((*installed)[2].data);
        const auto installedGen = GenerationId::parse(installedInstallation);
        if (!priorGen || !installedGen || installedGen->text() != validGen->text()
            || priorGen->text() == installedGen->text())
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid generation lineage in activation receipt"});
        if (!isCanonicalReceiptLineage(sourceInstallation, sourceCoreOrigin, sourceHistoryOrigin,
                installedInstallation, installedCoreOrigin, installedHistoryOrigin, *pointGen))
            return std::unexpected(CoreError{CoreErrorCode::Rejected,
                "Invalid checkpoint lineage or recovery point in activation receipt"});
        if (legacyAdoption && !GenerationId::parse(*legacyAdoption))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid legacy adoption anchor in activation receipt"});

        Value::Map expected;
        expected.emplace_back(Value{std::string("version")}, Value{*version});
        expected.emplace_back(Value{std::string("operation")}, Value{*operation});
        expected.emplace_back(Value{std::string("prior_generation")}, Value{*priorText});
        expected.emplace_back(Value{std::string("local_listener")}, Value{*localListener});
        expected.emplace_back(Value{std::string("reconciled_listener")}, Value{*reconciledListener});
        expected.emplace_back(Value{std::string("reconciliation")}, Value{*reconciliation});
        expected.emplace_back(Value{std::string("source")}, Value{std::move(*source)});
        expected.emplace_back(Value{std::string("installed")}, Value{std::move(*installed)});
        expected.emplace_back(Value{std::string("generation")}, Value{*pointGen});
        expected.emplace_back(Value{std::string("digest")}, Value{*digestBytes});
        expected.emplace_back(Value{std::string("accept_prefix")}, Value{*acceptPrefix});
        expected.emplace_back(Value{std::string("explicit_listener")}, Value{*explicitListener});
        if (priorOperation)
            expected.emplace_back(Value{std::string("prior_operation")}, Value{*priorOperation});
        if (legacyAdoption)
            expected.emplace_back(Value{std::string("legacy_adoption")}, Value{*legacyAdoption});
        if (!std::ranges::equal(encodeRecord(Value{std::move(expected)}), raw))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Non-canonical activation receipt"});

        return ActivationSelectionReceipt{*version, *installedGen, *operation, *priorGen,
            priorOperation ? *priorOperation : std::string{},
            legacyAdoption ? *legacyAdoption : std::string{},
            *localListener, installedCoreOrigin, installedHistoryOrigin};
    } catch (const musicdata::CodecError &error) {
        return std::unexpected(CoreError{CoreErrorCode::Rejected, error.what()});
    }
}

CoreResult<FreshRestoreSelectionReceipt> HistoryPath::readFreshRestoreReceipt(
    const AppPaths::Profile &profile)
{
    if (profile.root.isEmpty())
        return std::unexpected(CoreError{CoreErrorCode::Unopened, "Missing restore receipt"});
    fs::path rootPath;
    try {
        const auto [root, data] = checkedProfileData(profile);
        (void)data;
        rootPath = root;
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }

    struct Guard {
        int descriptor;
        ~Guard() { if (descriptor >= 0) ::close(descriptor); }
    };
    const Guard dirFd{::open(rootPath.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    if (dirFd.descriptor < 0) {
        if (errno == ENOENT)
            return std::unexpected(CoreError{CoreErrorCode::Unopened, "Missing restore receipt"});
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open restore profile directory"});
    }
    struct stat dirInfo{};
    if (::fstat(dirFd.descriptor, &dirInfo) != 0 || !S_ISDIR(dirInfo.st_mode)
        || dirInfo.st_uid != geteuid() || (dirInfo.st_mode & (S_IWGRP | S_IWOTH)))
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid restore profile directory"});

    const Guard fileFd{::openat(dirFd.descriptor, "checkpoint-restore.cbor",
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (fileFd.descriptor < 0) {
        if (errno == ENOENT)
            return std::unexpected(CoreError{CoreErrorCode::Unopened, "Missing restore receipt"});
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open restore receipt"});
    }
    struct stat fileInfo{};
    if (::fstat(fileFd.descriptor, &fileInfo) != 0 || !S_ISREG(fileInfo.st_mode)
        || fileInfo.st_uid != geteuid() || fileInfo.st_nlink != 1 || (fileInfo.st_mode & 077)
        || fileInfo.st_size <= 0 || fileInfo.st_size > 4096)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid restore receipt"});

    musicdata::Bytes raw(static_cast<std::size_t>(fileInfo.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fileFd.descriptor, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            return std::unexpected(CoreError{CoreErrorCode::Storage, "Cannot read restore receipt"});
        offset += static_cast<std::size_t>(count);
    }

    try {
        using namespace musicdata;
        const auto saved = decodeRecord(raw, 32768);
        const auto *entries = std::get_if<Value::Map>(&saved.data);
        if (!entries)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Malformed restore receipt"});
        const auto findMember = [&](std::string_view key) -> const Value * {
            for (const auto &[k, v] : *entries) {
                if (const auto *entryName = std::get_if<std::string>(&k.data); entryName && *entryName == key)
                    return &v;
            }
            return nullptr;
        };
        const auto requiredText = [&](std::string_view key) -> const std::string * {
            const auto *val = findMember(key);
            return val ? std::get_if<std::string>(&val->data) : nullptr;
        };
        const auto requiredLineage = [&](std::string_view key) -> std::optional<Value::Array> {
            const auto *val = findMember(key);
            const auto *arr = val ? std::get_if<Value::Array>(&val->data) : nullptr;
            if (!arr || arr->size() != 3) return std::nullopt;
            Value::Array out;
            out.reserve(3);
            for (const auto &item : *arr) {
                const auto *s = std::get_if<std::string>(&item.data);
                if (!s) return std::nullopt;
                out.push_back(Value{*s});
            }
            return out;
        };
        const auto *versionVal = findMember("version");
        const auto *version = versionVal ? std::get_if<std::uint64_t>(&versionVal->data) : nullptr;
        const auto *digestVal = findMember("digest");
        const auto *digestBytes = digestVal ? std::get_if<Bytes>(&digestVal->data) : nullptr;
        const auto *operation = requiredText("operation");
        const auto *listener = requiredText("listener");
        const auto *pointGen = requiredText("generation");
        auto source = requiredLineage("source");
        auto installed = requiredLineage("installed");

        if (!version || *version != 1 || !digestBytes || digestBytes->size() != 32
            || !operation || !listener || !pointGen || !source || !installed)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Malformed restore receipt"});

        if (operation->empty() || operation->size() > 128
            || operation->find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid operation ID in restore receipt"});
        if (!isCanonicalTypeId(*listener, "listener"))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid listener ID in restore receipt"});

        const std::string sourceInstallation = std::get<std::string>((*source)[0].data);
        const std::string sourceCoreOrigin = std::get<std::string>((*source)[1].data);
        const std::string sourceHistoryOrigin = std::get<std::string>((*source)[2].data);
        const std::string installedInstallation = std::get<std::string>((*installed)[0].data);
        const std::string coreOrigin = std::get<std::string>((*installed)[1].data);
        const std::string historyOrigin = std::get<std::string>((*installed)[2].data);
        const auto installedGen = GenerationId::parse(installedInstallation);
        if (!installedGen)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid generation lineage in restore receipt"});
        if (!isCanonicalReceiptLineage(sourceInstallation, sourceCoreOrigin, sourceHistoryOrigin,
                installedInstallation, coreOrigin, historyOrigin, *pointGen))
            return std::unexpected(CoreError{CoreErrorCode::Rejected,
                "Invalid checkpoint lineage or recovery point in restore receipt"});

        Value::Map expected;
        expected.emplace_back(Value{std::string("version")}, Value{std::uint64_t(1)});
        expected.emplace_back(Value{std::string("operation")}, Value{*operation});
        expected.emplace_back(Value{std::string("listener")}, Value{*listener});
        expected.emplace_back(Value{std::string("source")}, Value{std::move(*source)});
        expected.emplace_back(Value{std::string("installed")}, Value{std::move(*installed)});
        expected.emplace_back(Value{std::string("generation")}, Value{*pointGen});
        expected.emplace_back(Value{std::string("digest")}, Value{*digestBytes});
        if (!std::ranges::equal(encodeRecord(Value{std::move(expected)}), raw))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Non-canonical restore receipt"});

        return FreshRestoreSelectionReceipt{*installedGen, *operation, *listener, coreOrigin, historyOrigin};
    } catch (const musicdata::CodecError &error) {
        return std::unexpected(CoreError{CoreErrorCode::Rejected, error.what()});
    }
}

CoreResult<void> HistoryPath::verifyActivationSelectionStores(
    const AppPaths::Profile &profile, const ActivationSelectionReceipt &activation)
{
    const auto path = HistoryPath::checked(profile, activation.installedGeneration);
    if (!path)
        return std::unexpected(path.error());
    if (!path->storesExist())
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation stores do not exist"});
    if (!verifyInstalledPairIdentity(path->core.file, path->file, activation.installedGeneration.text(),
            activation.localListener, activation.installedCoreOrigin, activation.installedHistoryOrigin))
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation does not match its activation receipt"});
    return {};
}

CoreResult<void> HistoryPath::verifyOptionalAncestorStores(
    const AppPaths::Profile &profile, const ActivationSelectionReceipt &activation)
{
    const auto path = HistoryPath::checked(profile, activation.installedGeneration);
    if (!path)
        return std::unexpected(path.error());
    try {
        const auto dirPath = path->core.file.parent_path();
        const int dirFd = ::open(dirPath.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (dirFd < 0) {
            return std::unexpected(CoreError{
                errno == ELOOP || errno == ENOTDIR ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
                "Cannot open ancestor store generation directory"});
        }
        struct stat dirInfo{};
        if (::fstat(dirFd, &dirInfo) != 0 || !S_ISDIR(dirInfo.st_mode)
            || dirInfo.st_uid != geteuid() || (dirInfo.st_mode & 077)) {
            ::close(dirFd);
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
                "Invalid ancestor store generation directory"});
        }
        DIR *stream = ::fdopendir(dirFd);
        if (!stream) {
            ::close(dirFd);
            return std::unexpected(CoreError{CoreErrorCode::Storage,
                "Cannot read ancestor store generation directory"});
        }
        struct DirGuard {
            DIR *dir;
            ~DirGuard() { ::closedir(dir); }
        } dirGuard{stream};

        bool hasFootprint = false;
        errno = 0;
        while (const auto *entry = ::readdir(stream)) {
            const std::string_view name(entry->d_name);
            if (name == "." || name == ".." || !isRecognizedAncestorStoreEntry(name)) {
                errno = 0;
                continue;
            }
            if (StorePaths::privateFile(dirPath / name).has_value())
                hasFootprint = true;
            errno = 0;
        }
        if (errno != 0) {
            return std::unexpected(CoreError{CoreErrorCode::Storage,
                "Cannot scan ancestor store generation directory"});
        }

        const bool hasCore = StorePaths::privateFile(path->core.file).has_value();
        const bool hasHistory = StorePaths::privateFile(path->file).has_value();
        if (!hasCore && !hasHistory) {
            if (hasFootprint)
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                    "Selected store generation lineage has an incomplete ancestor store pair"});
            return {};
        }
        if (hasCore != hasHistory)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected store generation lineage has an incomplete ancestor store pair"});
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
    if (!verifyInstalledPairIdentity(path->core.file, path->file, activation.installedGeneration.text(),
            activation.localListener, activation.installedCoreOrigin, activation.installedHistoryOrigin))
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation does not match its activation receipt"});
    return {};
}

CoreResult<void> HistoryPath::validateNonLegacySelection(
    const AppPaths::Profile &profile, const SelectedGenerationRecord &selected)
{
    const auto activation = readActivationSelectionReceipt(profile, selected.generation);
    if (!activation) {
        if (activation.error().code == CoreErrorCode::RecoveryRequired)
            return std::unexpected(activation.error());
        // Fresh restores carry no predecessor and write no activation receipt.
        if (activation.error().code == CoreErrorCode::Unopened && selected.priorGeneration.empty()) {
            const auto selectedPath = HistoryPath::checked(profile, selected.generation);
            if (!selectedPath)
                return std::unexpected(selectedPath.error());
            if (!selectedPath->storesExist())
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                    "Selected store generation stores do not exist"});
            const auto restored = readFreshRestoreReceipt(profile);
            if (restored) {
                if (restored->installedGeneration.text() != selected.generation.text()
                    || restored->operation != selected.operation
                    || !verifyFreshRestoreRootStores(selectedPath->core.file, selectedPath->file, *restored))
                    return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                        "Selected store generation does not match its restore receipt"});
                return {};
            }
            if (restored.error().code == CoreErrorCode::Unopened)
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                    "Selected store generation is missing its restore receipt"});
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected store generation does not match its restore receipt"});
        }
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation does not match its activation receipt"});
    }
    if (activation->installedGeneration.text() != selected.generation.text()
        || activation->operation != selected.operation
        || selected.priorGeneration.empty()
        || activation->priorGeneration.text() != selected.priorGeneration
        || activation->priorGeneration.text() == selected.generation.text()
        || !activation->legacyAdoption.empty())
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation does not match its activation receipt"});
    if (const auto validStores = verifyActivationSelectionStores(profile, *activation); !validStores)
        return std::unexpected(validStores.error());

    std::set<std::string> visited{selected.generation.text()};
    std::set<std::string> operations{selected.operation};
    GenerationId cursor = activation->priorGeneration;
    bool requirePriorOperation = activation->version >= 2;
    std::string expectedPriorOperation = activation->priorOperation;
    int hops = 1;
    for (;;) {
        if (!visited.insert(cursor.text()).second)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Activation receipt lineage contains a cycle"});
        const auto ancestor = readActivationSelectionReceipt(profile, cursor);
        if (!ancestor) {
            if (ancestor.error().code == CoreErrorCode::Unopened)
                break;
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected store generation lineage has an invalid ancestor receipt"});
        }
        if (++hops > kMaxActivationLineageDepth)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Activation receipt lineage exceeds the maximum depth"});
        if (!ancestor->legacyAdoption.empty()
            || (requirePriorOperation
                && (expectedPriorOperation.empty() || expectedPriorOperation != ancestor->operation))
            || !operations.insert(ancestor->operation).second)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected store generation lineage is inconsistent"});
        if (const auto validAncestor = verifyOptionalAncestorStores(profile, *ancestor); !validAncestor)
            return std::unexpected(validAncestor.error());
        cursor = ancestor->priorGeneration;
        requirePriorOperation = ancestor->version >= 2;
        expectedPriorOperation = ancestor->priorOperation;
    }
    if (!expectedPriorOperation.empty() && operations.contains(expectedPriorOperation))
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation lineage is inconsistent"});

    const auto restored = readFreshRestoreReceipt(profile);
    if (restored) {
        if (restored->installedGeneration.text() != cursor.text()
            || operations.contains(restored->operation)
            || (requirePriorOperation
                && (expectedPriorOperation.empty() || expectedPriorOperation != restored->operation)))
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected store generation lineage does not match its restore receipt"});
        const auto rootPath = HistoryPath::checked(profile, restored->installedGeneration);
        if (!rootPath || !rootPath->storesExist()
            || !verifyFreshRestoreRootStores(rootPath->core.file, rootPath->file, *restored))
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Selected store generation lineage does not match its restore receipt"});
    } else if (restored.error().code != CoreErrorCode::Unopened || !expectedPriorOperation.empty()) {
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Selected store generation does not match its restore receipt"});
    }
    return {};
}

namespace {
bool validFreshOwnerLeaf(std::string_view name)
{
    return !name.empty() && name != "." && name != ".." && !name.contains('/');
}

CoreResult<void> checkDirectoryNotUnpublishedFreshStage(const fs::path &root)
{
    const auto parent = root.parent_path();
    const auto leaf = root.filename().string();
    if (parent.empty() || parent == root || leaf.empty())
        return {};
    const bool stageNamed = leaf.starts_with(".muzaiten-restore-");

    struct stat rootInfo{};
    const bool rootExists = ::lstat(root.c_str(), &rootInfo) == 0;
    if (!rootExists && errno != ENOENT)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Cannot inspect profile root directory"});

    const auto ownerPath = parent / ".muzaiten-restore.owner";
    const int fd = ::open(ownerPath.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return {};
        if (stageNamed) {
            return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
                "Cannot open fresh restore staging ownership file"});
        }
        return {};
    }
    struct Guard {
        int descriptor;
        ~Guard() { ::close(descriptor); }
    } guard{fd};

    struct stat info{};
    if (::fstat(fd, &info) != 0 || info.st_uid != geteuid()) {
        if (stageNamed)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid fresh restore staging ownership file"});
        return {};
    }
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || (info.st_mode & 077)
        || info.st_size <= 0 || info.st_size > 4096) {
        if (stageNamed)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid fresh restore staging ownership file"});
        return {};
    }

    musicdata::Bytes raw(static_cast<std::size_t>(info.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            if (stageNamed)
                return std::unexpected(CoreError{CoreErrorCode::Storage, "Cannot read fresh restore staging ownership file"});
            return {};
        }
        offset += static_cast<std::size_t>(count);
    }

    try {
        using namespace musicdata;
        const auto saved = decodeRecord(raw, 32768);
        const auto *entries = std::get_if<Value::Map>(&saved.data);
        if (!entries) {
            if (stageNamed)
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Invalid fresh restore staging ownership file"});
            return {};
        }
        const auto findMember = [&](std::string_view key) -> const Value * {
            for (const auto &[k, v] : *entries) {
                if (const auto *entryName = std::get_if<std::string>(&k.data); entryName && *entryName == key)
                    return &v;
            }
            return nullptr;
        };
        const auto requiredText = [&](std::string_view key) -> const std::string * {
            const auto *val = findMember(key);
            return val ? std::get_if<std::string>(&val->data) : nullptr;
        };
        const auto requiredUnsigned = [&](std::string_view key) -> const std::uint64_t * {
            const auto *val = findMember(key);
            return val ? std::get_if<std::uint64_t>(&val->data) : nullptr;
        };

        const auto *version = requiredUnsigned("version");
        const auto *kind = requiredText("kind");
        const auto *stage = requiredText("stage");
        const auto *target = requiredText("target");
        const auto *generation = requiredText("generation");
        const auto *operation = requiredText("operation");
        const auto *dev = requiredUnsigned("dev");
        const auto *ino = requiredUnsigned("ino");
        if (!version || *version != 1 || !kind || *kind != "fresh-profile"
            || !stage || !target || !generation || !operation || !dev || !ino
            || !validFreshOwnerLeaf(*stage) || !stage->starts_with(".muzaiten-restore-")
            || !validFreshOwnerLeaf(*target) || !GenerationId::parse(*generation)
            || operation->empty() || operation->size() > 128
            || operation->find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos
            || (*dev == 0) != (*ino == 0)) {
            if (stageNamed)
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Invalid fresh restore staging ownership file"});
            return {};
        }

        const bool hasCut = findMember("core_frontier") || findMember("history_frontier")
            || findMember("core_stamp_serial") || findMember("core_stamp_token")
            || findMember("history_stamp_serial") || findMember("history_stamp_token");
        const std::uint64_t *coreFrontier = nullptr;
        const std::uint64_t *historyFrontier = nullptr;
        const std::uint64_t *coreStampSerial = nullptr;
        const std::string *coreStampToken = nullptr;
        const std::uint64_t *historyStampSerial = nullptr;
        const std::string *historyStampToken = nullptr;
        if (hasCut) {
            coreFrontier = requiredUnsigned("core_frontier");
            historyFrontier = requiredUnsigned("history_frontier");
            coreStampSerial = requiredUnsigned("core_stamp_serial");
            coreStampToken = requiredText("core_stamp_token");
            historyStampSerial = requiredUnsigned("history_stamp_serial");
            historyStampToken = requiredText("history_stamp_token");
            if (!coreFrontier || !historyFrontier || !coreStampSerial || !coreStampToken
                || !historyStampSerial || !historyStampToken || *dev == 0 || *ino == 0
                || (*coreStampSerial == 0) != coreStampToken->empty()
                || (*historyStampSerial == 0) != historyStampToken->empty()) {
                if (stageNamed)
                    return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Invalid fresh restore staging ownership file"});
                return {};
            }
        }

        bool reclaiming = false;
        if (const auto *reclaimingVal = findMember("reclaiming")) {
            const auto *flag = std::get_if<bool>(&reclaimingVal->data);
            if (!flag || !*flag || *dev == 0 || *ino == 0) {
                if (stageNamed)
                    return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Invalid fresh restore staging ownership file"});
                return {};
            }
            reclaiming = true;
        }

        Value::Map expected;
        expected.emplace_back(Value{std::string("version")}, Value{std::uint64_t(1)});
        expected.emplace_back(Value{std::string("kind")}, Value{std::string("fresh-profile")});
        expected.emplace_back(Value{std::string("stage")}, Value{*stage});
        expected.emplace_back(Value{std::string("dev")}, Value{*dev});
        expected.emplace_back(Value{std::string("ino")}, Value{*ino});
        expected.emplace_back(Value{std::string("target")}, Value{*target});
        expected.emplace_back(Value{std::string("generation")}, Value{*generation});
        expected.emplace_back(Value{std::string("operation")}, Value{*operation});
        if (hasCut) {
            expected.emplace_back(Value{std::string("core_frontier")}, Value{*coreFrontier});
            expected.emplace_back(Value{std::string("history_frontier")}, Value{*historyFrontier});
            expected.emplace_back(Value{std::string("core_stamp_serial")}, Value{*coreStampSerial});
            expected.emplace_back(Value{std::string("core_stamp_token")}, Value{*coreStampToken});
            expected.emplace_back(Value{std::string("history_stamp_serial")}, Value{*historyStampSerial});
            expected.emplace_back(Value{std::string("history_stamp_token")}, Value{*historyStampToken});
        }
        if (reclaiming)
            expected.emplace_back(Value{std::string("reclaiming")}, Value{true});
        if (!std::ranges::equal(encodeRecord(Value{std::move(expected)}), raw)) {
            if (stageNamed)
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Invalid fresh restore staging ownership file"});
            return {};
        }

        if (*stage == leaf)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Profile is an unpublished fresh restore stage"});
        if (rootExists && *dev != 0 && static_cast<std::uint64_t>(rootInfo.st_dev) == *dev
            && static_cast<std::uint64_t>(rootInfo.st_ino) == *ino && (reclaiming || leaf != *target))
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Profile is an unpublished fresh restore stage"});
        return {};
    } catch (const musicdata::CodecError &) {
        if (stageNamed)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Invalid fresh restore staging ownership file"});
        return {};
    }
}
}

CoreResult<void> HistoryPath::checkNotUnpublishedFreshRestoreStage(const AppPaths::Profile &profile)
{
    std::vector<fs::path> candidates;
    const auto addCandidate = [&](const fs::path &path) {
        if (path.empty()) return;
        if (std::ranges::find(candidates, path) == candidates.end())
            candidates.push_back(path);
    };
    if (!profile.root.isEmpty()) {
        try {
            const auto resolved = StorePaths::resolvedPath(profile.root);
            addCandidate(resolved);
            if (resolved.has_parent_path() && resolved.parent_path() != resolved)
                addCandidate(resolved.parent_path());
        } catch (const StorePaths::Refusal &) {
        }
    }
    for (const auto &category : {profile.data, profile.state, profile.cache, profile.config}) {
        if (category.isEmpty()) continue;
        try {
            const auto resolved = StorePaths::resolvedPath(category);
            if (resolved.has_parent_path() && resolved.parent_path() != resolved)
                addCandidate(resolved.parent_path());
        } catch (const StorePaths::Refusal &) {
        }
    }
    for (const auto &candidate : candidates) {
        if (const auto ok = checkDirectoryNotUnpublishedFreshStage(candidate); !ok)
            return ok;
    }
    return {};
}

CoreResult<void> HistoryPath::verifyNoCutFreshStageStores(
    const fs::path &coreFile, const fs::path &historyFile,
    std::string_view expectedGeneration, bool requireHistory)
{
    constexpr std::uint32_t coreApplicationId = 0x4d5a434f;
    constexpr std::uint32_t historyApplicationId = 0x4d5a4849;

    const auto readSingleInteger = [](sqlite3 *db, std::string_view sql) -> std::optional<std::int64_t> {
        SqliteStatement stmt;
        if (sqlite3_prepare_v3(db, sql.data(), static_cast<int>(sql.size()),
                SQLITE_PREPARE_NO_VTAB, &stmt.stmt, nullptr) != SQLITE_OK)
            return std::nullopt;
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW)
            return std::nullopt;
        if (sqlite3_column_type(stmt.stmt, 0) != SQLITE_INTEGER)
            return std::nullopt;
        const auto value = sqlite3_column_int64(stmt.stmt, 0);
        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
            return std::nullopt;
        return value;
    };

    const auto openForCheck = [](const fs::path &file, std::uint32_t expectedAppId, SqliteConnection &out) -> bool {
        std::optional<struct stat> mainInfo;
        std::optional<struct stat> journalInfo;
        std::optional<struct stat> walInfo;
        try {
            mainInfo = StorePaths::privateFile(file);
            journalInfo = StorePaths::privateFile(file.native() + "-journal");
            walInfo = StorePaths::privateFile(file.native() + "-wal");
            (void)StorePaths::privateFile(file.native() + "-shm");
        } catch (const StorePaths::Refusal &) {
            return false;
        }
        if (!mainInfo)
            return false;
        return openRecoveredScratchSqlite(file, *mainInfo, journalInfo, walInfo, expectedAppId, out);
    };

    SqliteConnection coreDb;
    if (!openForCheck(coreFile, coreApplicationId, coreDb)) {
        if (!requireHistory) {
            SqliteConnection emptyCoreDb;
            if (openForCheck(coreFile, 0, emptyCoreDb)) {
                const auto objectCount = readSingleInteger(emptyCoreDb.db, "SELECT count(*) FROM sqlite_master");
                if (objectCount && *objectCount == 0)
                    return {};
            }
        }
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Interrupted restore stage stores cannot be verified disposable"});
    }
    {
        SqliteStatement meta;
        if (sqlite3_prepare_v3(coreDb.db, "SELECT local_generation FROM core_meta WHERE singleton=1",
                -1, SQLITE_PREPARE_NO_VTAB, &meta.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(meta.stmt) != SQLITE_ROW
            || !columnTextEquals(meta.stmt, 0, expectedGeneration)
            || sqlite3_step(meta.stmt) != SQLITE_DONE)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Interrupted restore stage stores cannot be verified disposable"});
    }
    const auto coreCommands = readSingleInteger(coreDb.db, "SELECT count(*) FROM ops_command");
    const auto coreStamps = readSingleInteger(coreDb.db, "SELECT COALESCE(max(serial),0) FROM ops_stamp");
    const auto coreEvents = readSingleInteger(coreDb.db, "SELECT count(*) FROM ops_pair_event");
    const auto coreCommandEvents = readSingleInteger(coreDb.db,
        "SELECT count(*) FROM ops_pair_event WHERE command_id IS NOT NULL");
    const auto coreSettledEvents = readSingleInteger(coreDb.db,
        "SELECT count(*) FROM ops_pair_event WHERE command_id IS NULL AND state!=0");
    const auto coreProgressSettled = readSingleInteger(coreDb.db,
        "SELECT COALESCE((SELECT settled FROM ops_pair_progress WHERE singleton=1), 0)");
    if (!coreCommands || !coreStamps || !coreEvents || !coreCommandEvents
        || !coreSettledEvents || !coreProgressSettled
        || *coreCommands < 0 || *coreStamps < 0 || *coreEvents < 0 || *coreCommandEvents < 0
        || *coreSettledEvents < 0 || *coreProgressSettled < 0
        || *coreSettledEvents != *coreProgressSettled || *coreSettledEvents > *coreEvents)
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Interrupted restore stage stores cannot be verified disposable"});
    const std::int64_t maxCoreStamps = requireHistory ? (2 + *coreSettledEvents) : 1;
    if (*coreCommands > 0 || *coreCommandEvents > 0 || *coreStamps > maxCoreStamps
        || (!requireHistory && *coreEvents > 0))
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Interrupted restore stage contains post-restore writes"});

    if (!requireHistory)
        return {};

    SqliteConnection historyDb;
    if (!openForCheck(historyFile, historyApplicationId, historyDb))
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Interrupted restore stage stores cannot be verified disposable"});
    std::int64_t historyFrontier = 0;
    {
        SqliteStatement meta;
        if (sqlite3_prepare_v3(historyDb.db, "SELECT local_generation, frontier FROM history_meta WHERE singleton=1",
                -1, SQLITE_PREPARE_NO_VTAB, &meta.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(meta.stmt) != SQLITE_ROW
            || !columnTextEquals(meta.stmt, 0, expectedGeneration)
            || sqlite3_column_type(meta.stmt, 1) != SQLITE_INTEGER)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Interrupted restore stage stores cannot be verified disposable"});
        historyFrontier = sqlite3_column_int64(meta.stmt, 1);
        if (historyFrontier < 0 || sqlite3_step(meta.stmt) != SQLITE_DONE)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Interrupted restore stage stores cannot be verified disposable"});
    }
    const auto historyCommands = readSingleInteger(historyDb.db, "SELECT count(*) FROM ops_command");
    const auto historyStamps = readSingleInteger(historyDb.db, "SELECT COALESCE(max(serial),0) FROM ops_stamp");
    const auto historyReceipts = readSingleInteger(historyDb.db, "SELECT count(*) FROM ops_pair_receipt");
    if (!historyCommands || !historyStamps || !historyReceipts
        || *historyCommands < 0 || *historyStamps < 0 || *historyReceipts < 0)
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Interrupted restore stage stores cannot be verified disposable"});
    const std::int64_t maxHistoryStamps = (historyFrontier > 0 ? 2 : 1) + *historyReceipts;
    if (*historyCommands > 0 || *historyReceipts > *coreEvents || *historyStamps > maxHistoryStamps)
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Interrupted restore stage contains post-restore writes"});
    return {};
}

CoreResult<void> HistoryPath::checkNotUnpublishedRestoreStage(
    const AppPaths::Profile &profile, const GenerationId &generation)
{
    const auto validGen = GenerationId::parse(generation.text());
    if (!validGen) return std::unexpected(validGen.error());
    if (const auto freshCheck = checkNotUnpublishedFreshRestoreStage(profile); !freshCheck)
        return freshCheck;
    const auto ownerPath = generationPointerFile(profile, ".muzaiten-restore.owner",
        QStringLiteral("Restore staging ownership file uses an alias"));
    if (!ownerPath) return std::unexpected(ownerPath.error());

    const int fd = ::open(ownerPath->c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return {};
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open activation staging ownership file"});
    }
    struct Guard {
        int descriptor;
        ~Guard() { ::close(descriptor); }
    } guard{fd};

    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || info.st_nlink != 1 || (info.st_mode & 077) || info.st_size <= 0 || info.st_size > 4096)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
            "Invalid activation staging ownership file"});

    musicdata::Bytes raw(static_cast<std::size_t>(info.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            return std::unexpected(CoreError{CoreErrorCode::Storage,
                "Cannot read activation staging ownership file"});
        offset += static_cast<std::size_t>(count);
    }

    try {
        using namespace musicdata;
        const auto saved = decodeRecord(raw, 32768);
        const auto *entries = std::get_if<Value::Map>(&saved.data);
        if (!entries)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Invalid activation staging ownership file"});
        const auto findMember = [&](std::string_view key) -> const Value * {
            for (const auto &[k, v] : *entries) {
                if (const auto *entryName = std::get_if<std::string>(&k.data); entryName && *entryName == key)
                    return &v;
            }
            return nullptr;
        };
        const auto requiredText = [&](std::string_view key) -> const std::string * {
            const auto *val = findMember(key);
            return val ? std::get_if<std::string>(&val->data) : nullptr;
        };
        const auto requiredUnsigned = [&](std::string_view key) -> const std::uint64_t * {
            const auto *val = findMember(key);
            return val ? std::get_if<std::uint64_t>(&val->data) : nullptr;
        };

        const auto *version = requiredUnsigned("version");
        const auto *kind = requiredText("kind");
        const auto *stage = requiredText("stage");
        const auto *priorGeneration = requiredText("prior_generation");
        const auto *operation = requiredText("operation");
        const auto *dev = requiredUnsigned("dev");
        const auto *ino = requiredUnsigned("ino");
        if (!version || *version != 1 || !kind || *kind != "used-generation"
            || !stage || !priorGeneration || !operation || !dev || !ino
            || !GenerationId::parse(*stage) || !GenerationId::parse(*priorGeneration)
            || *stage == *priorGeneration || operation->empty() || operation->size() > 128
            || operation->find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos
            || (*dev == 0) != (*ino == 0))
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Invalid activation staging ownership file"});

        const bool hasCut = findMember("core_frontier") || findMember("history_frontier")
            || findMember("core_stamp_serial") || findMember("core_stamp_token")
            || findMember("history_stamp_serial") || findMember("history_stamp_token");
        const std::uint64_t *coreFrontier = nullptr;
        const std::uint64_t *historyFrontier = nullptr;
        const std::uint64_t *coreStampSerial = nullptr;
        const std::string *coreStampToken = nullptr;
        const std::uint64_t *historyStampSerial = nullptr;
        const std::string *historyStampToken = nullptr;
        if (hasCut) {
            coreFrontier = requiredUnsigned("core_frontier");
            historyFrontier = requiredUnsigned("history_frontier");
            coreStampSerial = requiredUnsigned("core_stamp_serial");
            coreStampToken = requiredText("core_stamp_token");
            historyStampSerial = requiredUnsigned("history_stamp_serial");
            historyStampToken = requiredText("history_stamp_token");
            if (!coreFrontier || !historyFrontier || !coreStampSerial || !coreStampToken
                || !historyStampSerial || !historyStampToken || *dev == 0 || *ino == 0
                || (*coreStampSerial == 0) != coreStampToken->empty()
                || (*historyStampSerial == 0) != historyStampToken->empty())
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                    "Invalid activation staging ownership file"});
        }

        bool reclaiming = false;
        if (const auto *reclaimingVal = findMember("reclaiming")) {
            const auto *flag = std::get_if<bool>(&reclaimingVal->data);
            if (!flag || !*flag)
                return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                    "Invalid activation staging ownership file"});
            reclaiming = true;
        }

        Value::Map expected;
        expected.emplace_back(Value{std::string("version")}, Value{std::uint64_t(1)});
        expected.emplace_back(Value{std::string("kind")}, Value{std::string("used-generation")});
        expected.emplace_back(Value{std::string("stage")}, Value{*stage});
        expected.emplace_back(Value{std::string("dev")}, Value{*dev});
        expected.emplace_back(Value{std::string("ino")}, Value{*ino});
        expected.emplace_back(Value{std::string("prior_generation")}, Value{*priorGeneration});
        expected.emplace_back(Value{std::string("operation")}, Value{*operation});
        if (hasCut) {
            expected.emplace_back(Value{std::string("core_frontier")}, Value{*coreFrontier});
            expected.emplace_back(Value{std::string("history_frontier")}, Value{*historyFrontier});
            expected.emplace_back(Value{std::string("core_stamp_serial")}, Value{*coreStampSerial});
            expected.emplace_back(Value{std::string("core_stamp_token")}, Value{*coreStampToken});
            expected.emplace_back(Value{std::string("history_stamp_serial")}, Value{*historyStampSerial});
            expected.emplace_back(Value{std::string("history_stamp_token")}, Value{*historyStampToken});
        }
        if (reclaiming)
            expected.emplace_back(Value{std::string("reclaiming")}, Value{true});
        if (!std::ranges::equal(encodeRecord(Value{std::move(expected)}), raw))
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Invalid activation staging ownership file"});

        if (*stage != validGen->text())
            return {};
        if (reclaiming)
            return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
                "Store generation is an unfinished restore stage"});
        const auto selected = readSelectedGeneration(profile);
        if (selected && selected->generation.text() == validGen->text()
            && selected->operation == *operation
            && selected->priorGeneration == *priorGeneration)
            return {};
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Store generation is an unfinished restore stage"});
    } catch (const musicdata::CodecError &) {
        return std::unexpected(CoreError{CoreErrorCode::RecoveryRequired,
            "Invalid activation staging ownership file"});
    }
}

CoreResult<HistoryPath> HistoryPath::checked(const AppPaths::Profile &profile, const GenerationId &generation,
    const QString &explicitFile)
{
    auto core = CorePath::checked(profile, generation);
    if (!core) return std::unexpected(core.error());
    const auto file = core->file.parent_path() / "history.sqlite";
    if (!explicitFile.isEmpty() && explicitFile != displayPath(file))
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Explicit History path differs from the selected generation"});
    try {
        StorePaths::checkDatabase(displayPath(file), StorePaths::absolute(profile.data), true);
        for (const auto &database : {core->file, file}) {
            for (const auto *suffix : {"", "-wal", "-shm", "-journal", ".lock"})
                StorePaths::privateFile(database.native() + suffix);
        }
        return HistoryPath(std::move(*core), file);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<HistoryPath> HistoryPath::forStagingDirectory(const AppPaths::Profile &profile,
    const GenerationId &generation, std::string_view stageDirectory)
{
    auto core = CorePath::checkedStaging(profile, generation, stageDirectory);
    if (!core) return std::unexpected(core.error());
    const auto file = core->file.parent_path() / "history.sqlite";
    try {
        StorePaths::checkDatabase(displayPath(file), StorePaths::absolute(profile.data), true);
        for (const auto &database : {core->file, file}) {
            for (const auto *suffix : {"", "-wal", "-shm", "-journal", ".lock"})
                StorePaths::privateFile(database.native() + suffix);
        }
        return HistoryPath(std::move(*core), file);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<HistoryPath> HistoryPath::forFreshStaging(const AppPaths::Profile &profile,
    const GenerationId &generation)
{
    auto core = CorePath::checkedFreshStaging(profile, generation);
    if (!core) return std::unexpected(core.error());
    const auto file = core->file.parent_path() / "history.sqlite";
    try {
        StorePaths::checkDatabase(displayPath(file), StorePaths::absolute(profile.data), true);
        for (const auto &database : {core->file, file}) {
            for (const auto *suffix : {"", "-wal", "-shm", "-journal", ".lock"})
                StorePaths::privateFile(database.native() + suffix);
        }
        return HistoryPath(std::move(*core), file);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<void> HistoryPath::recheck() const
{
    if (core.stageKind == CorePath::StageKind::UsedGeneration) {
        const auto verified = forStagingDirectory(core.profile, core.generation,
            core.file.parent_path().filename().string());
        if (!verified) return std::unexpected(verified.error());
        if (verified->file != file)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Staging History path changed"});
        return {};
    }
    if (core.stageKind == CorePath::StageKind::FreshProfile) {
        const auto verified = forFreshStaging(core.profile, core.generation);
        if (!verified) return std::unexpected(verified.error());
        if (verified->file != file)
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Staging History path changed"});
        return {};
    }
    const auto verified = checked(core.profile, core.generation, displayPath(file));
    if (!verified) return std::unexpected(verified.error());
    return {};
}

bool HistoryPath::storesExist() const
{
    return StorePaths::privateFile(core.file).has_value() && StorePaths::privateFile(file).has_value();
}

}
