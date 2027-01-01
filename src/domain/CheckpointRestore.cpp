#include "domain/CheckpointRestore.h"
#include "app/StoreGeneration.h"
#include "core/FileIdentity.h"
#include "native/Json.h"
#include "domain/LegacyPreparation.h"

#include "domain/CheckpointRestoreRecords.h"
#include "domain/CoreGraph.h"
#include "domain/GenerationLease.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <span>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
namespace fs = std::filesystem;

constexpr auto receiptName = "checkpoint-restore.cbor";
constexpr auto receiptTempName = ".checkpoint-restore.cbor.tmp";
constexpr auto legacyReceiptName = "legacy-preparation.json";
constexpr auto legacyReceiptTempName = ".legacy-preparation.json.tmp";
constexpr auto activationReceiptName = "activation-receipt.cbor";
constexpr auto activationReceiptTempName = ".activation-receipt.cbor.tmp";
constexpr auto newInstallationTempName = ".new-installation.cbor.tmp";
constexpr auto selectedName = "selected.cbor";
constexpr auto selectedTempName = ".selected.cbor.tmp";
constexpr auto freshSelectedTempName = ".staged-selected.cbor.tmp";
constexpr auto stageOwnerName = ".muzaiten-restore.owner";
constexpr auto stageOwnerTempName = ".muzaiten-restore.owner.tmp";
constexpr std::string_view stagePrefix = ".muzaiten-restore-";
constexpr std::string_view usedStagePrefix = ".muzaiten-stage-";
constexpr std::string_view reclaimPrefix = ".muzaiten-reclaim-";
constexpr std::string_view freshReclaimPrefix = ".reclaiming-";

std::string freshReclaimDirName(std::string_view generation)
{
    return std::string(freshReclaimPrefix) + std::string(generation);
}

struct Descriptor {
    explicit Descriptor(int descriptor) : fd(descriptor) {}
    ~Descriptor() { if (fd >= 0) ::close(fd); }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    int fd;
};

void ioFailure(std::string message)
{
    fail(errno == ENOSPC || errno == EDQUOT || errno == EFBIG ? CoreErrorCode::ResourceRefused : CoreErrorCode::Storage,
        std::move(message));
}

std::string decodeNativePath(const fs::path &path)
{
    return path.native();
}

AppPaths::Profile profileAt(const fs::path &path)
{
    const auto root = decodeNativePath(path);
    return {root, root + "/data", root + "/state", root + "/cache", root + "/config"};
}

void sync(int fd)
{
    if (::fsync(fd) != 0) ioFailure("Cannot sync restored profile");
}

struct stat privateDirectory(int fd)
{
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Restore requires a private directory owned by the caller");
    return info;
}

struct stat ownedDirectory(int fd)
{
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & (S_IWGRP | S_IWOTH)))
        fail(CoreErrorCode::UnsafePath, "Restore requires a directory owned by the caller");
    return info;
}

std::string directoryIdentity(int fd, const struct stat &info)
{
    struct statfs sfs{};
    if (fd >= 0 && ::fstatfs(fd, &sfs) == 0) {
        const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
        const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
        if (const auto fsid = (hi << 32) | lo; fsid != 0) {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "fsid:%016llx:%llu",
                static_cast<unsigned long long>(fsid), static_cast<unsigned long long>(info.st_ino));
            return std::string(buf);
        }
    }
    return std::to_string(static_cast<unsigned long long>(info.st_dev))
        + ":" + std::to_string(static_cast<unsigned long long>(info.st_ino));
}

bool directoryIdentityMatches(int fd, const struct stat &info, std::string_view expected)
{
    if (expected == directoryIdentity(fd, info)) return true;
    const auto sep = expected.find(':');
    if (sep == std::string_view::npos || sep == 0 || sep + 1 >= expected.size()
        || expected.find(':', sep + 1) != std::string_view::npos) return false;
    unsigned long long dev = 0;
    unsigned long long ino = 0;
    const auto devStr = expected.substr(0, sep);
    const auto inoStr = expected.substr(sep + 1);
    const auto [p1, ec1] = std::from_chars(devStr.data(), devStr.data() + devStr.size(), dev, 10);
    const auto [p2, ec2] = std::from_chars(inoStr.data(), inoStr.data() + inoStr.size(), ino, 10);
    if (ec1 != std::errc{} || p1 != devStr.data() + devStr.size()
        || ec2 != std::errc{} || p2 != inoStr.data() + inoStr.size()
        || ino != static_cast<unsigned long long>(info.st_ino)) return false;
    return dev == static_cast<unsigned long long>(info.st_dev)
        || (major(static_cast<dev_t>(dev)) == 0 && major(info.st_dev) == 0);
}

std::string legacyAnchor(const AppPaths::Profile &profile, std::string_view generation)
{
    try {
        return StoreGeneration::legacyAdoptionAnchor(profile, generation);
    } catch (const StoreGeneration::Refusal &failure) {
        fail(CoreErrorCode::WrongOwner, failure.what());
    }
}

void writePrivateFileAt(int directoryFd, const char *name, ByteView raw, const char *errorMessage)
{
    const Descriptor file(::openat(directoryFd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.fd < 0) ioFailure(errorMessage);
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::write(file.fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ioFailure(errorMessage);
        offset += static_cast<std::size_t>(count);
    }
    sync(file.fd);
}

std::optional<Bytes> readPrivateFileAt(int directoryFd, const char *name, std::size_t maxBytes, CoreErrorCode onUnsafe,
    const char *unsafeMessage)
{
    const Descriptor file(::openat(directoryFd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        fail(onUnsafe, unsafeMessage);
    }
    struct stat info{};
    if (::fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode)
        || info.st_uid != geteuid() || info.st_nlink != 1 || (info.st_mode & 077)
        || info.st_size <= 0 || static_cast<std::uint64_t>(info.st_size) > maxBytes)
        fail(onUnsafe, unsafeMessage);
    Bytes raw(static_cast<std::size_t>(info.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(file.fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) fail(CoreErrorCode::Storage, "Cannot read restore metadata file");
        offset += static_cast<std::size_t>(count);
    }
    return raw;
}

struct StagedStoreCut {
    std::uint64_t coreFrontier = 0;
    std::uint64_t historyFrontier = 0;
    std::uint64_t coreStampSerial = 0;
    std::string coreStampToken;
    std::uint64_t historyStampSerial = 0;
    std::string historyStampToken;

    bool operator==(const StagedStoreCut &) const = default;
};

std::pair<std::uint64_t, std::string> readWriteStamp(const Database &db)
{
    Query row(db, "SELECT serial, token FROM ops_stamp ORDER BY serial DESC LIMIT 1");
    if (!row.next()) return {0, {}};
    if (row.integer(0) <= 0)
        fail(CoreErrorCode::RecoveryRequired, "Store write stamp serial is invalid");
    return {static_cast<std::uint64_t>(row.integer(0)), std::string(row.text(1))};
}

StagedStoreCut readStagedStoreCut(const CoreStore &core, const HistoryStore &history)
{
    const auto coreMeta = checkedResult(core.installation());
    const auto historyMeta = checkedResult(history.installation());
    const auto [coreSerial, coreToken] = readWriteStamp(PairProtocol::sql(core));
    const auto [historySerial, historyToken] = readWriteStamp(PairProtocol::sql(history));
    return {coreMeta.frontier, historyMeta.frontier, coreSerial, coreToken, historySerial, historyToken};
}

Value selectedGenerationValue(std::string_view generation, std::string_view operation, std::string_view priorGeneration = {})
{
    auto body = object();
    setMember(body, "version", Value{std::uint64_t(1)});
    setMember(body, "generation", stringValue(generation));
    if (!operation.empty()) setMember(body, "operation", stringValue(operation));
    if (!priorGeneration.empty()) setMember(body, "prior_generation", stringValue(priorGeneration));
    return body;
}

void checkOperationId(std::string_view operation)
{
    if (operation.empty() || operation.size() > 128
        || operation.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos)
        fail(CoreErrorCode::Rejected, "Invalid restore operation ID");
}

struct FreshStageOwner {
    std::string stage, target, generation, operation;
    std::uint64_t dev = 0, ino = 0, fsid = 0;
    std::string phase;
    std::optional<StagedStoreCut> stagedCut;
    bool reclaiming = false;
};

Value freshStageOwnerValue(const FreshStageOwner &owner)
{
    auto body = object();
    setMember(body, "version", Value{std::uint64_t(1)});
    setMember(body, "kind", stringValue("fresh-profile"));
    setMember(body, "stage", stringValue(owner.stage));
    setMember(body, "dev", Value{owner.dev});
    setMember(body, "ino", Value{owner.ino});
    if (owner.fsid != 0)
        setMember(body, "fsid", Value{owner.fsid});
    setMember(body, "target", stringValue(owner.target));
    setMember(body, "generation", stringValue(owner.generation));
    setMember(body, "operation", stringValue(owner.operation));
    if (!owner.phase.empty())
        setMember(body, "phase", stringValue(owner.phase));
    if (owner.stagedCut) {
        setMember(body, "core_frontier", Value{owner.stagedCut->coreFrontier});
        setMember(body, "history_frontier", Value{owner.stagedCut->historyFrontier});
        setMember(body, "core_stamp_serial", Value{owner.stagedCut->coreStampSerial});
        setMember(body, "core_stamp_token", stringValue(owner.stagedCut->coreStampToken));
        setMember(body, "history_stamp_serial", Value{owner.stagedCut->historyStampSerial});
        setMember(body, "history_stamp_token", stringValue(owner.stagedCut->historyStampToken));
    }
    if (owner.reclaiming)
        setMember(body, "reclaiming", Value{true});
    return body;
}

std::uint64_t requiredUnsigned(const Value &body, std::string_view key, const char *message)
{
    const auto *value = get<std::uint64_t>(member(body, key));
    if (!value) fail(CoreErrorCode::UnsafePath, message);
    return *value;
}

bool validLeafName(std::string_view name)
{
    return !name.empty() && name != "." && name != ".." && !name.contains('/');
}

FreshStageOwner decodeFreshStageOwner(ByteView raw)
{
    const auto saved = decodeRecord(raw, 32768);
    FreshStageOwner owner{
        std::string(textMember(saved, "stage")),
        std::string(textMember(saved, "target")),
        std::string(textMember(saved, "generation")),
        std::string(textMember(saved, "operation")),
        requiredUnsigned(saved, "dev", "Invalid restore staging owner device"),
        requiredUnsigned(saved, "ino", "Invalid restore staging owner inode"),
        0,
        {},
        std::nullopt,
        false
    };
    if (const auto *fsidVal = member(saved, "fsid")) {
        const auto *fsid = get<std::uint64_t>(fsidVal);
        if (!fsid || *fsid == 0 || owner.dev == 0 || owner.ino == 0)
            fail(CoreErrorCode::UnsafePath, "Invalid restore staging owner filesystem ID");
        owner.fsid = *fsid;
    }
    const bool hasCut = member(saved, "core_frontier") || member(saved, "history_frontier")
        || member(saved, "core_stamp_serial") || member(saved, "core_stamp_token")
        || member(saved, "history_stamp_serial") || member(saved, "history_stamp_token");
    if (hasCut) {
        const auto *coreToken = get<std::string>(member(saved, "core_stamp_token"));
        const auto *historyToken = get<std::string>(member(saved, "history_stamp_token"));
        if (!coreToken || !historyToken)
            fail(CoreErrorCode::UnsafePath, "Invalid restore staging cut metadata");
        StagedStoreCut cut{
            requiredUnsigned(saved, "core_frontier", "Invalid restore staging core frontier"),
            requiredUnsigned(saved, "history_frontier", "Invalid restore staging history frontier"),
            requiredUnsigned(saved, "core_stamp_serial", "Invalid restore staging core stamp serial"),
            *coreToken,
            requiredUnsigned(saved, "history_stamp_serial", "Invalid restore staging history stamp serial"),
            *historyToken
        };
        if (owner.dev == 0 || owner.ino == 0
            || (cut.coreStampSerial == 0) != cut.coreStampToken.empty()
            || (cut.historyStampSerial == 0) != cut.historyStampToken.empty())
            fail(CoreErrorCode::UnsafePath, "Invalid restore staging cut metadata");
        owner.stagedCut = std::move(cut);
    }
    if (const auto *phaseVal = member(saved, "phase")) {
        const auto *phase = get<std::string>(phaseVal);
        if (!phase || *phase != "initializing" || hasCut || owner.dev == 0 || owner.ino == 0)
            fail(CoreErrorCode::UnsafePath, "Invalid restore staging ownership record");
        owner.phase = *phase;
    }
    if (const auto *reclaimingVal = member(saved, "reclaiming")) {
        const auto *flag = get<bool>(reclaimingVal);
        if (!flag || !*flag || owner.dev == 0 || owner.ino == 0)
            fail(CoreErrorCode::UnsafePath, "Invalid restore staging ownership record");
        owner.reclaiming = true;
    }
    if (textMember(saved, "kind") != "fresh-profile" || !validLeafName(owner.stage)
        || !owner.stage.starts_with(stagePrefix) || !validLeafName(owner.target)
        || owner.operation.empty() || owner.operation.size() > 128
        || owner.operation.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos
        || !GenerationId::parse(owner.generation)
        || (owner.dev == 0) != (owner.ino == 0)
        || !std::ranges::equal(encodeRecord(freshStageOwnerValue(owner)), raw))
        fail(CoreErrorCode::UnsafePath, "Invalid restore staging ownership record");
    return owner;
}

struct FreshStageOwnerSlot {
    std::string ownerName;
    std::string tempName;
};

FreshStageOwnerSlot primaryFreshStageOwnerSlot()
{
    return {std::string(stageOwnerName), std::string(stageOwnerTempName)};
}

FreshStageOwnerSlot scopedFreshStageOwnerSlot(std::string_view target)
{
    const auto digest = native::sha256Hex(target).substr(0, 32);
    auto owner = std::string(stageOwnerName) + "." + digest;
    auto temp = owner + ".tmp";
    return {std::move(owner), std::move(temp)};
}

FreshStageOwnerSlot selectFreshStageOwnerSlot(int parentFd, std::string_view target)
{
    const auto primary = primaryFreshStageOwnerSlot();
    struct stat info{};
    const bool primaryOwnerPresent = ::fstatat(parentFd, primary.ownerName.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0;
    if (!primaryOwnerPresent && errno != ENOENT)
        ioFailure("Cannot inspect restore staging ownership");
    const bool primaryTempPresent = ::fstatat(parentFd, primary.tempName.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0;
    if (!primaryTempPresent && errno != ENOENT)
        ioFailure("Cannot inspect temporary restore staging ownership");
    if (!primaryOwnerPresent && !primaryTempPresent)
        return primary;
    return scopedFreshStageOwnerSlot(target);
}

void writeFreshStageOwner(int parentFd, const FreshStageOwnerSlot &slot, const FreshStageOwner &owner)
{
    const auto raw = encodeRecord(freshStageOwnerValue(owner));
    writePrivateFileAt(parentFd, slot.tempName.c_str(), raw, "Cannot record restore staging ownership");
    if (::renameat(parentFd, slot.tempName.c_str(), parentFd, slot.ownerName.c_str()) != 0)
        ioFailure("Cannot publish restore staging ownership");
    sync(parentFd);
}

void checkOwnedFileStat(const struct stat &info, bool strictPrivate = false)
{
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
    if (strictPrivate) {
        if ((info.st_mode & 07777) != 0600)
            fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
    } else if (info.st_mode & (S_IWGRP | S_IWOTH)) {
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
    }
}

bool hasOwnedTempFile(int parentFd, const char *name, const char *inspectError)
{
    struct stat info{};
    if (::fstatat(parentFd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return false;
        ioFailure(inspectError);
    }
    checkOwnedFileStat(info, true);
    return true;
}

void clearFreshStageOwner(int parentFd, const FreshStageOwnerSlot &slot, bool syncParent)
{
    if (hasOwnedTempFile(parentFd, slot.tempName.c_str(), "Cannot inspect temporary restore staging ownership")) {
        if (::unlinkat(parentFd, slot.tempName.c_str(), 0) != 0 && errno != ENOENT)
            ioFailure("Cannot remove temporary restore staging ownership");
    }
    if (::unlinkat(parentFd, slot.ownerName.c_str(), 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove restore staging ownership");
    if (syncParent) sync(parentFd);
}

void clearFreshStageOwner(int parentFd, bool syncParent)
{
    clearFreshStageOwner(parentFd, primaryFreshStageOwnerSlot(), syncParent);
}

bool allowedGenerationFile(std::string_view name, bool allowActivationFiles = true, bool allowTempWitness = true)
{
    for (const std::string_view base : {"core.sqlite", "history.sqlite"}) {
        if (name == base) return true;
        if (name.starts_with(base)) {
            const auto suffix = name.substr(base.size());
            if (suffix == "-wal" || suffix == "-shm" || suffix == "-journal" || suffix == ".accepted"
                || (allowTempWitness && suffix == ".accepted.tmp"))
                return true;
        }
    }
    if (!allowActivationFiles) return false;
    return name == activationReceiptName || name == activationReceiptTempName || name == legacySuccessorName
        || name == newInstallationName || name == newInstallationTempName;
}

bool isSqliteSuperJournalName(std::string_view name)
{
    for (const std::string_view prefix : {"core.sqlite-mj", "history.sqlite-mj"}) {
        if (!name.starts_with(prefix)) continue;
        const auto hex = name.substr(prefix.size());
        if (hex.size() < 8 || hex.size() > 16) return false;
        return std::ranges::all_of(hex, [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F');
        });
    }
    return false;
}

void validateSqliteSuperJournal(int generationFd, const char *name, const struct stat &info,
    const fs::path &expectedGenDir)
{
    // SQLite creates super-journals using the process umask (typically 0644 or
    // 0600). Require a regular single-link owner-readable/writable file with no
    // group/other write bits and no execute or special bits, and verify that
    // its NUL-terminated journal entries name only Core/History journals in
    // this exact staging generation directory.
    if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1
        || (info.st_mode & 07133) != 0 || (info.st_mode & 0600) != 0600
        || info.st_size <= 0 || info.st_size > 16384)
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");

    const Descriptor fd(::openat(generationFd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (fd.fd < 0)
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
    struct stat opened{};
    if (::fstat(fd.fd, &opened) != 0 || opened.st_dev != info.st_dev || opened.st_ino != info.st_ino
        || opened.st_mode != info.st_mode || opened.st_size != info.st_size
        || opened.st_uid != info.st_uid || opened.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");

    std::string raw(static_cast<std::size_t>(opened.st_size), '\0');
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fd.fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
        offset += static_cast<std::size_t>(count);
    }
    if (raw.empty() || raw.back() != '\0')
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");

    const std::string expectedCore = (expectedGenDir / "core.sqlite-journal").native();
    const std::string expectedHistory = (expectedGenDir / "history.sqlite-journal").native();
    std::set<std::string_view> seen;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto nul = raw.find('\0', pos);
        if (nul == std::string::npos || nul == pos)
            fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
        const std::string_view entry(raw.data() + pos, nul - pos);
        if (entry != expectedCore && entry != expectedHistory)
            fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
        if (!seen.insert(entry).second)
            fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
        pos = nul + 1;
    }
    if (seen.empty() || seen.size() > 2)
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
}

bool isPowerOfTwoInRange(std::uint32_t value, std::uint32_t minVal, std::uint32_t maxVal)
{
    return value >= minVal && value <= maxVal && (value & (value - 1)) == 0;
}

bool isValidPreInitRollbackJournal(const fs::path &journalFile, const struct stat &journalInfo)
{
    if (journalInfo.st_size == 0)
        return true;
    if (journalInfo.st_size < 28 || journalInfo.st_size > 65536)
        return false;
    const Descriptor fd(::open(journalFile.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (fd.fd < 0) return false;
    struct stat opened{};
    if (::fstat(fd.fd, &opened) != 0 || opened.st_dev != journalInfo.st_dev || opened.st_ino != journalInfo.st_ino
        || opened.st_size != journalInfo.st_size || opened.st_mode != journalInfo.st_mode
        || opened.st_mtim.tv_sec != journalInfo.st_mtim.tv_sec
        || opened.st_mtim.tv_nsec != journalInfo.st_mtim.tv_nsec)
        return false;

    std::vector<unsigned char> raw(static_cast<std::size_t>(opened.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::pread(fd.fd, raw.data() + offset, raw.size() - offset, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<std::size_t>(count);
    }
    constexpr std::array<unsigned char, 8> sqliteJournalMagic{0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7};
    constexpr std::array<unsigned char, 8> zeroMagic{};
    const auto headerMagic = std::span(raw).first(8);
    if (!std::ranges::equal(headerMagic, sqliteJournalMagic)
        && !std::ranges::equal(headerMagic, zeroMagic))
        return false;

    const auto readBe32 = [&](std::size_t offset) -> std::uint32_t {
        return (static_cast<std::uint32_t>(raw[offset]) << 24)
            | (static_cast<std::uint32_t>(raw[offset + 1]) << 16)
            | (static_cast<std::uint32_t>(raw[offset + 2]) << 8)
            | static_cast<std::uint32_t>(raw[offset + 3]);
    };
    const std::uint32_t pageCount = readBe32(8);
    const std::uint32_t initialDbPages = readBe32(16);
    const std::uint32_t sectorSize = readBe32(20);
    const std::uint32_t pageSize = readBe32(24);
    if ((pageCount != 0 && pageCount != 0xffffffffu) || initialDbPages != 0)
        return false;
    if ((sectorSize != 0 && !isPowerOfTwoInRange(sectorSize, 512, 65536))
        || (pageSize != 0 && !isPowerOfTwoInRange(pageSize, 512, 65536)))
        return false;
    return std::ranges::all_of(std::span(raw).subspan(28), [](unsigned char byte) { return byte == 0; });
}

bool generationDirHasSuperJournal(int generationFd)
{
    const int scanFd = ::openat(generationFd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (scanFd < 0) ioFailure("Cannot enumerate restore staging directory");
    DIR *stream = ::fdopendir(scanFd);
    if (!stream) {
        ::close(scanFd);
        ioFailure("Cannot read restore staging directory");
    }
    struct Guard {
        DIR *dir;
        ~Guard() { ::closedir(dir); }
    } guard{stream};
    errno = 0;
    while (auto *entry = ::readdir(stream)) {
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (isSqliteSuperJournalName(name)) return true;
        errno = 0;
    }
    if (errno != 0) ioFailure("Cannot scan interrupted restore staging directory");
    return false;
}

void visitOwnedDirectoryContents(int directoryFd, bool strictPrivate,
    const std::function<void(std::string_view, bool, int)> &visitChild)
{
    const int scanFd = ::openat(directoryFd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (scanFd < 0) ioFailure("Cannot enumerate restore staging directory");
    DIR *stream = ::fdopendir(scanFd);
    if (!stream) {
        ::close(scanFd);
        ioFailure("Cannot read restore staging directory");
    }
    struct Guard {
        DIR *dir;
        ~Guard() { ::closedir(dir); }
    } guard{stream};

    std::vector<std::pair<std::string, bool>> entries;
    errno = 0;
    while (auto *entry = ::readdir(stream)) {
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        struct stat info{};
        if (::fstatat(directoryFd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0)
            ioFailure("Cannot inspect interrupted restore staging entry");
        if (S_ISDIR(info.st_mode)) {
            if (info.st_uid != geteuid() || (info.st_mode & 077))
                fail(CoreErrorCode::UnsafePath, "Interrupted restore staging directory is not private");
            entries.emplace_back(name, true);
        } else {
            checkOwnedFileStat(info, strictPrivate);
            entries.emplace_back(name, false);
        }
        errno = 0;
    }
    if (errno != 0) ioFailure("Cannot scan interrupted restore staging directory");
    for (const auto &[name, isDir] : entries) {
        if (isDir) {
            const Descriptor child(::openat(directoryFd, name.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (child.fd < 0) fail(CoreErrorCode::UnsafePath, "Cannot open interrupted restore staging subdirectory");
            privateDirectory(child.fd);
            visitChild(name, true, child.fd);
        } else {
            visitChild(name, false, -1);
        }
    }
}

void removeOwnedDirectoryContents(int directoryFd, bool strictPrivate,
    const std::function<void(std::string_view, bool, int)> &visitChild,
    const std::function<void()> &onAfterFileUnlink = {})
{
    const int scanFd = ::openat(directoryFd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (scanFd < 0) ioFailure("Cannot enumerate restore staging directory");
    DIR *stream = ::fdopendir(scanFd);
    if (!stream) {
        ::close(scanFd);
        ioFailure("Cannot read restore staging directory");
    }
    struct Guard {
        DIR *dir;
        ~Guard() { ::closedir(dir); }
    } guard{stream};

    std::vector<std::pair<std::string, bool>> entries;
    errno = 0;
    while (auto *entry = ::readdir(stream)) {
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        struct stat info{};
        if (::fstatat(directoryFd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0)
            ioFailure("Cannot inspect interrupted restore staging entry");
        if (S_ISDIR(info.st_mode)) {
            if (info.st_uid != geteuid() || (info.st_mode & 077))
                fail(CoreErrorCode::UnsafePath, "Interrupted restore staging directory is not private");
            entries.emplace_back(name, true);
        } else {
            checkOwnedFileStat(info, strictPrivate);
            entries.emplace_back(name, false);
        }
        errno = 0;
    }
    if (errno != 0) ioFailure("Cannot scan interrupted restore staging directory");
    for (const auto &[name, isDir] : entries) {
        if (isDir) {
            const Descriptor child(::openat(directoryFd, name.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (child.fd < 0) fail(CoreErrorCode::UnsafePath, "Cannot open interrupted restore staging subdirectory");
            privateDirectory(child.fd);
            visitChild(name, true, child.fd);
            if (::unlinkat(directoryFd, name.c_str(), AT_REMOVEDIR) != 0)
                ioFailure("Cannot remove interrupted restore staging subdirectory");
        } else {
            visitChild(name, false, -1);
            if (::unlinkat(directoryFd, name.c_str(), 0) != 0)
                ioFailure("Cannot remove interrupted restore staging file");
            if (onAfterFileUnlink) onAfterFileUnlink();
        }
    }
}

std::vector<std::string> validateOwnedGenerationDir(int generationFd, const fs::path &expectedGenDir,
    bool allowActivationFiles = true)
{
    const int scanFd = ::openat(generationFd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (scanFd < 0) ioFailure("Cannot enumerate restore staging directory");
    DIR *stream = ::fdopendir(scanFd);
    if (!stream) {
        ::close(scanFd);
        ioFailure("Cannot read restore staging directory");
    }
    struct Guard {
        DIR *dir;
        ~Guard() { ::closedir(dir); }
    } guard{stream};

    std::vector<std::string> entries;
    errno = 0;
    while (auto *entry = ::readdir(stream)) {
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        struct stat info{};
        if (::fstatat(generationFd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0)
            ioFailure("Cannot inspect interrupted restore staging entry");
        if (S_ISDIR(info.st_mode))
            fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore generation");
        if (isSqliteSuperJournalName(name)) {
            validateSqliteSuperJournal(generationFd, entry->d_name, info, expectedGenDir);
        } else if (allowedGenerationFile(name, allowActivationFiles, /*allowTempWitness=*/true)) {
            checkOwnedFileStat(info, true);
        } else {
            fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore generation");
        }
        entries.emplace_back(name);
        errno = 0;
    }
    if (errno != 0) ioFailure("Cannot scan interrupted restore staging directory");
    return entries;
}

void removeOwnedGenerationDir(int generationFd, const fs::path &expectedGenDir,
    bool allowActivationFiles = true, const std::function<void()> &onAfterFileUnlink = {})
{
    const auto entries = validateOwnedGenerationDir(generationFd, expectedGenDir, allowActivationFiles);
    for (const auto &name : entries) {
        if (::unlinkat(generationFd, name.c_str(), 0) != 0)
            ioFailure("Cannot remove interrupted restore staging file");
        if (onAfterFileUnlink) onAfterFileUnlink();
    }
}

void validateOwnedFreshStage(int stageFd, const fs::path &stagePath, const FreshStageOwner &owner)
{
    const auto lockName = owner.generation + ".lock";
    const auto reclaimGenName = freshReclaimDirName(owner.generation);
    const auto expectedGenDir = stagePath / "data" / "generations" / owner.generation;
    bool hasReceipt = false;
    bool hasReceiptTemp = false;
    bool hasLegacyReceipt = false;
    bool hasLegacyReceiptTemp = false;
    visitOwnedDirectoryContents(stageFd, true, [&](std::string_view topName, bool topDir, int topFd) {
        if (!topDir) {
            if (topName == receiptName) {
                hasReceipt = true;
                return;
            }
            if (topName == receiptTempName) {
                hasReceiptTemp = true;
                return;
            }
            if (topName == legacyReceiptName) {
                hasLegacyReceipt = true;
                return;
            }
            if (topName == legacyReceiptTempName) {
                hasLegacyReceiptTemp = true;
                return;
            }
            fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore stage");
        }
        if (topName == "state" || topName == "cache" || topName == "config") {
            visitOwnedDirectoryContents(topFd, true, [](std::string_view, bool, int) {
                fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore profile");
            });
            return;
        }
        if (topName != "data")
            fail(CoreErrorCode::UnsafePath, "Unexpected directory in interrupted restore stage");
        visitOwnedDirectoryContents(topFd, true, [&](std::string_view dataName, bool dataDir, int dataFd) {
            if (!dataDir || dataName != "generations")
                fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore data directory");
            bool hasPublicGen = false;
            bool hasReclaimGen = false;
            bool hasSelected = false;
            bool hasSelectedTemp = false;
            visitOwnedDirectoryContents(dataFd, true, [&](std::string_view genName, bool genDir, int genFd) {
                if (genDir) {
                    if (genName == owner.generation) {
                        hasPublicGen = true;
                    } else if (genName == reclaimGenName) {
                        hasReclaimGen = true;
                    } else {
                        fail(CoreErrorCode::UnsafePath, "Unexpected generation in interrupted restore stage");
                    }
                    (void)validateOwnedGenerationDir(genFd, expectedGenDir, false);
                } else if (genName == lockName) {
                } else if (genName == selectedName) {
                    hasSelected = true;
                } else if (genName == freshSelectedTempName) {
                    hasSelectedTemp = true;
                } else {
                    fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore generations directory");
                }
            });
            if (hasPublicGen && hasReclaimGen)
                fail(CoreErrorCode::UnsafePath, "Conflicting generation directories in interrupted restore stage");
            if (hasSelected && hasSelectedTemp)
                fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore generations directory");
        });
    });
    if ((hasReceipt && hasReceiptTemp) || (hasLegacyReceipt && hasLegacyReceiptTemp))
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore stage");
}

bool freshStageEntryExists(int dirFd, const char *name)
{
    struct stat info{};
    if (::fstatat(dirFd, name, &info, AT_SYMLINK_NOFOLLOW) == 0) return true;
    if (errno == ENOENT) return false;
    ioFailure("Cannot inspect interrupted restore staging entry");
    return false;
}

void removeTempOwnerIfPresent(int parentFd, const FreshStageOwnerSlot &slot)
{
    if (!hasOwnedTempFile(parentFd, slot.tempName.c_str(), "Cannot inspect temporary restore staging ownership"))
        return;
    if (::unlinkat(parentFd, slot.tempName.c_str(), 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove temporary restore staging ownership");
}

void removeTempOwnerIfPresent(int parentFd)
{
    removeTempOwnerIfPresent(parentFd, primaryFreshStageOwnerSlot());
}

void removeOwnedFreshStage(int parentFd, const fs::path &parentPath, const FreshStageOwnerSlot &slot,
    FreshStageOwner &owner, bool inProcessCleanup = false, const FreshRestoreProgress &progress = {})
{
    const Descriptor stageFd(::openat(parentFd, owner.stage.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (stageFd.fd < 0) {
        if (errno == ENOENT) return;
        fail(CoreErrorCode::UnsafePath, "Cannot open interrupted restore staging directory");
    }
    const auto info = privateDirectory(stageFd.fd);
    if (owner.dev == 0 && owner.ino == 0) {
        if (::unlinkat(parentFd, owner.stage.c_str(), AT_REMOVEDIR) != 0) {
            if (errno == ENOTEMPTY || errno == EEXIST)
                fail(CoreErrorCode::UnsafePath, "Interrupted restore staging directory is unexpectedly populated");
            ioFailure("Cannot remove empty interrupted restore staging directory");
        }
        return;
    }
    const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(stageFd.fd);
    if (!muzaiten::fs_identity::stageDeviceMatches(
            owner.dev, owner.fsid, static_cast<std::uint64_t>(info.st_dev), liveFsid)
        || static_cast<std::uint64_t>(info.st_ino) != owner.ino)
        fail(CoreErrorCode::UnsafePath, "Restore staging directory does not match its ownership record");
    const auto stagePath = parentPath / owner.stage;
    const auto reclaimGenName = freshReclaimDirName(owner.generation);
    const auto expectedGenDir = stagePath / "data" / "generations" / owner.generation;
    // Validate the entire staged tree before checking store state, quarantining, unlinking entries, or clearing ownership.
    validateOwnedFreshStage(stageFd.fd, stagePath, owner);

    bool hasSelectedPointer = false;
    bool hasSelectedTemp = false;
    bool hasPublicGenDir = false;
    bool hasReclaimGenDir = false;
    Descriptor generationsDirFd(-1);
    {
        const Descriptor dataFd(::openat(stageFd.fd, "data", O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (dataFd.fd >= 0) {
            generationsDirFd.fd = ::openat(dataFd.fd, "generations", O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (generationsDirFd.fd >= 0) {
                hasSelectedPointer = freshStageEntryExists(generationsDirFd.fd, selectedName);
                hasSelectedTemp = freshStageEntryExists(generationsDirFd.fd, freshSelectedTempName);
                hasPublicGenDir = freshStageEntryExists(generationsDirFd.fd, owner.generation.c_str());
                hasReclaimGenDir = freshStageEntryExists(generationsDirFd.fd, reclaimGenName.c_str());
            } else if (errno != ENOENT) {
                ioFailure("Cannot inspect interrupted restore generations directory");
            }
        } else if (errno != ENOENT) {
            ioFailure("Cannot inspect interrupted restore data directory");
        }
    }
    const bool hasRestoreReceipt = freshStageEntryExists(stageFd.fd, receiptName);
    const bool hasRestoreReceiptTemp = freshStageEntryExists(stageFd.fd, receiptTempName);
    const bool hasLegacyReceipt = freshStageEntryExists(stageFd.fd, legacyReceiptName);
    const bool hasLegacyReceiptTemp = freshStageEntryExists(stageFd.fd, legacyReceiptTempName);
    const bool hasStageMetadata = hasRestoreReceipt || hasRestoreReceiptTemp
        || hasLegacyReceipt || hasLegacyReceiptTemp || hasSelectedPointer || hasSelectedTemp;

    std::shared_ptr<GenerationLease> stageLease;
    Descriptor reclaimLockFd(-1);
    const auto holdExistingReclaimLock = [&] {
        if (generationsDirFd.fd < 0) return;
        const auto lockName = owner.generation + ".lock";
        struct stat lockInfo{};
        if (::fstatat(generationsDirFd.fd, lockName.c_str(), &lockInfo, AT_SYMLINK_NOFOLLOW) == 0) {
            checkOwnedFileStat(lockInfo, true);
            reclaimLockFd.fd = ::openat(generationsDirFd.fd, lockName.c_str(),
                O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (reclaimLockFd.fd < 0)
                fail(CoreErrorCode::UnsafePath, "Cannot open interrupted restore staging lease");
            if (::flock(reclaimLockFd.fd, LOCK_EX | LOCK_NB) != 0)
                fail(errno == EWOULDBLOCK ? CoreErrorCode::Busy : CoreErrorCode::Storage,
                    "Interrupted restore stage is busy");
        } else if (errno != ENOENT) {
            ioFailure("Cannot inspect interrupted restore staging lease");
        }
    };

    const auto quarantinePublicGenDir = [&] {
        if (::renameat2(generationsDirFd.fd, owner.generation.c_str(),
                generationsDirFd.fd, reclaimGenName.c_str(), RENAME_NOREPLACE) != 0)
            ioFailure("Cannot quarantine interrupted restore staging generation");
        sync(generationsDirFd.fd);
        hasPublicGenDir = false;
        hasReclaimGenDir = true;
        if (progress) progress(FreshRestorePhase::AfterReclaimQuarantine);
    };

    if (!inProcessCleanup) {
        const auto stageProfile = profileAt(stagePath);
        const auto stageGen = checkedResult(GenerationId::parse(owner.generation));
        const auto historyPath = checkedResult(HistoryPath::forFreshStaging(stageProfile, stageGen));

        if (hasPublicGenDir) {
            // While the public generation directory still exists under its
            // GenerationId name, older writers can still address it; always
            // verify disposability under the generation lease and atomically
            // quarantine it out of the GenerationId namespace before relying on
            // durable reclaim authorization.
            if (owner.stagedCut) {
                stageLease = GenerationLease::acquire(historyPath.corePath(), false);
                stageLease->publishReaders();
                if (!historyPath.storesExist())
                    fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage is incomplete");
                if (hasSelectedPointer) {
                    const auto stagedPointer = readPrivateFileAt(generationsDirFd.fd, selectedName, 4096,
                        CoreErrorCode::RecoveryRequired, "Invalid staged selection pointer in interrupted restore stage");
                    const auto expectedPointer = encodeRecord(selectedGenerationValue(owner.generation, owner.operation));
                    if (!stagedPointer || !std::ranges::equal(*stagedPointer, expectedPointer))
                        fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage selection pointer does not match its owner");
                }
                if (hasRestoreReceipt) {
                    const auto restored = HistoryPath::readFreshRestoreReceipt(stageProfile);
                    if (!restored || restored->installedGeneration.text() != owner.generation
                        || restored->operation != owner.operation)
                        fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage receipt does not match its owner");
                }
                try {
                    const auto core = checkedResult(CoreStore::open(historyPath.corePath()));
                    const auto history = checkedResult(HistoryStore::open(historyPath));
                    if (!PairProtocol::cut(core, history).complete())
                        fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage does not form a settled pair");
                    const auto coreMeta = checkedResult(core.installation());
                    const auto historyMeta = checkedResult(history.installation());
                    if (coreMeta.localGeneration != owner.generation || historyMeta.localGeneration != owner.generation)
                        fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage generation does not match its owner");
                    if (readStagedStoreCut(core, history) != *owner.stagedCut)
                        fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage contains post-restore writes");
                } catch (const Failure &error) {
                    if (error.error.code == CoreErrorCode::Busy) throw;
                    fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage contains post-restore writes or modified stores");
                }
            } else {
                if (hasStageMetadata)
                    fail(CoreErrorCode::RecoveryRequired,
                        "Interrupted restore stage cannot be reclaimed without a durable staged cut");
                stageLease = GenerationLease::acquire(historyPath.corePath(), false);
                stageLease->publishReaders();
                const auto genDir = expectedGenDir;
                const auto coreFile = genDir / "core.sqlite";
                const auto historyFile = genDir / "history.sqlite";
                const auto coreJournalFile = genDir / "core.sqlite-journal";
                const auto historyJournalFile = genDir / "history.sqlite-journal";
                const auto coreInfo = StorePaths::privateFile(coreFile);
                const auto historyInfo = StorePaths::privateFile(historyFile);
                const auto coreJournal = StorePaths::privateFile(coreJournalFile);
                const auto historyJournal = StorePaths::privateFile(historyJournalFile);
                const bool hasCoreAccepted = StorePaths::privateFile(genDir / "core.sqlite.accepted").has_value()
                    || StorePaths::privateFile(genDir / "core.sqlite.accepted.tmp").has_value();
                const bool hasHistoryAccepted = StorePaths::privateFile(genDir / "history.sqlite.accepted").has_value()
                    || StorePaths::privateFile(genDir / "history.sqlite.accepted.tmp").has_value();
                const bool hasCoreWalOrShm = StorePaths::privateFile(genDir / "core.sqlite-wal").has_value()
                    || StorePaths::privateFile(genDir / "core.sqlite-shm").has_value();
                const bool hasHistoryWalOrShm = StorePaths::privateFile(genDir / "history.sqlite-wal").has_value()
                    || StorePaths::privateFile(genDir / "history.sqlite-shm").has_value();
                bool hasSuperJournal = false;
                {
                    const Descriptor genFd(::openat(generationsDirFd.fd, owner.generation.c_str(),
                        O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
                    if (genFd.fd < 0)
                        fail(CoreErrorCode::UnsafePath, "Cannot open interrupted restore staging generation");
                    hasSuperJournal = generationDirHasSuperJournal(genFd.fd);
                }

                if (!coreInfo && !historyInfo) {
                    if (hasCoreAccepted || hasHistoryAccepted || coreJournal || historyJournal
                        || hasCoreWalOrShm || hasHistoryWalOrShm || hasSuperJournal)
                        fail(CoreErrorCode::RecoveryRequired,
                            "Interrupted restore stage has orphan store sidecars without both stores");
                } else if (!coreInfo) {
                    fail(CoreErrorCode::RecoveryRequired,
                        "Interrupted restore stage is incomplete without both stores");
                } else if (!historyInfo) {
                    if (hasCoreAccepted || hasHistoryAccepted || historyJournal || hasHistoryWalOrShm || hasSuperJournal)
                        fail(CoreErrorCode::RecoveryRequired,
                            "Interrupted restore stage has an accepted write witness without both stores");
                    if (coreInfo->st_size == 0) {
                        if (hasCoreWalOrShm || (coreJournal && !isValidPreInitRollbackJournal(coreJournalFile, *coreJournal)))
                            fail(CoreErrorCode::RecoveryRequired,
                                "Interrupted restore stage stores cannot be verified disposable");
                    } else {
                        checkedResult(HistoryPath::verifyNoCutFreshStageStores(
                            coreFile, historyFile, owner.generation, /*requireHistory=*/false));
                    }
                } else {
                    if (coreInfo->st_size == 0)
                        fail(CoreErrorCode::RecoveryRequired,
                            "Interrupted restore stage stores cannot be verified disposable");
                    if (historyInfo->st_size == 0) {
                        if (hasCoreAccepted || hasHistoryAccepted || hasHistoryWalOrShm || hasSuperJournal
                            || (historyJournal && !isValidPreInitRollbackJournal(historyJournalFile, *historyJournal)))
                            fail(CoreErrorCode::RecoveryRequired,
                                "Interrupted restore stage stores cannot be verified disposable");
                        checkedResult(HistoryPath::verifyNoCutFreshStageStores(
                            coreFile, historyFile, owner.generation, /*requireHistory=*/false));
                    } else {
                        checkedResult(HistoryPath::verifyNoCutFreshStageStores(
                            coreFile, historyFile, owner.generation, /*requireHistory=*/true));
                    }
                }
            }
            quarantinePublicGenDir();
        } else if (hasReclaimGenDir) {
            // The generation directory was already quarantined outside the
            // GenerationId namespace; hold any remaining lease exclusively and
            // finish removing the validated stage.
            holdExistingReclaimLock();
        } else if (owner.reclaiming) {
            holdExistingReclaimLock();
        } else {
            if (owner.stagedCut)
                fail(CoreErrorCode::RecoveryRequired, "Interrupted restore stage is incomplete");
            if (hasStageMetadata)
                fail(CoreErrorCode::RecoveryRequired,
                    "Interrupted restore stage cannot be reclaimed without a durable staged cut");
            holdExistingReclaimLock();
        }
    } else if (hasPublicGenDir) {
        quarantinePublicGenDir();
    }

    // Durably record reclaim authorization in the target's staging owner file
    // after atomic quarantine and before unlinking the first file inside the stage.
    if (!owner.reclaiming) {
        removeTempOwnerIfPresent(parentFd, slot);
        owner.reclaiming = true;
        writeFreshStageOwner(parentFd, slot, owner);
        if (progress) progress(FreshRestorePhase::AfterReclaimOwnerMarked);
    }

    bool notifiedFirstUnlink = false;
    const auto afterFileUnlink = [&] {
        if (!progress || notifiedFirstUnlink) return;
        notifiedFirstUnlink = true;
        progress(FreshRestorePhase::AfterReclaimFirstUnlink);
    };

    const auto lockName = owner.generation + ".lock";
    removeOwnedDirectoryContents(stageFd.fd, true, [&](std::string_view topName, bool topDir, int topFd) {
        if (!topDir) {
            if (topName != receiptName && topName != receiptTempName
                && topName != legacyReceiptName && topName != legacyReceiptTempName)
                fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore stage");
            return;
        }
        if (topName == "state" || topName == "cache" || topName == "config") {
            removeOwnedDirectoryContents(topFd, true, [](std::string_view, bool, int) {
                fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore profile");
            }, afterFileUnlink);
            return;
        }
        if (topName != "data")
            fail(CoreErrorCode::UnsafePath, "Unexpected directory in interrupted restore stage");
        removeOwnedDirectoryContents(topFd, true, [&](std::string_view dataName, bool dataDir, int dataFd) {
            if (!dataDir || dataName != "generations")
                fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore data directory");
            removeOwnedDirectoryContents(dataFd, true, [&](std::string_view genName, bool genDir, int genFd) {
                if (genDir) {
                    if (genName != reclaimGenName)
                        fail(CoreErrorCode::UnsafePath, "Unexpected generation in interrupted restore stage");
                    removeOwnedGenerationDir(genFd, expectedGenDir, false, afterFileUnlink);
                } else if (genName != lockName && genName != selectedName && genName != freshSelectedTempName) {
                    fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore generations directory");
                }
            }, afterFileUnlink);
        }, afterFileUnlink);
    }, afterFileUnlink);
    if (::unlinkat(parentFd, owner.stage.c_str(), AT_REMOVEDIR) != 0)
        ioFailure("Cannot remove interrupted restore staging directory");
}

bool reclaimFreshStage(int parentFd, const fs::path &parentPath, std::string_view target,
    const FreshRestoreProgress &progress = {})
{
    const auto primary = primaryFreshStageOwnerSlot();
    const auto scoped = scopedFreshStageOwnerSlot(target);

    const auto primaryRaw = readPrivateFileAt(parentFd, primary.ownerName.c_str(), 4096, CoreErrorCode::UnsafePath,
        "Invalid restore staging ownership file");
    std::optional<FreshStageOwner> primaryOwner;
    if (primaryRaw) primaryOwner = decodeFreshStageOwner(*primaryRaw);

    const auto scopedRaw = readPrivateFileAt(parentFd, scoped.ownerName.c_str(), 4096, CoreErrorCode::UnsafePath,
        "Invalid restore staging ownership file");
    std::optional<FreshStageOwner> scopedOwner;
    if (scopedRaw) {
        scopedOwner = decodeFreshStageOwner(*scopedRaw);
        if (scopedOwner->target != target)
            fail(CoreErrorCode::UnsafePath, "Restore staging ownership record targets another destination");
    }

    const bool primaryMatches = primaryOwner && primaryOwner->target == target;
    if (primaryMatches && scopedOwner)
        fail(CoreErrorCode::UnsafePath, "Conflicting restore staging ownership records for destination");

    if (primaryMatches) {
        (void)hasOwnedTempFile(parentFd, primary.tempName.c_str(),
            "Cannot inspect temporary restore staging ownership");
        removeOwnedFreshStage(parentFd, parentPath, primary, *primaryOwner, /*inProcessCleanup=*/false, progress);
        clearFreshStageOwner(parentFd, primary, false);
        removeTempOwnerIfPresent(parentFd, scoped);
        return true;
    }
    if (scopedOwner) {
        (void)hasOwnedTempFile(parentFd, scoped.tempName.c_str(),
            "Cannot inspect temporary restore staging ownership");
        removeOwnedFreshStage(parentFd, parentPath, scoped, *scopedOwner, /*inProcessCleanup=*/false, progress);
        clearFreshStageOwner(parentFd, scoped, false);
        return true;
    }

    bool cleaned = false;
    if (!primaryOwner && hasOwnedTempFile(parentFd, primary.tempName.c_str(),
            "Cannot inspect temporary restore staging ownership")) {
        removeTempOwnerIfPresent(parentFd, primary);
        cleaned = true;
    }
    if (hasOwnedTempFile(parentFd, scoped.tempName.c_str(),
            "Cannot inspect temporary restore staging ownership")) {
        removeTempOwnerIfPresent(parentFd, scoped);
        cleaned = true;
    }
    return cleaned;
}

class OwnedFreshStage {
public:
    OwnedFreshStage(int parent, const fs::path &parentPath, const std::string &target,
        const GenerationId &generation, const std::string &operation)
        : parentFd(parent),
          slot(selectFreshStageOwnerSlot(parent, target)),
          rootPath(parentPath / (std::string(stagePrefix) + generation.text())),
          owner{rootPath.filename().string(), target, generation.text(), operation, 0, 0, 0, {}, std::nullopt, false}
    {
        writeFreshStageOwner(parentFd, slot, owner);
        bool created = false;
        try {
            if (::mkdirat(parentFd, owner.stage.c_str(), 0700) != 0)
                ioFailure("Cannot create private restore staging directory");
            created = true;
            const Descriptor fd(::openat(parentFd, owner.stage.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (fd.fd < 0) ioFailure("Cannot inspect private restore staging directory");
            const auto info = privateDirectory(fd.fd);
            owner.dev = static_cast<std::uint64_t>(info.st_dev);
            owner.ino = static_cast<std::uint64_t>(info.st_ino);
            owner.fsid = muzaiten::fs_identity::filesystemIdForFd(fd.fd);
            owner.phase = "initializing";
            writeFreshStageOwner(parentFd, slot, owner);
        } catch (...) {
            if (created) (void)::unlinkat(parentFd, owner.stage.c_str(), AT_REMOVEDIR);
            try {
                clearFreshStageOwner(parentFd, slot, true);
            } catch (...) {
            }
            throw;
        }
    }

    ~OwnedFreshStage()
    {
        if (published) return;
        try {
            removeOwnedFreshStage(parentFd, rootPath.parent_path(), slot, owner, /*inProcessCleanup=*/true);
            stageLease.reset();
            clearFreshStageOwner(parentFd, slot, true);
        } catch (...) {
        }
    }

    OwnedFreshStage(const OwnedFreshStage &) = delete;
    OwnedFreshStage &operator=(const OwnedFreshStage &) = delete;

    std::shared_ptr<GenerationLease> *leaseSlot() { return &stageLease; }

    void recordStagedCut(const StagedStoreCut &cut)
    {
        owner.phase.clear();
        owner.stagedCut = cut;
        writeFreshStageOwner(parentFd, slot, owner);
    }

    const fs::path &path() const { return rootPath; }
    void markPublished() { published = true; }
    void clearOwner(bool syncParent) { clearFreshStageOwner(parentFd, slot, syncParent); }

private:
    int parentFd;
    FreshStageOwnerSlot slot;
    fs::path rootPath;
    FreshStageOwner owner;
    std::shared_ptr<GenerationLease> stageLease;
    bool published = false;
};

bool overlaps(const fs::path &a, const fs::path &b)
{
    return StorePaths::within(a, b) || StorePaths::within(b, a);
}

void writeSelectedGenerationAt(int generationsFd, std::string_view generation, std::string_view operation,
    std::string_view priorGeneration, bool replace)
{
    const auto raw = encodeRecord(selectedGenerationValue(generation, operation, priorGeneration));
    if (!replace) {
        writePrivateFileAt(generationsFd, freshSelectedTempName, raw, "Cannot write selected store generation pointer");
        if (::renameat2(generationsFd, freshSelectedTempName, generationsFd, selectedName, RENAME_NOREPLACE) != 0)
            ioFailure("Cannot publish selected store generation pointer");
        sync(generationsFd);
        return;
    }
    writePrivateFileAt(generationsFd, selectedTempName, raw, "Cannot stage selected store generation pointer");
}

void checkIsolatedDestinationOnly(const fs::path &target, bool allowMatchingIsolatedRoot)
{
    using namespace StorePaths;
    const auto name = decodeNativePath(target);
    if (!target.is_absolute() || !target.has_filename() || target != isolatedRoot(profileAt(target))
        || target.native() != resolvedPath(name).native())
        fail(CoreErrorCode::UnsafePath, "Restore destination must use an absolute, canonical path");
    const auto active = AppPaths::resolveProfile();
    const bool matchesIsolated = allowMatchingIsolatedRoot && !active.root.empty()
        && resolvedPath(active.root) == target;
    if (!matchesIsolated) {
        for (const auto &path : {active.root, active.data, active.state, active.cache, active.config}) {
            if (!path.empty() && overlaps(target, resolvedPath(path)))
                fail(CoreErrorCode::UnsafePath, "Restore destination overlaps the caller's active profile");
        }
    }
}

void checkCheckpointSourceNotOverlapping(const fs::path &sourcePath, const fs::path &target)
{
    const auto source = StorePaths::resolvedPath(decodeNativePath(sourcePath));
    if (overlaps(target, source))
        fail(CoreErrorCode::UnsafePath, "Restore destination overlaps the checkpoint source");
}

void checkCheckpointSourceNotOverlapping(const fs::path &sourcePath, const AppPaths::Profile &profile)
{
    const auto source = StorePaths::resolvedPath(decodeNativePath(sourcePath));
    for (const auto &path : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        if (!path.empty() && overlaps(StorePaths::resolvedPath(path), source))
            fail(CoreErrorCode::UnsafePath, "Restore destination overlaps the checkpoint source");
    }
}

AppPaths::Profile resolveUsedDestination(const fs::path &destination,
    const std::optional<AppPaths::Profile> &targetProfile)
{
    if (targetProfile && targetProfile->root.empty()) {
        if (!destination.empty())
            fail(CoreErrorCode::UnsafePath, "Ordinary installation target cannot be combined with a destination path");
        try {
            (void)StorePaths::ordinaryDataRoot(*targetProfile);
        } catch (const StorePaths::Refusal &error) {
            fail(CoreErrorCode::UnsafePath, error.what());
        }
        checkedResult(HistoryPath::checkNotUnpublishedFreshRestoreStage(*targetProfile));
        return *targetProfile;
    }
    const fs::path root = targetProfile ? StorePaths::absolute(targetProfile->root) : destination;
    if (targetProfile && !destination.empty() && root != destination)
        fail(CoreErrorCode::UnsafePath, "Destination profile disagrees with destination path");
    checkIsolatedDestinationOnly(root, true);
    const auto profile = profileAt(root);
    checkedResult(HistoryPath::checkNotUnpublishedFreshRestoreStage(profile));
    return profile;
}

void checkIsolatedDestination(const fs::path &target, const fs::path &sourcePath, bool allowMatchingIsolatedRoot)
{
    checkIsolatedDestinationOnly(target, allowMatchingIsolatedRoot);
    checkCheckpointSourceNotOverlapping(sourcePath, target);
}

void checkDestination(const RestoreCheckpoint &command)
{
    checkIsolatedDestinationOnly(command.destination, false);
    checkOperationId(command.operation);
}

Value lineageValue(const CheckpointLineage &lineage)
{
    Value::Array identities;
    identities.push_back(stringValue(lineage.installation));
    identities.push_back(stringValue(lineage.coreOrigin));
    identities.push_back(stringValue(lineage.historyOrigin));
    return Value{std::move(identities)};
}

Value receipt(const CheckpointRestoreOutcome &record)
{
    auto value = object();
    setMember(value, "version", Value{std::uint64_t(1)});
    setMember(value, "operation", stringValue(record.operation));
    setMember(value, "listener", stringValue(record.listener));
    setMember(value, "source", lineageValue(record.source));
    setMember(value, "installed", lineageValue(record.installed));
    setMember(value, "generation", stringValue(record.point.generation));
    setMember(value, "digest", Value{Bytes(record.point.digest.begin(), record.point.digest.end())});
    return value;
}

void writeReceipt(const fs::path &root, const CheckpointRestoreOutcome &record)
{
    const auto raw = encodeRecord(receipt(record));
    const Descriptor dirFd(::open(root.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (dirFd.fd < 0) ioFailure("Cannot open checkpoint restore directory");
    privateDirectory(dirFd.fd);
    writePrivateFileAt(dirFd.fd, receiptTempName, raw, "Cannot write checkpoint restore outcome");
    if (::renameat2(dirFd.fd, receiptTempName, dirFd.fd, receiptName, RENAME_NOREPLACE) != 0)
        ioFailure("Cannot publish checkpoint restore outcome");
    sync(dirFd.fd);
}

// The integrity check visits pages in the order of each index. Reading the file
// from end to end first leaves it in the page cache. Closing the descriptor drops
// this process's locks on the file, so no connection to it may be open.
void readThrough(const fs::path &file, const PortableStop &stop)
{
    const Descriptor source(::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (source.fd < 0) return; // The check that follows reports it.
    (void)::posix_fadvise(source.fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    std::vector<char> buffer(1 << 20);
    while (::read(source.fd, buffer.data(), buffer.size()) > 0) checkCancelled(stop);
}

std::pair<CoreInstallation, HistoryInstallation> reopen(const HistoryPath &path, bool checkPages)
{
    const auto core = checkedResult(CoreStore::open(path.corePath()));
    const auto history = checkedResult(HistoryStore::open(path));
    if (checkPages) {
        for (const auto *db : {&PairProtocol::sql(core), &PairProtocol::sql(history)}) {
            Query check(*db, "PRAGMA quick_check");
            if (!check.next() || check.text(0) != "ok" || check.next() || Query(*db, "PRAGMA foreign_key_check").next())
                fail(CoreErrorCode::RecoveryRequired, "Restored store failed its integrity check");
        }
    }
    if (!PairProtocol::cut(core, history).complete())
        fail(CoreErrorCode::RecoveryRequired, "Restored stores do not form a settled pair");
    return {checkedResult(core.installation()), checkedResult(history.installation())};
}

std::pair<CoreInstallation, HistoryInstallation> reopen(const fs::path &root, const GenerationId &generation, bool checkPages)
{
    return reopen(checkedResult(HistoryPath::checked(profileAt(root), generation)), checkPages);
}

CheckpointRestoreOutcome replay(const RestoreCheckpoint &command)
{
    const Descriptor directory(::open(command.destination.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    privateDirectory(directory.fd);
    const Descriptor file(::openat(directory.fd, receiptName, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat info{};
    if (file.fd < 0 || ::fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode)
        || info.st_uid != geteuid() || info.st_nlink != 1 || (info.st_mode & 077)
        || info.st_size <= 0 || info.st_size > 4096)
        fail(CoreErrorCode::WrongOwner, "Restore destination already exists");
    Bytes raw(info.st_size);
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(file.fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) fail(CoreErrorCode::Storage, "Cannot read checkpoint restore outcome");
        offset += count;
    }
    auto saved = decodeRecord(raw, 32768);
    const auto *version = get<std::uint64_t>(member(saved, "version"));
    const auto *digestBytes = get<Bytes>(member(saved, "digest"));
    const auto &src = items(member(saved, "source"));
    const auto &installed = items(member(saved, "installed"));
    if (!version || *version != 1 || !digestBytes || digestBytes->size() != 32
        || src.size() != 3 || installed.size() != 3)
        fail(CoreErrorCode::Rejected, "Invalid restored installation");
    CheckpointRestoreOutcome stored{
        std::string(textMember(saved, "operation")),
        std::string(textMember(saved, "listener")),
        {std::string(asText(src[0])), std::string(asText(src[1])), std::string(asText(src[2]))},
        {std::string(asText(installed[0])), std::string(asText(installed[1])), std::string(asText(installed[2]))},
        {std::string(textMember(saved, "generation")), {}},
        true
    };
    std::ranges::copy(*digestBytes, stored.point.digest.begin());
    checkOperationId(stored.operation);
    checkIdentity(stored.listener, "listener");
    if (!isCanonicalReceiptLineage(stored.source.installation, stored.source.coreOrigin, stored.source.historyOrigin,
            stored.installed.installation, stored.installed.coreOrigin, stored.installed.historyOrigin,
            stored.point.generation))
        fail(CoreErrorCode::Rejected, "Invalid checkpoint lineage or recovery point in restore receipt");
    const auto canonicalStored = encodeRecord(receipt(stored));
    if (!std::ranges::equal(canonicalStored, raw))
        fail(CoreErrorCode::Rejected, "Non-canonical restore receipt");

    CheckpointRestoreOutcome expected{command.operation, stored.listener, command.lineage,
        stored.installed, command.point, true};
    if (!std::ranges::equal(canonicalStored, encodeRecord(receipt(expected)))
        || (!command.listener.empty() && command.listener != stored.listener))
        fail(CoreErrorCode::WrongOwner, "Restore destination belongs to another operation or selection");
    const auto [core, history] = reopen(command.destination, checkedResult(GenerationId::parse(stored.installed.installation)), false);
    if (core.writerOrigin != stored.installed.coreOrigin || history.writerOrigin != stored.installed.historyOrigin
        || core.listener != stored.listener || history.listener != stored.listener)
        fail(CoreErrorCode::RecoveryRequired, "Restore outcome does not match the installed pair");
    return stored;
}

void syncTree(const fs::path &directory, const PortableStop &stop)
{
    for (const auto &entry : fs::directory_iterator(directory)) {
        checkCancelled(stop);
        if (entry.symlink_status().type() == fs::file_type::directory) {
            syncTree(entry.path(), stop);
        } else {
            if (!StorePaths::privateFile(entry.path()))
                fail(CoreErrorCode::Storage, "Restored profile file disappeared before publication");
            const Descriptor file(::open(entry.path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (file.fd < 0) ioFailure("Cannot open restored profile file for sync");
            sync(file.fd);
        }
    }
    const Descriptor fd(::open(directory.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    privateDirectory(fd.fd);
    sync(fd.fd);
}

PortableStage stageCheckpoint(const fs::path &source, const CheckpointManifest &manifest,
    CheckpointLimits limits, const PortableStop &stop)
{
    return PortableStage([&](RecordVisitor &visitor) {
        if (auto read = readCheckpointSelection(source, manifest, visitor, limits, stop); !read)
            throw Failure{std::move(read.error())};
    }, limits.scratchBytes);
}

CheckpointRestoreOutcome restore(const RestoreCheckpoint &command, CheckpointLimits limits, const PortableStop &stop,
    const FreshRestoreProgress &progress = {})
{
    checkDestination(command);
    const auto parent = command.destination.parent_path();
    const Descriptor directory(::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    privateDirectory(directory.fd);
    if (::flock(directory.fd, LOCK_EX | LOCK_NB) != 0)
        fail(CoreErrorCode::Busy, "Restore destination parent is busy");
    const auto leaf = command.destination.filename();
    const bool reclaimed = reclaimFreshStage(directory.fd, parent, leaf.string(), progress);
    struct stat existing{};
    if (::fstatat(directory.fd, leaf.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        auto outcome = replay(command);
        sync(directory.fd);
        return outcome;
    }
    if (errno != ENOENT) ioFailure("Cannot inspect restore destination");
    if (reclaimed) sync(directory.fd);

    checkCheckpointSourceNotOverlapping(command.source, command.destination);
    const auto selection = checkedResult(inspectCheckpoint(command.source, command.lineage, command.point, limits, stop));
    if ((selection.kind == CheckpointPointKind::Prefix || !selection.unrecoveredSuffix.empty()) && !command.acceptPrefix)
        fail(CoreErrorCode::Rejected, "Restore choice omits a checkpoint suffix. Acknowledge the prefix explicitly");
    const auto &suffix = selection.unrecoveredSuffix;
    if (command.omittedThrough && *command.omittedThrough != (suffix.empty() ? std::string() : suffix.back().generation))
        fail(CoreErrorCode::Rejected, "This point now leaves out other parts of the copies than before. Look at it again");
    auto listener = selection.manifest.localListener;
    if (listener.empty()) listener = command.listener;
    else if (!command.listener.empty() && command.listener != listener)
        fail(CoreErrorCode::WrongOwner, "Explicit listener differs from the verified checkpoint listener");
    if (listener.empty())
        fail(CoreErrorCode::Rejected, "Checkpoint listener is unknown. Select the listener explicitly");
    checkIdentity(listener, "listener");

    const auto stage = stageCheckpoint(command.source, selection.manifest, limits, stop);
    checkCancelled(stop);
    const auto generation = GenerationId::mint();
    OwnedFreshStage staging(directory.fd, parent, leaf.string(), generation, command.operation);
    const auto &root = staging.path();
    const auto path = checkedResult(HistoryPath::forFreshStaging(profileAt(root), generation));
    PairProtocol::restoreFresh(path, stage, {listener, command.lineage.coreOrigin}, stop, staging.leaseSlot());

    const auto [core, history] = reopen(path, true);
    if (core.listener != listener || history.listener != listener || core.writerOrigin == history.writerOrigin
        || core.writerOrigin == command.lineage.coreOrigin || core.writerOrigin == command.lineage.historyOrigin
        || history.writerOrigin == command.lineage.coreOrigin || history.writerOrigin == command.lineage.historyOrigin)
        fail(CoreErrorCode::RecoveryRequired, "Restored pair has unexpected installation identities");
    {
        const auto verifyCore = checkedResult(CoreStore::open(path.corePath()));
        const auto verifyHistory = checkedResult(HistoryStore::open(path));
        staging.recordStagedCut(readStagedStoreCut(verifyCore, verifyHistory));
    }
    CheckpointRestoreOutcome outcome{command.operation, listener, command.lineage,
        {generation.text(), core.writerOrigin, history.writerOrigin}, command.point};
    writeReceipt(root, outcome);
    for (const auto *sub : {"state", "cache", "config"})
        createPrivateDirectories(root / sub);
    {
        const Descriptor generationsFd(::open((root / "data" / "generations").c_str(),
            O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (generationsFd.fd < 0) ioFailure("Cannot open restored generations directory");
        privateDirectory(generationsFd.fd);
        writeSelectedGenerationAt(generationsFd.fd, generation.text(), command.operation, {}, false);
    }
    syncTree(root, stop);
    if (progress) progress(FreshRestorePhase::BeforePublish);
    checkCancelled(stop);
    if (::renameat2(directory.fd, root.filename().c_str(), directory.fd, leaf.c_str(), RENAME_NOREPLACE) != 0)
        ioFailure("Cannot publish restored profile");
    staging.markPublished();
    sync(directory.fd);
    if (progress) progress(FreshRestorePhase::AfterPublishBeforeOwnerClear);
    staging.clearOwner(true);
    return outcome;
}

std::string_view reconciliationName(ListenerReconciliation value)
{
    switch (value) {
    case ListenerReconciliation::None: return "none";
    case ListenerReconciliation::Link: return "link";
    case ListenerReconciliation::KeepSeparate: return "keep-separate";
    }
    fail(CoreErrorCode::Rejected, "Unknown listener reconciliation choice");
}

ListenerReconciliation parseReconciliation(std::string_view name)
{
    if (name == "none") return ListenerReconciliation::None;
    if (name == "link") return ListenerReconciliation::Link;
    if (name == "keep-separate") return ListenerReconciliation::KeepSeparate;
    fail(CoreErrorCode::Rejected, "Invalid listener reconciliation record");
}

// A new installation is the one stage without a prior generation.
struct UsedStageOwner {
    std::string stage, priorGeneration, operation;
    std::uint64_t dev = 0, ino = 0, fsid = 0;
    std::optional<StagedStoreCut> stagedCut;
    bool reclaiming = false;
};

std::string usedStageName(std::string_view stage)
{
    return std::string(usedStagePrefix) + std::string(stage);
}

std::string reclaimStageName(std::string_view stage)
{
    return std::string(reclaimPrefix) + std::string(stage);
}

Value usedStageOwnerValue(const UsedStageOwner &owner)
{
    auto body = object();
    setMember(body, "version", Value{std::uint64_t(1)});
    setMember(body, "kind", stringValue(owner.priorGeneration.empty() ? "new-installation" : "used-generation"));
    setMember(body, "stage", stringValue(owner.stage));
    setMember(body, "dev", Value{owner.dev});
    setMember(body, "ino", Value{owner.ino});
    if (owner.fsid != 0)
        setMember(body, "fsid", Value{owner.fsid});
    if (!owner.priorGeneration.empty())
        setMember(body, "prior_generation", stringValue(owner.priorGeneration));
    setMember(body, "operation", stringValue(owner.operation));
    if (owner.stagedCut) {
        setMember(body, "core_frontier", Value{owner.stagedCut->coreFrontier});
        setMember(body, "history_frontier", Value{owner.stagedCut->historyFrontier});
        setMember(body, "core_stamp_serial", Value{owner.stagedCut->coreStampSerial});
        setMember(body, "core_stamp_token", stringValue(owner.stagedCut->coreStampToken));
        setMember(body, "history_stamp_serial", Value{owner.stagedCut->historyStampSerial});
        setMember(body, "history_stamp_token", stringValue(owner.stagedCut->historyStampToken));
    }
    if (owner.reclaiming)
        setMember(body, "reclaiming", Value{true});
    return body;
}

UsedStageOwner decodeUsedStageOwner(ByteView raw)
{
    const auto saved = decodeRecord(raw, 32768);
    UsedStageOwner owner{
        std::string(textMember(saved, "stage")),
        std::string(textMember(saved, "prior_generation")),
        std::string(textMember(saved, "operation")),
        requiredUnsigned(saved, "dev", "Invalid activation staging owner device"),
        requiredUnsigned(saved, "ino", "Invalid activation staging owner inode"),
        0,
        std::nullopt,
        false
    };
    if (const auto *fsidVal = member(saved, "fsid")) {
        const auto *fsid = get<std::uint64_t>(fsidVal);
        if (!fsid || *fsid == 0 || owner.dev == 0 || owner.ino == 0)
            fail(CoreErrorCode::UnsafePath, "Invalid activation staging owner filesystem ID");
        owner.fsid = *fsid;
    }
    const bool hasCut = member(saved, "core_frontier") || member(saved, "history_frontier")
        || member(saved, "core_stamp_serial") || member(saved, "core_stamp_token")
        || member(saved, "history_stamp_serial") || member(saved, "history_stamp_token");
    if (hasCut) {
        const auto *coreToken = get<std::string>(member(saved, "core_stamp_token"));
        const auto *historyToken = get<std::string>(member(saved, "history_stamp_token"));
        if (!coreToken || !historyToken)
            fail(CoreErrorCode::UnsafePath, "Invalid activation staging cut metadata");
        StagedStoreCut cut{
            requiredUnsigned(saved, "core_frontier", "Invalid activation staging core frontier"),
            requiredUnsigned(saved, "history_frontier", "Invalid activation staging history frontier"),
            requiredUnsigned(saved, "core_stamp_serial", "Invalid activation staging core stamp serial"),
            *coreToken,
            requiredUnsigned(saved, "history_stamp_serial", "Invalid activation staging history stamp serial"),
            *historyToken
        };
        if (owner.dev == 0 || owner.ino == 0
            || (cut.coreStampSerial == 0) != cut.coreStampToken.empty()
            || (cut.historyStampSerial == 0) != cut.historyStampToken.empty())
            fail(CoreErrorCode::UnsafePath, "Invalid activation staging cut metadata");
        owner.stagedCut = std::move(cut);
    }
    if (const auto *reclaimingVal = member(saved, "reclaiming")) {
        const auto *flag = get<bool>(reclaimingVal);
        if (!flag || !*flag)
            fail(CoreErrorCode::UnsafePath, "Invalid activation staging ownership record");
        owner.reclaiming = true;
    }
    if (!validLeafName(owner.stage) || !GenerationId::parse(owner.stage)
        || (!owner.priorGeneration.empty() && !GenerationId::parse(owner.priorGeneration))
        || owner.stage == owner.priorGeneration || owner.operation.empty() || owner.operation.size() > 128
        || owner.operation.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos
        || (owner.dev == 0) != (owner.ino == 0)
        || !std::ranges::equal(encodeRecord(usedStageOwnerValue(owner)), raw))
        fail(CoreErrorCode::UnsafePath, "Invalid activation staging ownership record");
    return owner;
}

void writeUsedStageOwner(int generationsFd, const UsedStageOwner &owner)
{
    const auto raw = encodeRecord(usedStageOwnerValue(owner));
    writePrivateFileAt(generationsFd, stageOwnerTempName, raw, "Cannot record activation staging ownership");
    if (::renameat(generationsFd, stageOwnerTempName, generationsFd, stageOwnerName) != 0)
        ioFailure("Cannot publish activation staging ownership");
    sync(generationsFd);
}

void removeTempSelectedIfPresent(int generationsFd)
{
    if (!hasOwnedTempFile(generationsFd, selectedTempName, "Cannot inspect staged selection pointer"))
        return;
    if (::unlinkat(generationsFd, selectedTempName, 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove staged selection pointer");
}

void unlinkStageLock(int generationsFd, std::string_view stage, bool leaseHeld)
{
    const auto lockName = std::string(stage) + ".lock";
    Descriptor lockFd(-1);
    if (!leaseHeld) {
        struct stat lockInfo{};
        if (::fstatat(generationsFd, lockName.c_str(), &lockInfo, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) return;
            ioFailure("Cannot inspect interrupted generation lease");
        }
        checkOwnedFileStat(lockInfo, true);
        lockFd.fd = ::openat(generationsFd, lockName.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (lockFd.fd < 0) fail(CoreErrorCode::UnsafePath, "Cannot open interrupted generation lease");
        if (::flock(lockFd.fd, LOCK_EX | LOCK_NB) != 0)
            fail(errno == EWOULDBLOCK ? CoreErrorCode::Busy : CoreErrorCode::Storage,
                "Interrupted generation stage is busy");
    }
    if (::unlinkat(generationsFd, lockName.c_str(), 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove interrupted generation lease");
}

bool quarantineUsedStageDir(int generationsFd, UsedStageOwner &owner, std::string_view sourceName,
    const ActivationProgress &progress = {})
{
    const std::string source(sourceName);
    {
        const Descriptor stageFd(::openat(generationsFd, source.c_str(),
            O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (stageFd.fd < 0) {
            if (errno == ENOENT) return false;
            fail(CoreErrorCode::UnsafePath, "Cannot open interrupted activation staging generation");
        }
        const auto info = privateDirectory(stageFd.fd);
        const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(stageFd.fd);
        if (owner.dev == 0 && owner.ino == 0) {
            owner.dev = static_cast<std::uint64_t>(info.st_dev);
            owner.ino = static_cast<std::uint64_t>(info.st_ino);
            owner.fsid = liveFsid;
        } else if (!muzaiten::fs_identity::stageDeviceMatches(
                owner.dev, owner.fsid, static_cast<std::uint64_t>(info.st_dev), liveFsid)
            || static_cast<std::uint64_t>(info.st_ino) != owner.ino) {
            fail(CoreErrorCode::UnsafePath, "Activation staging directory does not match its ownership record");
        }
    }
    const auto reclaimName = reclaimStageName(owner.stage);
    // Atomically move the staged directory to a dot-prefixed reclaim name outside
    // the generation namespace before deleting any contents or clearing ownership.
    if (::renameat2(generationsFd, source.c_str(), generationsFd, reclaimName.c_str(), RENAME_NOREPLACE) != 0)
        ioFailure("Cannot quarantine interrupted activation staging generation");
    sync(generationsFd);
    if (progress) progress(ActivationPhase::AfterReclaimQuarantine);
    owner.reclaiming = true;
    writeUsedStageOwner(generationsFd, owner);
    if (progress) progress(ActivationPhase::AfterReclaimOwnerMarked);
    return true;
}

void removeQuarantinedUsedStage(int generationsFd, const fs::path &generationsDir,
    const UsedStageOwner &owner, bool leaseHeld)
{
    const auto reclaimName = reclaimStageName(owner.stage);
    const auto expectedGenDir = generationsDir / usedStageName(owner.stage);
    const Descriptor reclaimFd(::openat(generationsFd, reclaimName.c_str(),
        O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (reclaimFd.fd >= 0) {
        const auto info = privateDirectory(reclaimFd.fd);
        const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(reclaimFd.fd);
        if (owner.dev == 0 || owner.ino == 0
            || !muzaiten::fs_identity::stageDeviceMatches(
                owner.dev, owner.fsid, static_cast<std::uint64_t>(info.st_dev), liveFsid)
            || static_cast<std::uint64_t>(info.st_ino) != owner.ino)
            fail(CoreErrorCode::UnsafePath,
                "Quarantined activation staging directory does not match its ownership record");
        removeOwnedGenerationDir(reclaimFd.fd, expectedGenDir);
        if (::unlinkat(generationsFd, reclaimName.c_str(), AT_REMOVEDIR) != 0)
            ioFailure("Cannot remove quarantined activation staging generation");
    } else if (errno != ENOENT) {
        fail(CoreErrorCode::UnsafePath, "Cannot open quarantined activation staging generation");
    }
    unlinkStageLock(generationsFd, owner.stage, leaseHeld);
    sync(generationsFd);
}

class OwnedUsedStage {
public:
    OwnedUsedStage(int dirFd, fs::path dirPath, const GenerationId &generation, const std::string &priorGeneration,
        const std::string &operation, ActivationProgress phaseProgress = {})
        : generationsFd(dirFd),
          generationsDir(std::move(dirPath)),
          owner{generation.text(), priorGeneration, operation, 0, 0, 0, std::nullopt, false},
          progress(std::move(phaseProgress))
    {
        writeUsedStageOwner(generationsFd, owner);
    }

    std::shared_ptr<GenerationLease> *leaseSlot() { return &stageLease; }

    void recordCreatedInode()
    {
        const auto privateName = usedStageName(owner.stage);
        const Descriptor fd(::openat(generationsFd, privateName.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (fd.fd < 0) ioFailure("Cannot inspect activation staging directory");
        const auto info = privateDirectory(fd.fd);
        owner.dev = static_cast<std::uint64_t>(info.st_dev);
        owner.ino = static_cast<std::uint64_t>(info.st_ino);
        owner.fsid = muzaiten::fs_identity::filesystemIdForFd(fd.fd);
        writeUsedStageOwner(generationsFd, owner);
    }

    void recordStagedCut(const StagedStoreCut &cut)
    {
        owner.stagedCut = cut;
        writeUsedStageOwner(generationsFd, owner);
    }

    void markPromoted() { promoted = true; }

    ~OwnedUsedStage()
    {
        if (published) return;
        try {
            if (progress) progress(ActivationPhase::BeforeStageCleanup);
            const auto currentName = promoted ? owner.stage : usedStageName(owner.stage);
            if (stageLease) {
                if (quarantineUsedStageDir(generationsFd, owner, currentName)) {
                    removeQuarantinedUsedStage(generationsFd, generationsDir, owner, /*leaseHeld=*/true);
                } else {
                    unlinkStageLock(generationsFd, owner.stage, /*leaseHeld=*/true);
                    sync(generationsFd);
                }
                stageLease.reset();
                removeTempSelectedIfPresent(generationsFd);
                clearFreshStageOwner(generationsFd, true);
            } else {
                const auto privateName = usedStageName(owner.stage);
                struct stat stageInfo{};
                const bool missingPrivate =
                    ::fstatat(generationsFd, privateName.c_str(), &stageInfo, AT_SYMLINK_NOFOLLOW) != 0
                    && errno == ENOENT;
                const bool missingPublic =
                    ::fstatat(generationsFd, owner.stage.c_str(), &stageInfo, AT_SYMLINK_NOFOLLOW) != 0
                    && errno == ENOENT;
                if (missingPrivate && missingPublic) {
                    unlinkStageLock(generationsFd, owner.stage, /*leaseHeld=*/false);
                    removeTempSelectedIfPresent(generationsFd);
                    clearFreshStageOwner(generationsFd, true);
                }
            }
        } catch (...) {
        }
    }

    OwnedUsedStage(const OwnedUsedStage &) = delete;
    OwnedUsedStage &operator=(const OwnedUsedStage &) = delete;

    void markPublished() { published = true; }

private:
    int generationsFd;
    fs::path generationsDir;
    UsedStageOwner owner;
    ActivationProgress progress;
    std::shared_ptr<GenerationLease> stageLease;
    bool promoted = false;
    bool published = false;
};

struct ActivationReceipt {
    std::uint64_t version = 2;
    CheckpointActivationOutcome outcome;
    bool acceptPrefix = false;
    std::string explicitListener;
    std::string priorOperation;
    std::string legacyAdoption;
};

Value activationReceiptValue(const ActivationReceipt &record)
{
    auto body = object();
    setMember(body, "version", Value{record.version});
    setMember(body, "operation", stringValue(record.outcome.operation));
    setMember(body, "prior_generation", stringValue(record.outcome.priorGeneration));
    setMember(body, "local_listener", stringValue(record.outcome.localListener));
    setMember(body, "reconciled_listener", stringValue(record.outcome.reconciledListener.value_or("")));
    setMember(body, "reconciliation", stringValue(reconciliationName(record.outcome.reconciliation)));
    setMember(body, "source", lineageValue(record.outcome.source));
    setMember(body, "installed", lineageValue(record.outcome.installed));
    setMember(body, "generation", stringValue(record.outcome.point.generation));
    setMember(body, "digest", Value{Bytes(record.outcome.point.digest.begin(), record.outcome.point.digest.end())});
    setMember(body, "accept_prefix", Value{record.acceptPrefix});
    setMember(body, "explicit_listener", stringValue(record.explicitListener));
    if (record.version >= 2 && !record.priorOperation.empty())
        setMember(body, "prior_operation", stringValue(record.priorOperation));
    if (!record.legacyAdoption.empty())
        setMember(body, "legacy_adoption", stringValue(record.legacyAdoption));
    return body;
}

std::optional<ActivationReceipt> readActivationReceipt(const fs::path &generationDir,
    std::string_view expectedGeneration = {})
{
    const Descriptor dirFd(::open(generationDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (dirFd.fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        fail(errno == ELOOP || errno == ENOTDIR ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open activation generation directory");
    }
    privateDirectory(dirFd.fd);
    const auto raw = readPrivateFileAt(dirFd.fd, activationReceiptName, 8192, CoreErrorCode::UnsafePath,
        "Invalid activation receipt");
    if (!raw) return std::nullopt;
    const auto saved = decodeRecord(*raw, 32768);
    const auto *version = get<std::uint64_t>(member(saved, "version"));
    const auto *acceptPrefix = get<bool>(member(saved, "accept_prefix"));
    const auto *digestBytes = get<Bytes>(member(saved, "digest"));
    const auto &src = items(member(saved, "source"));
    const auto &inst = items(member(saved, "installed"));
    if (!version || (*version != 1 && *version != 2) || !acceptPrefix || !digestBytes || digestBytes->size() != 32
        || src.size() != 3 || inst.size() != 3)
        fail(CoreErrorCode::Rejected, "Malformed activation receipt");
    ActivationReceipt parsed;
    parsed.version = *version;
    parsed.acceptPrefix = *acceptPrefix;
    parsed.explicitListener = std::string(textMember(saved, "explicit_listener"));
    if (const auto *priorOpVal = member(saved, "prior_operation")) {
        if (*version == 1)
            fail(CoreErrorCode::Rejected, "Malformed activation receipt");
        const auto *priorOpText = get<std::string>(priorOpVal);
        if (!priorOpText || priorOpText->empty())
            fail(CoreErrorCode::Rejected, "Malformed activation receipt");
        checkOperationId(*priorOpText);
        parsed.priorOperation = *priorOpText;
    }
    if (const auto *legacyVal = member(saved, "legacy_adoption")) {
        const auto *legacyText = get<std::string>(legacyVal);
        if (!legacyText || legacyText->empty())
            fail(CoreErrorCode::Rejected, "Malformed activation receipt");
        parsed.legacyAdoption = *legacyText;
    }
    parsed.outcome.operation = std::string(textMember(saved, "operation"));
    parsed.outcome.priorGeneration = std::string(textMember(saved, "prior_generation"));
    parsed.outcome.localListener = std::string(textMember(saved, "local_listener"));
    if (const auto rec = textMember(saved, "reconciled_listener"); !rec.empty())
        parsed.outcome.reconciledListener = std::string(rec);
    parsed.outcome.reconciliation = parseReconciliation(textMember(saved, "reconciliation"));
    parsed.outcome.source = {std::string(asText(src[0])), std::string(asText(src[1])), std::string(asText(src[2]))};
    parsed.outcome.installed = {std::string(asText(inst[0])), std::string(asText(inst[1])), std::string(asText(inst[2]))};
    parsed.outcome.point.generation = std::string(textMember(saved, "generation"));
    std::ranges::copy(*digestBytes, parsed.outcome.point.digest.begin());
    if (!isCanonicalTypeId(parsed.outcome.localListener, "listener")
        || (parsed.outcome.reconciledListener && !isCanonicalTypeId(*parsed.outcome.reconciledListener, "listener"))
        || (!parsed.explicitListener.empty() && !isCanonicalTypeId(parsed.explicitListener, "listener")))
        fail(CoreErrorCode::Rejected, "Invalid listener ID in activation receipt");
    if (!isConsistentActivationReconciliation(reconciliationName(parsed.outcome.reconciliation),
            parsed.outcome.reconciledListener.value_or(""), parsed.explicitListener))
        fail(CoreErrorCode::Rejected, "Inconsistent listener reconciliation in activation receipt");
    checkOperationId(parsed.outcome.operation);
    if (!parsed.priorOperation.empty() && parsed.priorOperation == parsed.outcome.operation)
        fail(CoreErrorCode::Rejected, "Invalid prior operation ID in activation receipt");
    const auto priorGen = checkedResult(GenerationId::parse(parsed.outcome.priorGeneration));
    const auto installedGen = checkedResult(GenerationId::parse(parsed.outcome.installed.installation));
    const std::string expectedGen = expectedGeneration.empty()
        ? generationDir.filename().string()
        : std::string(expectedGeneration);
    if (installedGen.text() != expectedGen)
        fail(CoreErrorCode::RecoveryRequired, "Activation receipt does not match its generation directory");
    if (priorGen.text() == installedGen.text())
        fail(CoreErrorCode::Rejected, "Activation receipt has a self-referential prior generation");
    if (!isCanonicalReceiptLineage(parsed.outcome.source.installation, parsed.outcome.source.coreOrigin,
            parsed.outcome.source.historyOrigin, parsed.outcome.installed.installation,
            parsed.outcome.installed.coreOrigin, parsed.outcome.installed.historyOrigin,
            parsed.outcome.point.generation))
        fail(CoreErrorCode::Rejected, "Invalid checkpoint lineage or recovery point in activation receipt");
    if (!parsed.legacyAdoption.empty())
        (void)checkedResult(GenerationId::parse(parsed.legacyAdoption));
    if (!std::ranges::equal(encodeRecord(activationReceiptValue(parsed)), *raw))
        fail(CoreErrorCode::Rejected, "Non-canonical activation receipt");
    return parsed;
}

void writeActivationReceipt(const fs::path &generationDir, const ActivationReceipt &record,
    const ActivationProgress &progress = {})
{
    const Descriptor dirFd(::open(generationDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (dirFd.fd < 0) ioFailure("Cannot open activation generation directory");
    privateDirectory(dirFd.fd);
    const auto raw = encodeRecord(activationReceiptValue(record));
    {
        const Descriptor file(::openat(dirFd.fd, activationReceiptTempName,
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (file.fd < 0) ioFailure("Cannot write activation receipt");
        if (progress) progress(ActivationPhase::BeforeReceiptPublish);
        for (std::size_t offset = 0; offset < raw.size();) {
            const auto count = ::write(file.fd, raw.data() + offset, raw.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) ioFailure("Cannot write activation receipt");
            offset += static_cast<std::size_t>(count);
        }
        sync(file.fd);
    }
    if (::renameat(dirFd.fd, activationReceiptTempName, dirFd.fd, activationReceiptName) != 0)
        ioFailure("Cannot publish activation receipt");
    sync(dirFd.fd);
    if (progress) progress(ActivationPhase::AfterReceiptPublish);
}

// A prepared activation generation (one whose ownership record carries stagedCut,
// or that already holds activation-receipt.cbor) is provably unpublished only while
// its directory matches the recorded inode, .selected.cbor.tmp matches the ownership
// record, any present activation-receipt.cbor matches the ownership record (required
// once promoted into the GenerationId namespace), and neither store has accepted any
// post-staging write.
bool isUnpublishedInFlightStage(const AppPaths::Profile &profile, int generationsFd,
    const fs::path &generationsDir, const UsedStageOwner &owner, bool inPrivateStage)
{
    if (owner.dev == 0 || owner.ino == 0 || !owner.stagedCut) return false;
    try {
        const std::string dirName = inPrivateStage ? usedStageName(owner.stage) : owner.stage;
        const Descriptor stageFd(::openat(generationsFd, dirName.c_str(),
            O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (stageFd.fd < 0) return false;
        const auto dirInfo = privateDirectory(stageFd.fd);
        const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(stageFd.fd);
        if (!muzaiten::fs_identity::stageDeviceMatches(
                owner.dev, owner.fsid, static_cast<std::uint64_t>(dirInfo.st_dev), liveFsid)
            || static_cast<std::uint64_t>(dirInfo.st_ino) != owner.ino)
            return false;

        const auto stagedPointer = readPrivateFileAt(generationsFd, selectedTempName, 4096,
            CoreErrorCode::RecoveryRequired, "Invalid staged selection pointer");
        if (!stagedPointer) return false;
        const auto expectedPointer = encodeRecord(
            selectedGenerationValue(owner.stage, owner.operation, owner.priorGeneration));
        if (!std::ranges::equal(*stagedPointer, expectedPointer)) return false;

        struct stat receiptStat{};
        if (owner.priorGeneration.empty()) {
            const auto raw = readPrivateFileAt(stageFd.fd, newInstallationName, 4096,
                CoreErrorCode::RecoveryRequired, "Invalid new installation receipt");
            const auto receipt = raw ? decodeNewInstallation(*raw) : CoreResult<FreshRestoreSelectionReceipt>(
                std::unexpected(CoreError{CoreErrorCode::Unopened, {}}));
            if (raw ? !receipt || receipt->installedGeneration.text() != owner.stage || receipt->operation != owner.operation
                    : !inPrivateStage)
                return false;
        } else if (::fstatat(stageFd.fd, activationReceiptName, &receiptStat, AT_SYMLINK_NOFOLLOW) == 0) {
            const auto receipt = readActivationReceipt(generationsDir / dirName, owner.stage);
            if (!receipt || receipt->outcome.installed.installation != owner.stage
                || receipt->outcome.operation != owner.operation
                || receipt->outcome.priorGeneration != owner.priorGeneration)
                return false;
        } else if (errno != ENOENT || !inPrivateStage) {
            return false;
        }

        const auto stageGen = checkedResult(GenerationId::parse(owner.stage));
        const auto stagePath = inPrivateStage
            ? checkedResult(HistoryPath::forStagingDirectory(profile, stageGen, dirName))
            : checkedResult(HistoryPath::checked(profile, stageGen));
        if (!stagePath.storesExist()) return false;
        const auto core = checkedResult(CoreStore::open(stagePath.corePath()));
        const auto history = checkedResult(HistoryStore::open(stagePath));
        if (!PairProtocol::cut(core, history).complete()) return false;
        const auto coreMeta = checkedResult(core.installation());
        const auto historyMeta = checkedResult(history.installation());
        if (coreMeta.localGeneration != owner.stage || historyMeta.localGeneration != owner.stage)
            return false;
        return readStagedStoreCut(core, history) == *owner.stagedCut;
    } catch (const Failure &) {
        return false;
    }
}

bool hasMatchingStagedPointer(int generationsFd, const UsedStageOwner &owner)
{
    try {
        const auto stagedPointer = readPrivateFileAt(generationsFd, selectedTempName, 4096,
            CoreErrorCode::RecoveryRequired, "Invalid staged selection pointer");
        if (!stagedPointer) return false;
        const auto expectedPointer = encodeRecord(
            selectedGenerationValue(owner.stage, owner.operation, owner.priorGeneration));
        return std::ranges::equal(*stagedPointer, expectedPointer);
    } catch (const Failure &) {
        return false;
    }
}

struct LegacyAdoptionRoot {
    std::string anchor;
    std::string operation;
};

LegacyAdoptionRoot decodeLegacyAdoptionRoot(ByteView raw)
{
    const auto parsed = native::parseJson(
        std::string_view(reinterpret_cast<const char *>(raw.data()), raw.size()));
    if (!parsed || !parsed->is_object())
        fail(CoreErrorCode::RecoveryRequired, "Invalid legacy adoption receipt");
    const auto &receipt = *parsed;
    const auto *input = native::getObject(receipt, "input");
    const auto anchor = native::getString(receipt, "generation");
    const auto operation = input ? native::getString(*input, "operation") : std::string{};
    if (native::getString(receipt, "schema") != "muzaiten-legacy-preparation/2"
        || native::getString(receipt, "prior_selector") != "legacy"
        || !GenerationId::parse(anchor))
        fail(CoreErrorCode::RecoveryRequired, "Invalid legacy adoption receipt");
    checkOperationId(operation);
    return {anchor, operation};
}

std::set<std::string> collectProtectedLineageGenerations(const AppPaths::Profile &profile,
    const fs::path &generationsDir, int generationsFd,
    const std::optional<SelectedGenerationRecord> &selected, std::string_view protectedPrior)
{
    std::set<std::string> protectedGenerations;
    const auto walkFrom = [&](std::string cursor) {
        int hops = 0;
        std::set<std::string> visited;
        while (!cursor.empty()) {
            if (!visited.insert(cursor).second)
                fail(CoreErrorCode::RecoveryRequired, "Activation receipt lineage contains a cycle");
            protectedGenerations.insert(cursor);
            const auto receipt = readActivationReceipt(generationsDir / cursor);
            if (!receipt) break;
            if (++hops > kMaxActivationLineageDepth)
                fail(CoreErrorCode::RecoveryRequired, "Activation receipt lineage exceeds the maximum depth");
            if (!receipt->legacyAdoption.empty())
                protectedGenerations.insert(receipt->legacyAdoption);
            cursor = receipt->outcome.priorGeneration;
        }
    };
    if (selected) {
        walkFrom(selected->generation.text());
        if (!selected->priorGeneration.empty() && !protectedGenerations.contains(selected->priorGeneration))
            walkFrom(selected->priorGeneration);
    }
    if (!protectedPrior.empty() && !protectedGenerations.contains(std::string(protectedPrior)))
        walkFrom(std::string(protectedPrior));

    const auto freshRestore = HistoryPath::readFreshRestoreReceipt(profile);
    if (freshRestore) {
        protectedGenerations.insert(freshRestore->installedGeneration.text());
    } else if (freshRestore.error().code != CoreErrorCode::Unopened) {
        fail(CoreErrorCode::RecoveryRequired, freshRestore.error().detail);
    }
    if (const auto managed = readPrivateFileAt(generationsFd, legacyAdoptionName, 1024 * 1024,
            CoreErrorCode::WrongOwner, "Invalid legacy adoption receipt")) {
        protectedGenerations.insert(decodeLegacyAdoptionRoot(*managed).anchor);
    }
    return protectedGenerations;
}

bool reclaimUsedStage(const AppPaths::Profile &profile, const fs::path &generationsDir, int generationsFd,
    const std::optional<SelectedGenerationRecord> &selected, std::string_view protectedPrior,
    const ActivationProgress &progress = {})
{
    const auto validateRecoveryTemps = [&] {
        const bool hasOwnerTemp = hasOwnedTempFile(generationsFd, stageOwnerTempName,
            "Cannot inspect temporary activation staging ownership");
        const bool hasSelectedTemp = hasOwnedTempFile(generationsFd, selectedTempName,
            "Cannot inspect temporary selection pointer");
        return std::pair{hasOwnerTemp, hasSelectedTemp};
    };

    const auto raw = readPrivateFileAt(generationsFd, stageOwnerName, 4096, CoreErrorCode::UnsafePath,
        "Invalid activation staging ownership file");
    if (!raw) {
        const auto [hasOwnerTemp, hasSelectedTemp] = validateRecoveryTemps();
        if (hasOwnerTemp) removeTempOwnerIfPresent(generationsFd);
        if (hasSelectedTemp) removeTempSelectedIfPresent(generationsFd);
        return hasOwnerTemp || hasSelectedTemp;
    }
    UsedStageOwner owner = decodeUsedStageOwner(*raw);
    const auto privateName = usedStageName(owner.stage);
    const auto reclaimName = reclaimStageName(owner.stage);
    const auto statEntry = [&](const char *name, const char *errMsg) {
        struct stat info{};
        if (::fstatat(generationsFd, name, &info, AT_SYMLINK_NOFOLLOW) == 0) return true;
        if (errno == ENOENT) return false;
        ioFailure(errMsg);
        return false;
    };
    const bool privateExists = statEntry(privateName.c_str(), "Cannot inspect private activation staging directory");
    const bool publicExists = statEntry(owner.stage.c_str(), "Cannot inspect interrupted activation staging generation");
    const bool reclaimExists = statEntry(reclaimName.c_str(), "Cannot inspect quarantined activation staging generation");

    if (selected && selected->generation.text() == owner.stage) {
        if (owner.reclaiming || privateExists || reclaimExists
            || owner.operation != selected->operation
            || owner.priorGeneration != selected->priorGeneration)
            fail(CoreErrorCode::RecoveryRequired,
                "Selected generation conflicts with an interrupted reclaim");
        // Validate every recovery temporary file before clearing any recovery evidence.
        (void)validateRecoveryTemps();
        // Activation already published selected.cbor before exiting; keep the published generation.
        removeTempSelectedIfPresent(generationsFd);
        clearFreshStageOwner(generationsFd, false);
        return true;
    }
    const auto protectedGenerations = collectProtectedLineageGenerations(
        profile, generationsDir, generationsFd, selected, protectedPrior);
    if (protectedGenerations.contains(owner.stage))
        fail(CoreErrorCode::RecoveryRequired,
            "Activation ownership record points to a published generation in the selected lineage");

    const int presentCount = int(privateExists) + int(publicExists) + int(reclaimExists);
    if (presentCount > 1)
        fail(CoreErrorCode::UnsafePath,
            "Activation staging directory conflicts with another staging state");

    const auto expectedStageGenDir = generationsDir / privateName;
    if (owner.reclaiming) {
        if (privateExists || publicExists)
            fail(CoreErrorCode::UnsafePath,
                "Reclaiming activation staging generation unexpectedly exists");
        (void)validateRecoveryTemps();
        removeQuarantinedUsedStage(generationsFd, generationsDir, owner, /*leaseHeld=*/false);
        removeTempSelectedIfPresent(generationsFd);
        clearFreshStageOwner(generationsFd, false);
        return true;
    }

    if (reclaimExists) {
        {
            const Descriptor reclaimFd(::openat(generationsFd, reclaimName.c_str(),
                O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (reclaimFd.fd < 0)
                fail(CoreErrorCode::UnsafePath, "Cannot open quarantined activation staging generation");
            const auto info = privateDirectory(reclaimFd.fd);
            const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(reclaimFd.fd);
            if (owner.dev == 0 && owner.ino == 0) {
                struct stat receiptStat{};
                if (::fstatat(reclaimFd.fd, activationReceiptName, &receiptStat, AT_SYMLINK_NOFOLLOW) == 0)
                    fail(CoreErrorCode::RecoveryRequired,
                        "Quarantined unpinned activation stage unexpectedly holds a receipt");
                if (errno != ENOENT)
                    ioFailure("Cannot inspect quarantined activation stage");
                owner.dev = static_cast<std::uint64_t>(info.st_dev);
                owner.ino = static_cast<std::uint64_t>(info.st_ino);
                owner.fsid = liveFsid;
            } else if (!muzaiten::fs_identity::stageDeviceMatches(
                    owner.dev, owner.fsid, static_cast<std::uint64_t>(info.st_dev), liveFsid)
                || static_cast<std::uint64_t>(info.st_ino) != owner.ino) {
                fail(CoreErrorCode::RecoveryRequired,
                    "Quarantined activation staging directory does not match its ownership record");
            }
            if (owner.stagedCut && !hasMatchingStagedPointer(generationsFd, owner))
                fail(CoreErrorCode::RecoveryRequired,
                    "Quarantined activation staging directory may already have been published");
            (void)validateOwnedGenerationDir(reclaimFd.fd, expectedStageGenDir);
        }
        (void)validateRecoveryTemps();
        removeTempOwnerIfPresent(generationsFd);
        owner.reclaiming = true;
        writeUsedStageOwner(generationsFd, owner);
        removeQuarantinedUsedStage(generationsFd, generationsDir, owner, /*leaseHeld=*/false);
        removeTempSelectedIfPresent(generationsFd);
        clearFreshStageOwner(generationsFd, false);
        return true;
    }

    if (presentCount == 0) {
        if (owner.stagedCut)
            fail(CoreErrorCode::RecoveryRequired,
                "Prepared activation staging directory is missing");
        (void)validateRecoveryTemps();
        unlinkStageLock(generationsFd, owner.stage, /*leaseHeld=*/false);
        sync(generationsFd);
        removeTempSelectedIfPresent(generationsFd);
        clearFreshStageOwner(generationsFd, false);
        return true;
    }

    const auto stageGen = checkedResult(GenerationId::parse(owner.stage));
    const std::string sourceName = privateExists ? privateName : owner.stage;
    const auto stagePath = privateExists
        ? checkedResult(HistoryPath::forStagingDirectory(profile, stageGen, privateName))
        : checkedResult(HistoryPath::checked(profile, stageGen));
    std::shared_ptr<GenerationLease> stageLease;
    {
        const Descriptor stageFd(::openat(generationsFd, sourceName.c_str(),
            O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (stageFd.fd < 0)
            fail(CoreErrorCode::UnsafePath, "Cannot open interrupted activation staging generation");
        const auto info = privateDirectory(stageFd.fd);
        const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(stageFd.fd);
        if (publicExists && !owner.stagedCut) {
            // Generations are created inside a private dot-prefixed namespace until
            // stagedCut is durable. A directory already in the GenerationId namespace
            // without durable cut proof cannot be safely discarded.
            fail(CoreErrorCode::RecoveryRequired,
                "Activation staging directory cannot be reclaimed without a durable staged cut");
        }
        if (owner.stagedCut) {
            if (owner.dev == 0 || owner.ino == 0
                || !muzaiten::fs_identity::stageDeviceMatches(
                    owner.dev, owner.fsid, static_cast<std::uint64_t>(info.st_dev), liveFsid)
                || static_cast<std::uint64_t>(info.st_ino) != owner.ino)
                fail(CoreErrorCode::RecoveryRequired,
                    "Activation staging directory may already have been published");
            // Acquire the generation's exclusive writer lease before the final cut
            // check and hold it through atomic namespace quarantine and deletion so
            // no concurrent writer can commit after the cut is verified.
            stageLease = GenerationLease::acquire(stagePath.corePath(), false);
            stageLease->publishReaders();
            if (!isUnpublishedInFlightStage(profile, generationsFd, generationsDir, owner, privateExists))
                fail(CoreErrorCode::RecoveryRequired,
                    "Activation staging directory may already have been published");
            (void)validateRecoveryTemps();
            (void)validateOwnedGenerationDir(stageFd.fd, expectedStageGenDir);
            if (progress) progress(ActivationPhase::BeforeReclaimDelete);
        } else {
            // Private pre-cut staging directory (.muzaiten-stage-<gen>) is outside
            // the GenerationId namespace and unreachable by ordinary writers.
            if ((owner.dev != 0 || owner.ino != 0)
                && (!muzaiten::fs_identity::stageDeviceMatches(
                        owner.dev, owner.fsid, static_cast<std::uint64_t>(info.st_dev), liveFsid)
                    || static_cast<std::uint64_t>(info.st_ino) != owner.ino))
                fail(CoreErrorCode::UnsafePath,
                    "Activation staging directory does not match its ownership record");
            struct stat receiptStat{};
            if (::fstatat(stageFd.fd, activationReceiptName, &receiptStat, AT_SYMLINK_NOFOLLOW) == 0)
                fail(CoreErrorCode::RecoveryRequired,
                    "Activation staging directory may already have been published");
            if (errno != ENOENT)
                ioFailure("Cannot inspect activation receipt in staged generation");
            (void)validateRecoveryTemps();
            stageLease = GenerationLease::acquire(stagePath.corePath(), false);
            (void)validateOwnedGenerationDir(stageFd.fd, expectedStageGenDir);
        }
    }

    removeTempOwnerIfPresent(generationsFd);
    (void)quarantineUsedStageDir(generationsFd, owner, sourceName, progress);
    removeQuarantinedUsedStage(generationsFd, generationsDir, owner, /*leaseHeld=*/true);
    stageLease.reset();
    removeTempSelectedIfPresent(generationsFd);
    clearFreshStageOwner(generationsFd, false);
    return true;
}

std::optional<SelectedGenerationRecord> readOptionalSelected(const AppPaths::Profile &profile)
{
    auto selected = HistoryPath::readSelectedGeneration(profile);
    if (selected) return std::move(*selected);
    if (selected.error().code == CoreErrorCode::Unopened) return std::nullopt;
    throw Failure{std::move(selected.error())};
}

// A profile with a fresh-restore receipt, a prepared activation generation, or any
// published activation receipt must carry selected.cbor. Only a provably unpublished
// stage (or its quarantined reclaim directory) pinned by .muzaiten-restore.owner is
// allowed before publication completes.
void checkNoReceiptsWithoutSelected(const AppPaths::Profile &profile, const fs::path &generationsDir,
    int destFd, int generationsFd, std::string_view protectedPrior)
{
    if (destFd >= 0) {
        struct stat restoreStat{};
        if (::fstatat(destFd, receiptName, &restoreStat, AT_SYMLINK_NOFOLLOW) == 0) {
            fail(CoreErrorCode::RecoveryRequired,
                "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
        }
        if (errno != ENOENT) {
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot inspect restore receipt while selected store generation pointer is missing");
        }
    }

    std::optional<UsedStageOwner> inFlightStage;
    if (const auto rawOwner = readPrivateFileAt(generationsFd, stageOwnerName, 4096, CoreErrorCode::UnsafePath,
            "Invalid activation staging ownership file")) {
        inFlightStage = decodeUsedStageOwner(*rawOwner);
    }

    std::string exemptDirName;
    std::uint64_t exemptDev = 0;
    std::uint64_t exemptIno = 0;
    if (inFlightStage) {
        if (inFlightStage->stage == protectedPrior) {
            fail(CoreErrorCode::RecoveryRequired,
                "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
        }
        const auto privateName = usedStageName(inFlightStage->stage);
        const auto reclaimName = reclaimStageName(inFlightStage->stage);
        struct stat privateInfo{};
        const bool privateExists = ::fstatat(generationsFd, privateName.c_str(), &privateInfo, AT_SYMLINK_NOFOLLOW) == 0;
        if (!privateExists && errno != ENOENT)
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot inspect private activation staging directory while selected store generation pointer is missing");
        struct stat stageInfo{};
        const bool stageExists = ::fstatat(generationsFd, inFlightStage->stage.c_str(), &stageInfo, AT_SYMLINK_NOFOLLOW) == 0;
        if (!stageExists && errno != ENOENT)
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot inspect activation staging directory while selected store generation pointer is missing");
        struct stat reclaimInfo{};
        const bool reclaimExists = ::fstatat(generationsFd, reclaimName.c_str(), &reclaimInfo, AT_SYMLINK_NOFOLLOW) == 0;
        if (!reclaimExists && errno != ENOENT)
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot inspect quarantined staging directory while selected store generation pointer is missing");

        const int presentCount = int(privateExists) + int(stageExists) + int(reclaimExists);
        if (presentCount > 1) {
            fail(CoreErrorCode::RecoveryRequired,
                "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
        }
        if (inFlightStage->reclaiming) {
            if (privateExists || stageExists)
                fail(CoreErrorCode::RecoveryRequired,
                    "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
            if (reclaimExists) {
                const Descriptor reclaimFd(::openat(generationsFd, reclaimName.c_str(),
                    O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
                if (reclaimFd.fd < 0)
                    fail(CoreErrorCode::RecoveryRequired,
                        "Cannot inspect quarantined staging directory while selected store generation pointer is missing");
                const auto info = privateDirectory(reclaimFd.fd);
                const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(reclaimFd.fd);
                if (inFlightStage->dev == 0 || inFlightStage->ino == 0
                    || !muzaiten::fs_identity::stageDeviceMatches(
                        inFlightStage->dev, inFlightStage->fsid,
                        static_cast<std::uint64_t>(info.st_dev), liveFsid)
                    || static_cast<std::uint64_t>(info.st_ino) != inFlightStage->ino)
                    fail(CoreErrorCode::RecoveryRequired,
                        "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
                exemptDirName = reclaimName;
                exemptDev = static_cast<std::uint64_t>(info.st_dev);
                exemptIno = inFlightStage->ino;
            }
        } else if (reclaimExists) {
            const Descriptor reclaimFd(::openat(generationsFd, reclaimName.c_str(),
                O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (reclaimFd.fd < 0)
                fail(CoreErrorCode::RecoveryRequired,
                    "Cannot inspect quarantined staging directory while selected store generation pointer is missing");
            const auto info = privateDirectory(reclaimFd.fd);
            const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(reclaimFd.fd);
            if ((inFlightStage->dev != 0 || inFlightStage->ino != 0)
                && (!muzaiten::fs_identity::stageDeviceMatches(
                        inFlightStage->dev, inFlightStage->fsid,
                        static_cast<std::uint64_t>(info.st_dev), liveFsid)
                    || static_cast<std::uint64_t>(info.st_ino) != inFlightStage->ino))
                fail(CoreErrorCode::RecoveryRequired,
                    "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
            if (inFlightStage->stagedCut) {
                if (!hasMatchingStagedPointer(generationsFd, *inFlightStage))
                    fail(CoreErrorCode::RecoveryRequired,
                        "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
                exemptDirName = reclaimName;
                exemptDev = static_cast<std::uint64_t>(info.st_dev);
                exemptIno = static_cast<std::uint64_t>(info.st_ino);
            }
        } else if (privateExists) {
            const Descriptor privateFd(::openat(generationsFd, privateName.c_str(),
                O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (privateFd.fd < 0)
                fail(CoreErrorCode::RecoveryRequired,
                    "Cannot inspect private activation staging directory while selected store generation pointer is missing");
            const auto info = privateDirectory(privateFd.fd);
            const auto liveFsid = muzaiten::fs_identity::filesystemIdForFd(privateFd.fd);
            if ((inFlightStage->dev != 0 || inFlightStage->ino != 0)
                && (!muzaiten::fs_identity::stageDeviceMatches(
                        inFlightStage->dev, inFlightStage->fsid,
                        static_cast<std::uint64_t>(info.st_dev), liveFsid)
                    || static_cast<std::uint64_t>(info.st_ino) != inFlightStage->ino))
                fail(CoreErrorCode::RecoveryRequired,
                    "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
            if (inFlightStage->stagedCut) {
                if (!isUnpublishedInFlightStage(profile, generationsFd, generationsDir, *inFlightStage, /*inPrivateStage=*/true))
                    fail(CoreErrorCode::RecoveryRequired,
                        "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
                exemptDirName = privateName;
                exemptDev = static_cast<std::uint64_t>(info.st_dev);
                exemptIno = inFlightStage->ino;
            }
        } else if (stageExists) {
            if (!inFlightStage->stagedCut
                || !isUnpublishedInFlightStage(profile, generationsFd, generationsDir, *inFlightStage, /*inPrivateStage=*/false))
                fail(CoreErrorCode::RecoveryRequired,
                    "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
            exemptDirName = inFlightStage->stage;
            exemptDev = static_cast<std::uint64_t>(stageInfo.st_dev);
            exemptIno = inFlightStage->ino;
        } else if (inFlightStage->stagedCut) {
            fail(CoreErrorCode::RecoveryRequired,
                "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
        }
    }

    const int scanFd = ::openat(generationsFd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (scanFd < 0)
        ioFailure("Cannot open generations directory for receipt inspection");
    const auto closeDir = [](DIR *dir) { ::closedir(dir); };
    const std::unique_ptr<DIR, decltype(closeDir)> stream(::fdopendir(scanFd), closeDir);
    if (!stream) {
        ::close(scanFd);
        ioFailure("Cannot enumerate generations directory");
    }

    errno = 0;
    while (const auto *entry = ::readdir(stream.get())) {
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") {
            errno = 0;
            continue;
        }
        struct stat entryInfo{};
        if (::fstatat(generationsFd, entry->d_name, &entryInfo, AT_SYMLINK_NOFOLLOW) != 0)
            ioFailure("Cannot inspect generations directory entry");
        if (!S_ISDIR(entryInfo.st_mode)) {
            errno = 0;
            continue;
        }
        const Descriptor childFd(::openat(generationsFd, entry->d_name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (childFd.fd < 0) {
            if (errno == ENOENT) {
                errno = 0;
                continue;
            }
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot inspect generation directory while selected store generation pointer is missing");
        }
        struct stat receiptInfo{};
        if (::fstatat(childFd.fd, activationReceiptName, &receiptInfo, AT_SYMLINK_NOFOLLOW) == 0
            || (errno == ENOENT && ::fstatat(childFd.fd, newInstallationName, &receiptInfo, AT_SYMLINK_NOFOLLOW) == 0)) {
            if (!exemptDirName.empty()
                && name == exemptDirName
                && static_cast<std::uint64_t>(entryInfo.st_dev) == exemptDev
                && static_cast<std::uint64_t>(entryInfo.st_ino) == exemptIno) {
                errno = 0;
                continue;
            }
            fail(CoreErrorCode::RecoveryRequired,
                "Selected store generation pointer is missing for a profile with existing restore or activation receipts");
        }
        if (errno != ENOENT) {
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot inspect activation receipt while selected store generation pointer is missing");
        }
        errno = 0;
    }
    if (errno != 0)
        ioFailure("Cannot enumerate generations directory");
}

void checkOperationNotReusedInChain(const AppPaths::Profile &profile, const fs::path &generationsDir,
    std::string_view startGeneration, std::string_view operation,
    const std::optional<LegacyAdoptionRoot> &legacyRoot, bool hasSelected)
{
    std::set<std::string> visited;
    std::set<std::string> seenOperations;
    std::string cursor(startGeneration);
    int existingHops = 0;
    bool requirePriorOperation = false;
    std::string expectedPriorOperation;
    for (;;) {
        if (cursor.empty())
            fail(CoreErrorCode::RecoveryRequired, "Activation receipt lineage does not terminate at a root generation");
        if (!visited.insert(cursor).second)
            fail(CoreErrorCode::RecoveryRequired, "Activation receipt lineage contains a cycle");
        const auto receipt = readActivationReceipt(generationsDir / cursor);
        if (!receipt)
            break;
        if (++existingHops >= kMaxActivationLineageDepth)
            fail(CoreErrorCode::ResourceRefused, "Activation lineage has reached its maximum depth");
        if (legacyRoot) {
            if (receipt->legacyAdoption != legacyRoot->anchor)
                fail(CoreErrorCode::RecoveryRequired,
                    "Legacy successor lineage does not match the local adoption");
        } else if (!receipt->legacyAdoption.empty()) {
            fail(CoreErrorCode::RecoveryRequired,
                "Non-legacy activation lineage references a legacy adoption");
        }
        if (existingHops > 1 && requirePriorOperation
            && (expectedPriorOperation.empty() || expectedPriorOperation != receipt->outcome.operation))
            fail(CoreErrorCode::RecoveryRequired,
                "Activation receipt lineage does not match its prior operation");
        if (!seenOperations.insert(receipt->outcome.operation).second)
            fail(CoreErrorCode::RecoveryRequired,
                "Activation receipt lineage reuses an earlier operation ID");
        if (!operation.empty() && receipt->outcome.operation == operation)
            fail(CoreErrorCode::WrongOwner, "Activation operation ID was already used by an earlier generation");
        requirePriorOperation = receipt->version >= 2;
        expectedPriorOperation = receipt->priorOperation;
        cursor = receipt->outcome.priorGeneration;
    }
    const bool walkedReceipt = existingHops > 0;
    const std::string &rootGen = cursor;

    if (legacyRoot) {
        if (rootGen != legacyRoot->anchor)
            fail(CoreErrorCode::RecoveryRequired,
                "Legacy successor lineage does not terminate at the adopted generation");
        if (seenOperations.contains(legacyRoot->operation))
            fail(CoreErrorCode::RecoveryRequired,
                "Legacy successor lineage reuses the adoption operation ID");
        if (walkedReceipt && requirePriorOperation
            && (expectedPriorOperation.empty() || expectedPriorOperation != legacyRoot->operation))
            fail(CoreErrorCode::RecoveryRequired,
                "Legacy adoption operation does not match the lineage");
        if (!operation.empty() && legacyRoot->operation == operation)
            fail(CoreErrorCode::WrongOwner, "Activation operation ID was already used by the legacy adoption");
        return;
    }

    const auto freshRestore = HistoryPath::readRootReceipt(profile, checkedResult(GenerationId::parse(rootGen)));
    if (freshRestore) {
        if (freshRestore->installedGeneration.text() != rootGen)
            fail(CoreErrorCode::RecoveryRequired,
                "Restore receipt installed generation does not match the lineage root");
        if (seenOperations.contains(freshRestore->operation))
            fail(CoreErrorCode::RecoveryRequired,
                "Activation receipt lineage reuses the initial restore operation ID");
        if (walkedReceipt && requirePriorOperation
            && (expectedPriorOperation.empty() || expectedPriorOperation != freshRestore->operation))
            fail(CoreErrorCode::RecoveryRequired,
                "Restore receipt operation does not match the lineage");
        const auto [rootCore, rootHistory] = reopen(
            checkedResult(HistoryPath::checked(profile, freshRestore->installedGeneration)), false);
        if (rootCore.writerOrigin != freshRestore->coreOrigin
            || rootHistory.writerOrigin != freshRestore->historyOrigin
            || rootCore.listener != freshRestore->localListener
            || rootHistory.listener != freshRestore->localListener)
            fail(CoreErrorCode::RecoveryRequired,
                "Restore receipt does not match the lineage root installation");
        if (!operation.empty() && freshRestore->operation == operation)
            fail(CoreErrorCode::WrongOwner, "Activation operation ID was already used by the initial restore");
    } else if (freshRestore.error().code != CoreErrorCode::Unopened) {
        fail(CoreErrorCode::RecoveryRequired, freshRestore.error().detail);
    } else if (walkedReceipt && !expectedPriorOperation.empty()) {
        fail(CoreErrorCode::RecoveryRequired,
            "Restore receipt is missing for a lineage whose root was selected");
    } else if (!walkedReceipt && hasSelected) {
        fail(CoreErrorCode::RecoveryRequired,
            "Restore receipt is missing for a selected root generation");
    }
}

void verifyReconciliationEffect(const CoreStore &core, std::string_view localListener,
    ListenerReconciliation mode, const std::optional<std::string> &reconciledListener,
    const std::optional<std::string> &sourceListener, bool alreadyLinked, const PortableStop &stop)
{
    GraphBudget budget(stop);
    const auto group = readCanonical(PairProtocol::sql(core), AliasRelation::SameListener, localListener, GraphTrust{}, budget);
    if (mode == ListenerReconciliation::Link) {
        if (!reconciledListener || !std::ranges::binary_search(group.members, *reconciledListener))
            fail(CoreErrorCode::RecoveryRequired, "Reconciled listener is not active in the restored generation");
    } else if (reconciledListener) {
        fail(CoreErrorCode::RecoveryRequired, "Unexpected reconciled listener for non-linking reconciliation");
    } else if (mode == ListenerReconciliation::KeepSeparate && sourceListener && !alreadyLinked) {
        if (std::ranges::binary_search(group.members, *sourceListener))
            fail(CoreErrorCode::RecoveryRequired, "Separate listener was unexpectedly linked");
    }
}

CheckpointRestorePreview preview(const PreviewCheckpointRestore &command, CheckpointLimits limits,
    const PortableStop &stop)
{
    const auto profile = resolveUsedDestination(command.destination, command.targetProfile);
    const bool ordinary = profile.root.empty();
    const auto selected = readOptionalSelected(profile);
    const auto dataDir = StorePaths::absolute(profile.data);
    const auto generationsDir = dataDir / "generations";

    std::string priorText = command.priorGeneration;
    if (priorText.empty()) {
        if (!selected) {
            const Descriptor destFd(ordinary ? -1 :
                ::open(StorePaths::absolute(profile.root).c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            const Descriptor dataFd(ordinary ?
                ::open(dataDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1);
            const bool baseReady = ordinary ? (dataFd.fd >= 0) : (destFd.fd >= 0);
            const Descriptor generationsFd(!baseReady ? -1 :
                ::open(generationsDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (baseReady && generationsFd.fd >= 0) {
                if (ordinary) (void)ownedDirectory(dataFd.fd);
                else (void)privateDirectory(destFd.fd);
                privateDirectory(generationsFd.fd);
                struct stat adoptionInfo{};
                if (::fstatat(generationsFd.fd, legacyAdoptionName, &adoptionInfo, AT_SYMLINK_NOFOLLOW) != 0
                    && errno == ENOENT) {
                    checkNoReceiptsWithoutSelected(profile, generationsDir, destFd.fd, generationsFd.fd, {});
                }
            }
            fail(CoreErrorCode::Unopened, "No selected generation is recorded; pass --prior-generation explicitly");
        }
        priorText = selected->generation.text();
    } else if (selected && selected->generation.text() != priorText) {
        fail(CoreErrorCode::StaleRevision, "Requested prior generation does not match the selected generation");
    }
    const auto priorGen = checkedResult(GenerationId::parse(priorText));
    const auto adoption = legacyAnchor(profile, priorText);
    if (!adoption.empty() && !selected)
        fail(CoreErrorCode::StaleRevision, "Select the adopted generation before reviewing its successor");
    if (adoption.empty()) {
        if (selected) {
            if (auto valid = HistoryPath::validateNonLegacySelection(profile, *selected); !valid)
                throw Failure{std::move(valid.error())};
        } else {
            const Descriptor destFd(ordinary ? -1 :
                ::open(StorePaths::absolute(profile.root).c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            const Descriptor dataFd(ordinary ?
                ::open(dataDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1);
            if (ordinary) {
                if (dataFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination profile does not exist");
                ownedDirectory(dataFd.fd);
            } else {
                if (destFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination profile does not exist");
                privateDirectory(destFd.fd);
            }
            const Descriptor generationsFd(::open(generationsDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (generationsFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination has no generations directory");
            privateDirectory(generationsFd.fd);
            checkNoReceiptsWithoutSelected(profile, generationsDir, destFd.fd, generationsFd.fd, priorText);
        }
    }
    std::optional<LegacyAdoptionRoot> legacyRoot;
    if (!adoption.empty()) {
        const Descriptor generationsFd(::open(generationsDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (generationsFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination has no generations directory");
        privateDirectory(generationsFd.fd);
        const auto managed = readPrivateFileAt(generationsFd.fd, legacyAdoptionName, 1024 * 1024,
            CoreErrorCode::WrongOwner, "Invalid legacy adoption receipt");
        if (!managed) fail(CoreErrorCode::WrongOwner, "Invalid legacy adoption receipt");
        legacyRoot = decodeLegacyAdoptionRoot(*managed);
    }
    checkOperationNotReusedInChain(profile, generationsDir, priorText, {}, legacyRoot, selected.has_value());

    const auto priorPath = checkedResult(HistoryPath::checked(profile, priorGen));
    if (!priorPath.storesExist())
        fail(CoreErrorCode::Unopened, "Prior generation stores do not exist");

    const auto priorCore = checkedResult(CoreStore::open(priorPath.corePath()));
    const auto priorHistory = checkedResult(HistoryStore::open(priorPath));
    if (!PairProtocol::cut(priorCore, priorHistory).complete())
        fail(CoreErrorCode::RecoveryRequired, "Prior generation stores do not form a settled pair");
    const auto priorMeta = checkedResult(priorCore.installation());

    checkCheckpointSourceNotOverlapping(command.source, profile);
    const auto selection = checkedResult(inspectCheckpoint(command.source, command.lineage, command.point, limits, stop));
    if ((selection.kind == CheckpointPointKind::Prefix || !selection.unrecoveredSuffix.empty()) && !command.acceptPrefix)
        fail(CoreErrorCode::Rejected, "Restore choice omits a checkpoint suffix. Acknowledge the prefix explicitly");

    const auto stage = stageCheckpoint(command.source, selection.manifest, limits, stop);
    checkCancelled(stop);

    auto result = evaluateRestorePreview(PairProtocol::sql(priorCore), PairProtocol::sql(priorHistory),
        priorMeta, stage, selection, command.listener, stop);
    result.legacyAdoption = adoption;
    return result;
}

// Publishing the pointer is the switch. Until then the next caller removes the stage.
void publishUsedStage(int generationsFd, const fs::path &stageDir, const GenerationId &generation,
    OwnedUsedStage &staging, const PortableStop &stop, const ActivationProgress &progress)
{
    syncTree(stageDir, stop);
    checkCancelled(stop);
    if (::renameat2(generationsFd, stageDir.filename().c_str(), generationsFd, generation.text().c_str(), RENAME_NOREPLACE) != 0)
        ioFailure("Cannot publish activated store generation directory");
    staging.markPromoted();
    sync(generationsFd);
    if (progress) progress(ActivationPhase::AfterStagePromote);
    checkCancelled(stop);
    if (::renameat(generationsFd, selectedTempName, generationsFd, selectedName) != 0)
        ioFailure("Cannot publish selected store generation pointer");
    staging.markPublished();
    sync(generationsFd);
    clearFreshStageOwner(generationsFd, true);
}

CheckpointActivationOutcome activate(const ActivateCheckpointRestore &command, CheckpointLimits limits,
    const PortableStop &stop, const ActivationProgress &progress)
{
    const auto profile = resolveUsedDestination(command.destination, command.targetProfile);
    const bool ordinary = profile.root.empty();
    checkOperationId(command.operation);
    const auto priorGen = checkedResult(GenerationId::parse(command.priorGeneration));
    if (command.reconciliation == ListenerReconciliation::KeepSeparate && !command.listener.empty())
        fail(CoreErrorCode::Rejected, "Explicit listener cannot be combined with --keep-separate");

    const auto dataDir = StorePaths::absolute(profile.data);
    const Descriptor destFd(ordinary ? -1 :
        ::open(StorePaths::absolute(profile.root).c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    const Descriptor dataFd(ordinary ?
        ::open(dataDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1);
    if (ordinary) {
        if (dataFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination profile does not exist");
        ownedDirectory(dataFd.fd);
    } else {
        if (destFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination profile does not exist");
        privateDirectory(destFd.fd);
    }

    const auto generationsDir = dataDir / "generations";
    const Descriptor generationsFd(::open(generationsDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (generationsFd.fd < 0) fail(CoreErrorCode::Unopened, "Restore destination has no generations directory");
    privateDirectory(generationsFd.fd);

    // Exclude an active runtime instance before acquiring the generations lock,
    // without creating directories before validation succeeds.
    const auto stateDir = StorePaths::absolute(profile.state);
    const auto lockPath = stateDir / "muzaiten.lock";
    std::unique_ptr<native::LockFile> runtimeLock;
    Descriptor stateLease(-1);
    const auto acquireStateLocks = [&] {
        const bool needStateLease = ordinary || !command.legacyAdoption.empty();
        if (runtimeLock && (!needStateLease || stateLease.fd >= 0)) return;
        const Descriptor stateFd(::open(stateDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (stateFd.fd < 0) fail(CoreErrorCode::UnsafePath, "Destination state directory is unsafe");
        if (ordinary) (void)ownedDirectory(stateFd.fd);
        else (void)privateDirectory(stateFd.fd);
        if (!runtimeLock) {
            struct stat lockStat{};
            if (::lstat(lockPath.c_str(), &lockStat) == 0 && !S_ISREG(lockStat.st_mode))
                fail(CoreErrorCode::UnsafePath, "Destination runtime lock is not a regular file");
            auto lock = std::make_unique<native::LockFile>(lockPath);
            lock->setKernelOwnership();
            if (!lock->tryLock())
                fail(CoreErrorCode::Busy, "An active muzaiten instance holds the destination profile");
            runtimeLock = std::move(lock);
        }
        if (needStateLease && stateLease.fd < 0) {
            const int dupFd = ::dup(stateFd.fd);
            if (dupFd < 0) ioFailure("Cannot hold destination state directory lease");
            Descriptor lease(dupFd);
            if (::flock(lease.fd, LOCK_EX | LOCK_NB) != 0)
                fail(CoreErrorCode::Busy, command.legacyAdoption.empty()
                    ? "The destination installation is in use"
                    : "The adopted profile is in use");
            stateLease.fd = lease.fd;
            lease.fd = -1;
        }
    };
    if (!command.legacyAdoption.empty()) {
        acquireStateLocks();
    } else {
        struct stat stateInfo{};
        if (::lstat(stateDir.c_str(), &stateInfo) == 0) {
            acquireStateLocks();
        } else if (errno != ENOENT) {
            fail(CoreErrorCode::UnsafePath, "Cannot inspect destination state directory");
        }
    }
    if (::flock(generationsFd.fd, LOCK_EX | LOCK_NB) != 0)
        fail(CoreErrorCode::Busy, "Destination generations directory is busy");

    const auto managed = readPrivateFileAt(generationsFd.fd, legacyAdoptionName, 1024 * 1024,
        CoreErrorCode::WrongOwner, "Invalid legacy adoption receipt");
    if (managed && command.legacyAdoption.empty())
        fail(CoreErrorCode::WrongOwner, "This profile is managed by legacy-bridge. Review the checkpoint successor explicitly.");

    const auto selected = readOptionalSelected(profile);
    if (managed && (!selected || legacyAnchor(profile, command.priorGeneration) != command.legacyAdoption ||
            legacyAnchor(profile, selected->generation.text()) != command.legacyAdoption))
        fail(CoreErrorCode::StaleRevision, "The reviewed adoption does not match the current installation");
    if (!managed && !command.legacyAdoption.empty())
        fail(CoreErrorCode::WrongOwner, "This installation has no reviewed legacy adoption");
    if (!managed) {
        if (selected) {
            if (auto valid = HistoryPath::validateNonLegacySelection(profile, *selected); !valid)
                throw Failure{std::move(valid.error())};
        } else {
            checkNoReceiptsWithoutSelected(profile, generationsDir, destFd.fd, generationsFd.fd, command.priorGeneration);
        }
    }

    if (selected && selected->operation == command.operation) {
        const auto saved = readActivationReceipt(generationsDir / selected->generation.text());
        if (!saved)
            fail(CoreErrorCode::WrongOwner, "Selected generation belongs to another restore without an activation receipt");
        ActivationReceipt expected = *saved;
        expected.outcome.operation = command.operation;
        expected.outcome.priorGeneration = command.priorGeneration;
        expected.outcome.reconciliation = command.reconciliation;
        if (command.reconciliation != ListenerReconciliation::Link) {
            expected.outcome.reconciledListener.reset();
        } else if (!command.listener.empty()) {
            expected.outcome.reconciledListener = command.listener;
        }
        expected.outcome.source = command.lineage;
        expected.outcome.point = command.point;
        expected.acceptPrefix = command.acceptPrefix;
        expected.explicitListener = command.listener;
        expected.legacyAdoption = command.legacyAdoption;
        if (encodeRecord(activationReceiptValue(*saved)) != encodeRecord(activationReceiptValue(expected))
            || saved->outcome.installed.installation != selected->generation.text()
            || selected->priorGeneration != saved->outcome.priorGeneration
            || selected->priorGeneration == selected->generation.text())
            fail(CoreErrorCode::WrongOwner, "Activation operation ID belongs to another selection or reconciliation choice");
        if (command.reconciliation == ListenerReconciliation::Link && command.listener.empty()) {
            checkCheckpointSourceNotOverlapping(command.source, profile);
            const auto selection = checkedResult(
                inspectCheckpoint(command.source, command.lineage, command.point, limits, stop));
            if (selection.manifest.localListener.empty())
                fail(CoreErrorCode::RecoveryRequired,
                    "Checkpoint listener is unavailable to verify implicit listener reconciliation");
            expected.outcome.reconciledListener = selection.manifest.localListener;
            if (encodeRecord(activationReceiptValue(*saved)) != encodeRecord(activationReceiptValue(expected)))
                fail(CoreErrorCode::WrongOwner,
                    "Activation receipt reconciled listener does not match the pinned checkpoint");
        }
        const auto [core, history] = reopen(checkedResult(HistoryPath::checked(profile, selected->generation)), false);
        if (core.writerOrigin != saved->outcome.installed.coreOrigin
            || history.writerOrigin != saved->outcome.installed.historyOrigin
            || core.listener != saved->outcome.localListener
            || history.listener != saved->outcome.localListener)
            fail(CoreErrorCode::RecoveryRequired, "Selected generation does not match its activation receipt");
        const auto coreSnap = checkedResult(CoreStore::open(
            checkedResult(HistoryPath::checked(profile, selected->generation)).corePath()));
        verifyReconciliationEffect(coreSnap, saved->outcome.localListener, saved->outcome.reconciliation,
            saved->outcome.reconciledListener, std::nullopt, false, stop);
        (void)reclaimUsedStage(profile, generationsDir, generationsFd.fd, selected, command.priorGeneration, progress);
        sync(generationsFd.fd);
        auto outcome = saved->outcome;
        outcome.replayed = true;
        return outcome;
    }

    if (selected && selected->generation.text() != command.priorGeneration)
        fail(CoreErrorCode::StaleRevision, "Selected generation has changed since preview; confirmation is stale");

    std::optional<LegacyAdoptionRoot> legacyRoot;
    if (managed) legacyRoot = decodeLegacyAdoptionRoot(*managed);
    checkOperationNotReusedInChain(profile, generationsDir, command.priorGeneration, command.operation,
        legacyRoot, selected.has_value());

    const auto priorPath = checkedResult(HistoryPath::checked(profile, priorGen));
    if (!priorPath.storesExist())
        fail(CoreErrorCode::Unopened, "Prior generation stores do not exist");

    checkCheckpointSourceNotOverlapping(command.source, profile);

    const bool reclaimed = reclaimUsedStage(
        profile, generationsDir, generationsFd.fd, selected, command.priorGeneration, progress);
    if (reclaimed) sync(generationsFd.fd);

    auto priorLease = GenerationLease::acquire(priorPath.corePath(), false);
    priorLease->publishReaders();

    const auto priorCore = checkedResult(CoreStore::open(priorPath.corePath()));
    const auto priorHistory = checkedResult(HistoryStore::open(priorPath));
    if (!PairProtocol::cut(priorCore, priorHistory).complete())
        fail(CoreErrorCode::RecoveryRequired, "Prior generation stores do not form a settled pair");
    const auto priorMeta = checkedResult(priorCore.installation());
    const auto priorHistoryMeta = checkedResult(priorHistory.installation());

    const auto selection = checkedResult(inspectCheckpoint(command.source, command.lineage, command.point, limits, stop));
    if ((selection.kind == CheckpointPointKind::Prefix || !selection.unrecoveredSuffix.empty()) && !command.acceptPrefix)
        fail(CoreErrorCode::Rejected, "Restore choice omits a checkpoint suffix. Acknowledge the prefix explicitly");

    const auto stage = stageCheckpoint(command.source, selection.manifest, limits, stop);
    checkCancelled(stop);

    const auto evaluated = evaluateRestorePreview(PairProtocol::sql(priorCore), PairProtocol::sql(priorHistory),
        priorMeta, stage, selection, command.listener, stop);

    std::optional<std::string> reconciledListener;
    if (evaluated.alreadyLinked) {
        if (command.reconciliation == ListenerReconciliation::KeepSeparate)
            fail(CoreErrorCode::Rejected, "Source and local listeners are already linked or identical");
        if (command.reconciliation == ListenerReconciliation::Link)
            reconciledListener = evaluated.selectedSourceListener;
    } else {
        if (command.reconciliation == ListenerReconciliation::None) {
            if (!evaluated.sourceListenerKnown)
                fail(CoreErrorCode::Rejected,
                    "Checkpoint listener is unknown. Confirm --keep-separate, or --link-listeners with --listener");
            fail(CoreErrorCode::Rejected,
                "Source and local listeners differ. Confirm --link-listeners or --keep-separate");
        }
        if (command.reconciliation == ListenerReconciliation::Link) {
            if (!evaluated.selectedSourceListener)
                fail(CoreErrorCode::Rejected,
                    "Checkpoint listener is unknown. Specify --listener with --link-listeners");
            reconciledListener = *evaluated.selectedSourceListener;
        }
    }

    checkCancelled(stop);
    if (ordinary) {
        const auto ensureOrdinaryCategory = [&](const std::string &path, auto createDir) {
            const auto native = StorePaths::absolute(path);
            struct stat info{};
            if (::lstat(native.c_str(), &info) != 0) {
                if (errno != ENOENT) fail(CoreErrorCode::UnsafePath, "Cannot inspect destination profile directory");
                (void)createDir();
            }
        };
        ensureOrdinaryCategory(profile.state, [&] { return AppPaths::stateDir(profile, true); });
        ensureOrdinaryCategory(profile.cache, [&] { return AppPaths::cacheDir(profile, true); });
        ensureOrdinaryCategory(profile.config, [&] { return AppPaths::configDir(profile, true); });
        try {
            (void)StorePaths::ordinaryDataRoot(profile);
        } catch (const StorePaths::Refusal &error) {
            fail(CoreErrorCode::UnsafePath, error.what());
        }
    } else {
        const auto rootDir = StorePaths::absolute(profile.root);
        for (const auto *sub : {"state", "cache", "config"}) {
            const auto sibling = rootDir / sub;
            struct stat siblingInfo{};
            if (::lstat(sibling.c_str(), &siblingInfo) != 0) {
                if (errno != ENOENT) fail(CoreErrorCode::UnsafePath, "Cannot inspect destination profile directory");
                createPrivateDirectories(sibling);
            }
        }
    }
    acquireStateLocks();
    const auto newGen = GenerationId::mint();
    if (newGen.text() == command.priorGeneration)
        fail(CoreErrorCode::Storage, "Minted generation collided with the prior generation");
    OwnedUsedStage staging(generationsFd.fd, generationsDir, newGen, command.priorGeneration, command.operation, progress);
    const auto stageDirName = usedStageName(newGen.text());
    const auto stagePath = checkedResult(HistoryPath::forStagingDirectory(profile, newGen, stageDirName));
    const auto stageDir = generationsDir / stageDirName;
    const UsedPrior prior{
        &PairProtocol::sql(priorCore),
        &PairProtocol::sql(priorHistory),
        priorMeta.writerOrigin,
        priorHistoryMeta.writerOrigin,
        command.reconciliation,
        reconciledListener ? std::string_view(*reconciledListener) : std::string_view{}
    };
    // Initialize and verify the new pair inside a private dot-prefixed staging
    // directory (.muzaiten-stage-<newGen>) under a single unbroken exclusive
    // GenerationLease until stagedCut, temporary selector, and receipts are durable.
    PairProtocol::restoreUsed(stagePath, stage, {priorMeta.listener, command.lineage.coreOrigin, &prior}, stop,
        [&] { staging.recordCreatedInode(); }, staging.leaseSlot());
    if (progress) progress(ActivationPhase::BeforeVerifyNewStage);

    const auto [newCore, newHistory] = reopen(stagePath, true);
    if (newCore.localGeneration != newGen.text() || newHistory.localGeneration != newGen.text()
        || newCore.listener != priorMeta.listener || newHistory.listener != priorMeta.listener
        || newCore.writerOrigin == newHistory.writerOrigin
        || newCore.writerOrigin == command.lineage.coreOrigin || newCore.writerOrigin == command.lineage.historyOrigin
        || newHistory.writerOrigin == command.lineage.coreOrigin || newHistory.writerOrigin == command.lineage.historyOrigin
        || newCore.writerOrigin == priorMeta.writerOrigin || newCore.writerOrigin == priorHistoryMeta.writerOrigin
        || newHistory.writerOrigin == priorMeta.writerOrigin || newHistory.writerOrigin == priorHistoryMeta.writerOrigin)
        fail(CoreErrorCode::RecoveryRequired, "Activated pair has unexpected installation identities");

    StagedStoreCut stagedCut{};
    {
        const auto verifyCore = checkedResult(CoreStore::open(stagePath.corePath()));
        const auto verifyHistory = checkedResult(HistoryStore::open(stagePath));
        verifyReconciliationEffect(verifyCore, priorMeta.listener, command.reconciliation,
            reconciledListener, evaluated.sourceListener, evaluated.alreadyLinked, stop);
        stagedCut = readStagedStoreCut(verifyCore, verifyHistory);
    }

    CheckpointActivationOutcome outcome{
        command.operation,
        command.priorGeneration,
        priorMeta.listener,
        reconciledListener,
        command.reconciliation,
        command.lineage,
        {newGen.text(), newCore.writerOrigin, newHistory.writerOrigin},
        command.point,
        false
    };
    const std::string priorOperation = selected ? selected->operation : std::string{};
    const ActivationReceipt receiptRecord{
        2, outcome, command.acceptPrefix, command.listener, priorOperation, command.legacyAdoption};
    // Write and sync .selected.cbor.tmp before recording stagedCut in the ownership
    // record so any crash once stagedCut is durable always leaves a complete
    // temporary selector until renameat publishes selected.cbor.
    writeSelectedGenerationAt(generationsFd.fd, newGen.text(), command.operation, command.priorGeneration, true);
    sync(generationsFd.fd);
    if (progress) progress(ActivationPhase::BeforeStagedCutRecord);
    staging.recordStagedCut(stagedCut);
    writeActivationReceipt(stageDir, receiptRecord, progress);
    if (managed) {
        const Descriptor directory(::open(stageDir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        const native::Json successor{
            {"schema", "muzaiten-legacy-successor/1"},
            {"anchor", command.legacyAdoption},
            {"home", profile.installationPath()},
            {"generation", newGen.text()},
            {"generation_identity", directoryIdentity(directory.fd, privateDirectory(directory.fd))},
        };
        const std::string raw = native::dumpJson(successor);
        writePrivateFileAt(directory.fd, legacySuccessorName,
            {reinterpret_cast<const std::uint8_t *>(raw.data()), raw.size()},
            "Cannot record the local checkpoint successor");
    }
    publishUsedStage(generationsFd.fd, stageDir, newGen, staging, stop, progress);
    return outcome;
}

GenerationId createInstallation(const AppPaths::Profile &profile, const ActivationProgress &progress)
{
    const auto dataDir = StorePaths::absolute(profile.data);
    const auto generationsDir = dataDir / "generations";
    createPrivateDirectories(generationsDir);
    {
        const Descriptor dataFd(::open(dataDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (dataFd.fd < 0) ioFailure("Cannot open the data directory");
        ownedDirectory(dataFd.fd);
        sync(dataFd.fd);
    }
    const Descriptor generationsFd(::open(generationsDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (generationsFd.fd < 0) ioFailure("Cannot open the generations directory");
    privateDirectory(generationsFd.fd);
    if (::flock(generationsFd.fd, LOCK_EX | LOCK_NB) != 0)
        fail(CoreErrorCode::Busy, "The generations directory is busy");
    if (auto selected = readOptionalSelected(profile)) return std::move(selected->generation);

    if (const auto raw = readPrivateFileAt(generationsFd.fd, stageOwnerName, 4096, CoreErrorCode::UnsafePath,
            "Invalid activation staging ownership file"); raw && !decodeUsedStageOwner(*raw).priorGeneration.empty())
        fail(CoreErrorCode::RecoveryRequired, "An unfinished restore left " + (generationsDir / stageOwnerName).native());
    (void)reclaimUsedStage(profile, generationsDir, generationsFd.fd, std::nullopt, {}, progress);
    if (const auto left = fs::directory_iterator(generationsDir); left != fs::directory_iterator())
        fail(CoreErrorCode::WrongOwner, "This profile already holds " + left->path().native());

    const auto generation = GenerationId::mint();
    const auto operation = "new-" + native::randomUuidV4();
    OwnedUsedStage staging(generationsFd.fd, generationsDir, generation, {}, operation, progress);
    const auto stageDirName = usedStageName(generation.text());
    const auto stageDir = generationsDir / stageDirName;
    const auto stagePath = checkedResult(HistoryPath::forStagingDirectory(profile, generation, stageDirName));
    PairProtocol::createEmpty(stagePath, [&] { staging.recordCreatedInode(); }, staging.leaseSlot());
    if (progress) progress(ActivationPhase::BeforeVerifyNewStage);

    const auto [core, history] = reopen(stagePath, true);
    const auto stagedCut = readStagedStoreCut(checkedResult(CoreStore::open(stagePath.corePath())),
        checkedResult(HistoryStore::open(stagePath)));
    writeSelectedGenerationAt(generationsFd.fd, generation.text(), operation, {}, true);
    sync(generationsFd.fd);
    if (progress) progress(ActivationPhase::BeforeStagedCutRecord);
    staging.recordStagedCut(stagedCut);
    if (progress) progress(ActivationPhase::BeforeReceiptPublish);
    {
        const Descriptor stageFd(::open(stageDir.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (stageFd.fd < 0) ioFailure("Cannot open the new installation");
        writePrivateFileAt(stageFd.fd, newInstallationTempName,
            encodeNewInstallation({generation, operation, core.listener, core.writerOrigin, history.writerOrigin}),
            "Cannot record the new installation");
        if (::renameat(stageFd.fd, newInstallationTempName, stageFd.fd, newInstallationName) != 0)
            ioFailure("Cannot record the new installation");
        sync(stageFd.fd);
    }
    if (progress) progress(ActivationPhase::AfterReceiptPublish);
    publishUsedStage(generationsFd.fd, stageDir, generation, staging, {}, progress);
    return generation;
}

native::Json legacyInput(const LegacyPreparation &command, int workspaceFd, const struct stat &workspace)
{
    native::Json input{
        {"operation", command.operation},
        {"source_identity", command.sourceIdentity},
        {"source_digest", command.sourceDigest},
        {"media_root", command.mediaRoot},
        {"home", command.home.installationPath()},
        {"workspace_identity", directoryIdentity(workspaceFd, workspace)},
    };
    if (command.unattended) input["unattended"] = true;
    return input;
}

// The destination of an unattended upgrade lies in the upgrade area of the
// profile it converts, apart from everything else that profile owns.
void checkUpgradeDestination(const fs::path &target, const AppPaths::Profile &home)
{
    if (target.native() != StorePaths::resolvedPath(decodeNativePath(target)).native()
        || !StorePaths::within(target, StorePaths::upgradeArea(home.data)))
        fail(CoreErrorCode::UnsafePath, "The upgrade must work in the profile's own upgrade area");
    for (const auto &path : {home.state, home.cache, home.config})
        if (!path.empty() && overlaps(target, StorePaths::resolvedPath(path)))
            fail(CoreErrorCode::UnsafePath, "The upgrade area overlaps another directory of the profile");
}

std::string legacyJson(const native::Json &body)
{
    return native::dumpJson(body);
}

std::string legacyDigest(ByteView raw)
{
    return native::sha256Hex(std::span<const std::uint8_t>(raw.data(), raw.size()));
}

ByteView bytesOf(std::string_view raw)
{
    return {reinterpret_cast<const std::uint8_t *>(raw.data()), raw.size()};
}

native::Json legacyReceipt(ByteView raw)
{
    const auto parsed = native::parseJson(
        std::string_view(reinterpret_cast<const char *>(raw.data()), raw.size()));
    if (!parsed || !parsed->is_object()) return native::Json::object();
    return *parsed;
}

void publishLegacyFile(int fd, int scratch, const char *name, ByteView raw, const PortableStop &stop)
{
    writePrivateFileAt(scratch, legacySelectionStageName, raw, "Cannot stage legacy selection metadata");
    checkCancelled(stop);
    if (::renameat2(scratch, legacySelectionStageName, fd, name, RENAME_NOREPLACE) != 0)
        ioFailure("Cannot publish legacy selection metadata");
    sync(fd);
}

bool entryExists(int dir, const char *name)
{
    struct stat info{};
    if (::fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) == 0) return true;
    if (errno == ENOENT) return false;
    ioFailure("Cannot inspect legacy selection path");
    return false;
}

std::optional<Bytes> readAdoption(int dir)
{
    return readPrivateFileAt(dir, legacyAdoptionName, 1024 * 1024, CoreErrorCode::WrongOwner,
        "Invalid legacy adoption receipt");
}

bool deliveryStatUnchanged(const struct stat &before, const struct stat &after)
{
    return before.st_dev == after.st_dev && before.st_ino == after.st_ino
        && before.st_size == after.st_size && before.st_mode == after.st_mode
        && before.st_mtim.tv_sec == after.st_mtim.tv_sec
        && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec;
}

std::optional<struct stat> inspectDeliveryFile(const fs::path &file, bool required)
{
    struct stat info{};
    if (::lstat(file.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            if (required)
                fail(CoreErrorCode::RecoveryRequired, "The adopted installation's delivery ledger is missing");
            return std::nullopt;
        }
        fail(CoreErrorCode::UnsafePath, "Cannot inspect scrobble delivery database");
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, "Unsafe scrobble delivery database file");
    if ((info.st_mode & 077) != 0)
        fail(CoreErrorCode::UnsafePath, "Scrobble delivery database permissions are not private");
    if ((info.st_mode & 07777) != 0600)
        fail(CoreErrorCode::UnsafePath, "Scrobble delivery database permissions must be owner read-write (0600)");
    return info;
}

void copyDeliveryFileToScratch(const fs::path &source, const struct stat &expectedStat,
    const fs::path &destination, const PortableStop &stop)
{
    const Descriptor src(::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (src.fd < 0)
        fail(CoreErrorCode::UnsafePath, "Cannot open scrobble delivery database");
    struct stat openedStat{};
    if (::fstat(src.fd, &openedStat) != 0 || !deliveryStatUnchanged(expectedStat, openedStat))
        fail(CoreErrorCode::UnsafePath, "Scrobble delivery database changed during verification");
    const Descriptor dst(::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (dst.fd < 0)
        ioFailure("Cannot stage scrobble delivery verification copy");
    std::array<char, 65536> buffer{};
    std::uint64_t copied = 0;
    const auto expectedBytes = static_cast<std::uint64_t>(expectedStat.st_size);
    while (copied < expectedBytes) {
        checkCancelled(stop);
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), expectedBytes - copied));
        const auto count = ::pread(src.fd, buffer.data(), chunk, static_cast<off_t>(copied));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            fail(CoreErrorCode::Storage, "Cannot read scrobble delivery database");
        for (ssize_t written = 0; written < count;) {
            const auto out = ::write(dst.fd, buffer.data() + written, static_cast<std::size_t>(count - written));
            if (out < 0 && errno == EINTR) continue;
            if (out <= 0)
                ioFailure("Cannot write scrobble delivery verification copy");
            written += out;
        }
        copied += static_cast<std::uint64_t>(count);
    }
    char extra = 0;
    const auto eofCheck = ::pread(src.fd, &extra, 1, static_cast<off_t>(copied));
    if (eofCheck != 0)
        fail(CoreErrorCode::UnsafePath, "Scrobble delivery database changed during verification");
}

void validateLegacyDeliveryLedger(const AppPaths::Profile &checkedRuntime, const fs::path &publicationScratch,
    std::string_view expectedSourceIdentity, bool requireLedger, const PortableStop &stop)
{
    const auto stateDir = StorePaths::absolute(checkedRuntime.state);
    const auto deliveryPath = decodeNativePath(stateDir / "scrobble-delivery.sqlite");
    StorePaths::checkDatabase(deliveryPath, StorePaths::absolute(checkedRuntime.root), true);
    struct stat stateInfo{};
    if (::lstat(stateDir.c_str(), &stateInfo) != 0) {
        if (errno == ENOENT) {
            if (requireLedger)
                fail(CoreErrorCode::RecoveryRequired, "The adopted installation's delivery ledger is missing");
            return;
        }
        fail(CoreErrorCode::UnsafePath, "Cannot inspect bridge runtime state directory");
    }
    if (!S_ISDIR(stateInfo.st_mode) || stateInfo.st_uid != ::geteuid())
        fail(CoreErrorCode::UnsafePath, "Bridge runtime state directory is unsafe");
    if ((stateInfo.st_mode & 077) != 0)
        fail(CoreErrorCode::UnsafePath, "Bridge runtime state directory permissions are not private");
    if ((stateInfo.st_mode & 07777) != 0700)
        fail(CoreErrorCode::UnsafePath, "Bridge runtime state directory permissions must be owner-writable (0700)");

    const auto lockFile = stateDir / ".legacy-delivery.lock";
    StorePaths::privateFile(lockFile);
    const auto checkDeliveryLockAvailability = [&] {
        StorePaths::privateFile(lockFile);
        native::LockFile deliveryLock(lockFile);
        deliveryLock.setKernelOwnership();
        if (!deliveryLock.tryLock())
            fail(CoreErrorCode::Busy, "Another runtime owns the installation's legacy delivery ledger");
        deliveryLock.unlock();
    };

    const auto deliveryFile = stateDir / "scrobble-delivery.sqlite";
    const auto walFile = fs::path(deliveryFile.native() + "-wal");
    const auto shmFile = fs::path(deliveryFile.native() + "-shm");
    const auto journalFile = fs::path(deliveryFile.native() + "-journal");

    const auto mainInfo = inspectDeliveryFile(deliveryFile, requireLedger);
    const auto walInfo = inspectDeliveryFile(walFile, false);
    const auto shmInfo = inspectDeliveryFile(shmFile, false);
    const auto journalInfo = inspectDeliveryFile(journalFile, false);

    if (!mainInfo) {
        if (walInfo || shmInfo || journalInfo)
            fail(CoreErrorCode::UnsafePath, "Unexpected sidecar beside missing scrobble delivery database");
        checkDeliveryLockAvailability();
        return;
    }
    if (mainInfo->st_size == 0) {
        if (requireLedger)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger has no verified legacy source");
        if (walInfo || shmInfo || journalInfo)
            fail(CoreErrorCode::RecoveryRequired, "Unexpected sidecar beside empty scrobble delivery database");
        checkDeliveryLockAvailability();
        return;
    }
    {
        const Descriptor headerFd(::open(deliveryFile.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (headerFd.fd < 0)
            fail(CoreErrorCode::UnsafePath, "Cannot open scrobble delivery database");
        struct stat openedInfo{};
        if (::fstat(headerFd.fd, &openedInfo) != 0 || !deliveryStatUnchanged(*mainInfo, openedInfo))
            fail(CoreErrorCode::UnsafePath, "Scrobble delivery database changed during verification");
        std::array<char, 100> header{};
        if (mainInfo->st_size < static_cast<off_t>(header.size()))
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger is not a valid SQLite database");
        std::size_t readTotal = 0;
        while (readTotal < header.size()) {
            const auto count = ::pread(headerFd.fd, header.data() + readTotal,
                header.size() - readTotal, static_cast<off_t>(readTotal));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0)
                fail(CoreErrorCode::Storage, "Cannot read scrobble delivery database header");
            readTotal += static_cast<std::size_t>(count);
        }
        constexpr std::string_view sqliteMagic("SQLite format 3\0", 16);
        if (!std::ranges::equal(sqliteMagic, std::span(header).first(16)))
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger is not a valid SQLite database");
    }

    const bool hasWal = walInfo && walInfo->st_size > 0;
    const bool hasJournal = journalInfo && journalInfo->st_size > 0;
    struct ScratchDeliveryGuard {
        fs::path base;
        void clean() const
        {
            for (const auto *suffix : {"", "-wal", "-shm", "-journal"})
                (void)::unlink((base.native() + suffix).c_str());
        }
        ~ScratchDeliveryGuard() { clean(); }
    } scratchGuard{publicationScratch / "scrobble-delivery.sqlite"};

    // The captured history bounds what a sound ledger of it can hold.
    std::error_code absent;
    const auto captured = fs::file_size(publicationScratch / "history.sqlite", absent);
    const std::uint64_t maxDeliveryCopyBytes = (512ULL << 20) + (absent ? 0 : 32 * captured);
    const std::uint64_t totalBytes = static_cast<std::uint64_t>(mainInfo->st_size)
        + (hasWal ? static_cast<std::uint64_t>(walInfo->st_size) : 0)
        + (hasJournal ? static_cast<std::uint64_t>(journalInfo->st_size) : 0);
    if (totalBytes > maxDeliveryCopyBytes)
        fail(CoreErrorCode::ResourceRefused, "Scrobble delivery database exceeds its verification size limit");
    scratchGuard.clean();
    copyDeliveryFileToScratch(deliveryFile, *mainInfo, scratchGuard.base, stop);
    if (hasWal)
        copyDeliveryFileToScratch(walFile, *walInfo, fs::path(scratchGuard.base.native() + "-wal"), stop);
    if (hasJournal)
        copyDeliveryFileToScratch(journalFile, *journalInfo, fs::path(scratchGuard.base.native() + "-journal"), stop);

    int openFlags = SQLITE_OPEN_READWRITE;
#ifdef SQLITE_OPEN_NOFOLLOW
    openFlags |= SQLITE_OPEN_NOFOLLOW;
#endif
    struct DeliveryConnection {
        sqlite3 *db = nullptr;
        ~DeliveryConnection() { if (db) sqlite3_close_v2(db); }
    } connection;
    if (sqlite3_open_v2(scratchGuard.base.c_str(), &connection.db, openFlags, nullptr) != SQLITE_OK || !connection.db)
        fail(CoreErrorCode::RecoveryRequired, "Cannot open the delivery ledger");
    if (sqlite3_busy_timeout(connection.db, 1500) != SQLITE_OK
        || sqlite3_db_config(connection.db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK
        || sqlite3_db_config(connection.db, SQLITE_DBCONFIG_DQS_DML, 0, nullptr) != SQLITE_OK)
        fail(CoreErrorCode::RecoveryRequired, "Cannot configure delivery ledger inspection");

    struct DeliveryStatement {
        sqlite3_stmt *stmt = nullptr;
        ~DeliveryStatement() { if (stmt) sqlite3_finalize(stmt); }
    };
    const auto prepareStatement = [&](std::string_view sql, DeliveryStatement &out) {
        return sqlite3_prepare_v3(connection.db, sql.data(), static_cast<int>(sql.size()),
            SQLITE_PREPARE_NO_VTAB, &out.stmt, nullptr);
    };
    const auto columnText = [](sqlite3_stmt *stmt, int col) -> std::string_view {
        if (sqlite3_column_type(stmt, col) != SQLITE_TEXT) return {};
        const auto *raw = reinterpret_cast<const char *>(sqlite3_column_text(stmt, col));
        const int len = sqlite3_column_bytes(stmt, col);
        if (!raw || len < 0) return {};
        return std::string_view(raw, static_cast<std::size_t>(len));
    };
    const auto uppercaseAscii = [](std::string_view text) {
        std::string out(text);
        for (char &ch : out)
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        return out;
    };

    {
        DeliveryStatement integrity;
        if (prepareStatement("PRAGMA quick_check", integrity) != SQLITE_OK
            || sqlite3_step(integrity.stmt) != SQLITE_ROW)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger failed its integrity check");
        if (columnText(integrity.stmt, 0) != "ok" || sqlite3_step(integrity.stmt) != SQLITE_DONE)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger failed its integrity check");
    }

    bool anySchemaObject = false;
    bool hasDeliveryTable = false;
    bool hasMetaTable = false;
    bool hasPendingIndex = false;
    bool hasBridgePendingOpTable = false;
    bool hasBridgePendingListenTable = false;
    {
        DeliveryStatement masterQuery;
        if (prepareStatement(
                "SELECT type, name, tbl_name FROM sqlite_master "
                "WHERE NOT (type='table' AND name GLOB 'sqlite_stat[1-4]')",
                masterQuery) != SQLITE_OK)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        for (;;) {
            const int step = sqlite3_step(masterQuery.stmt);
            if (step == SQLITE_DONE) break;
            if (step != SQLITE_ROW)
                fail(CoreErrorCode::RecoveryRequired, "Cannot inspect the delivery ledger schema");
            anySchemaObject = true;
            const auto type = columnText(masterQuery.stmt, 0);
            const auto name = columnText(masterQuery.stmt, 1);
            const auto tblName = columnText(masterQuery.stmt, 2);
            if (type == "table" && name == "scrobble_delivery" && tblName == "scrobble_delivery") {
                hasDeliveryTable = true;
            } else if (type == "table" && name == "scrobble_meta" && tblName == "scrobble_meta") {
                hasMetaTable = true;
            } else if (type == "index" && name == "scrobble_pending" && tblName == "scrobble_delivery") {
                hasPendingIndex = true;
            } else if (type == "table" && name == "scrobble_bridge_pending_op" && tblName == "scrobble_bridge_pending_op") {
                hasBridgePendingOpTable = true;
            } else if (type == "table" && name == "scrobble_bridge_pending_listen" && tblName == "scrobble_bridge_pending_listen") {
                hasBridgePendingListenTable = true;
            } else {
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            }
        }
    }

    bool bridgePendingOpHasExtendedColumns = false;
    if (!anySchemaObject) {
        if (requireLedger)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger has no verified legacy source");
    } else {
        const bool completeSchema = hasDeliveryTable && hasPendingIndex && hasMetaTable
            && (!hasBridgePendingListenTable || hasBridgePendingOpTable);
        const bool validPartialPrefix = !requireLedger && hasDeliveryTable && !hasMetaTable
            && !hasBridgePendingOpTable && !hasBridgePendingListenTable;
        if (!completeSchema && !validPartialPrefix)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");

        struct ExpectedColumn {
            std::string_view name;
            std::string_view type;
            int notNull;
            std::optional<std::string_view> defaultValue;
            int pk;
        };
        const auto tableColumnsMatch = [&](std::string_view pragmaSql, std::span<const ExpectedColumn> expected) -> bool {
            DeliveryStatement info;
            if (prepareStatement(pragmaSql, info) != SQLITE_OK)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            std::size_t matched = 0;
            for (;;) {
                const int step = sqlite3_step(info.stmt);
                if (step == SQLITE_DONE) break;
                if (step != SQLITE_ROW)
                    fail(CoreErrorCode::RecoveryRequired, "Cannot inspect the delivery ledger schema");
                const auto colName = columnText(info.stmt, 1);
                const auto colType = uppercaseAscii(columnText(info.stmt, 2));
                const int notNull = sqlite3_column_int(info.stmt, 3);
                const bool defaultIsNull = sqlite3_column_type(info.stmt, 4) == SQLITE_NULL;
                const int pk = sqlite3_column_int(info.stmt, 5);
                const int hidden = sqlite3_column_int(info.stmt, 6);
                if (hidden != 0 || matched >= expected.size())
                    return false;
                const auto &want = expected[matched];
                const bool defaultMatches = want.defaultValue
                    ? (!defaultIsNull && columnText(info.stmt, 4) == *want.defaultValue)
                    : defaultIsNull;
                if (colName != want.name || colType != want.type || notNull != want.notNull
                    || !defaultMatches || pk != want.pk)
                    return false;
                ++matched;
            }
            return matched == expected.size();
        };
        const auto checkTableColumns = [&](std::string_view pragmaSql, std::span<const ExpectedColumn> expected) {
            if (!tableColumnsMatch(pragmaSql, expected))
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        };
        const auto requireWithoutRowid = [&](std::string_view tableName) {
            DeliveryStatement probe;
            const std::string sql = "SELECT _rowid_ FROM " + std::string(tableName) + " LIMIT 0";
            const int status = prepareStatement(sql, probe);
            if (status == SQLITE_OK || (status & 0xff) != SQLITE_ERROR)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        };

        constexpr std::array<ExpectedColumn, 7> deliveryColumns{{
            {"generation_id", "TEXT", 1, std::nullopt, 1},
            {"listen_id", "TEXT", 1, std::nullopt, 2},
            {"destination_id", "TEXT", 1, std::nullopt, 3},
            {"listened_at", "INTEGER", 1, std::nullopt, 0},
            {"track", "BLOB", 1, std::nullopt, 0},
            {"ready", "INTEGER", 1, std::nullopt, 0},
            {"sent", "INTEGER", 1, std::string_view{"0"}, 0},
        }};
        constexpr std::array<ExpectedColumn, 3> metaColumns{{
            {"generation_id", "TEXT", 1, std::nullopt, 1},
            {"key", "TEXT", 1, std::nullopt, 2},
            {"value", "TEXT", 1, std::nullopt, 0},
        }};
        constexpr std::array<ExpectedColumn, 7> bridgePendingOpColumns{{
            {"op_id", "TEXT", 1, std::nullopt, 1},
            {"kind", "TEXT", 1, std::nullopt, 0},
            {"destination_id", "TEXT", 1, std::nullopt, 0},
            {"cutoff_listen_id", "INTEGER", 1, std::nullopt, 0},
            {"adopted_applied", "INTEGER", 0, std::nullopt, 0},
            {"member_count", "INTEGER", 0, std::nullopt, 0},
            {"member_checksum", "TEXT", 0, std::nullopt, 0},
        }};
        constexpr std::array<ExpectedColumn, 4> bridgePendingOpLegacyColumns{{
            {"op_id", "TEXT", 1, std::nullopt, 1},
            {"kind", "TEXT", 1, std::nullopt, 0},
            {"destination_id", "TEXT", 1, std::nullopt, 0},
            {"cutoff_listen_id", "INTEGER", 1, std::nullopt, 0},
        }};
        constexpr std::array<ExpectedColumn, 3> bridgePendingListenColumns{{
            {"op_id", "TEXT", 1, std::nullopt, 1},
            {"destination_id", "TEXT", 1, std::nullopt, 2},
            {"listen_id", "INTEGER", 1, std::nullopt, 3},
        }};
        checkTableColumns("PRAGMA main.table_xinfo(scrobble_delivery)", deliveryColumns);
        requireWithoutRowid("scrobble_delivery");

        if (hasPendingIndex) {
            bool verifiedPendingIndex = false;
            {
                DeliveryStatement indexes;
                if (prepareStatement("PRAGMA main.index_list(scrobble_delivery)", indexes) != SQLITE_OK)
                    fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
                for (;;) {
                    const int step = sqlite3_step(indexes.stmt);
                    if (step == SQLITE_DONE) break;
                    if (step != SQLITE_ROW)
                        fail(CoreErrorCode::RecoveryRequired, "Cannot inspect the delivery ledger schema");
                    const auto idxName = columnText(indexes.stmt, 1);
                    const int partial = sqlite3_column_int(indexes.stmt, 4);
                    if (idxName != "scrobble_pending") continue;
                    if (partial != 0)
                        fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
                    verifiedPendingIndex = true;
                }
            }
            if (!verifiedPendingIndex)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");

            constexpr std::array<std::string_view, 6> expectedPendingCols{{
                "generation_id", "destination_id", "ready", "sent", "listened_at", "listen_id"
            }};
            {
                DeliveryStatement indexCols;
                if (prepareStatement("PRAGMA main.index_xinfo('scrobble_pending')", indexCols) != SQLITE_OK)
                    fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
                std::size_t matched = 0;
                for (;;) {
                    const int step = sqlite3_step(indexCols.stmt);
                    if (step == SQLITE_DONE) break;
                    if (step != SQLITE_ROW)
                        fail(CoreErrorCode::RecoveryRequired, "Cannot inspect the delivery ledger schema");
                    if (!sqlite3_column_int(indexCols.stmt, 5)) continue;
                    const auto colName = columnText(indexCols.stmt, 2);
                    const auto coll = uppercaseAscii(columnText(indexCols.stmt, 4));
                    if (matched >= expectedPendingCols.size() || colName != expectedPendingCols[matched] || coll != "BINARY")
                        fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
                    ++matched;
                }
                if (matched != expectedPendingCols.size())
                    fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            }
        }

        if (hasBridgePendingOpTable) {
            if (tableColumnsMatch("PRAGMA main.table_xinfo(scrobble_bridge_pending_op)", bridgePendingOpColumns)) {
                bridgePendingOpHasExtendedColumns = true;
            } else if (!tableColumnsMatch("PRAGMA main.table_xinfo(scrobble_bridge_pending_op)", bridgePendingOpLegacyColumns)) {
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            }
            requireWithoutRowid("scrobble_bridge_pending_op");
        }
        if (hasBridgePendingListenTable) {
            checkTableColumns("PRAGMA main.table_xinfo(scrobble_bridge_pending_listen)", bridgePendingListenColumns);
            requireWithoutRowid("scrobble_bridge_pending_listen");
        }

        const auto requireEmptyTable = [&](const char *tableSql, const char *message) {
            DeliveryStatement rowCount;
            if (prepareStatement(tableSql, rowCount) != SQLITE_OK
                || sqlite3_step(rowCount.stmt) != SQLITE_ROW
                || sqlite3_column_type(rowCount.stmt, 0) != SQLITE_INTEGER
                || sqlite3_column_int64(rowCount.stmt, 0) != 0
                || sqlite3_step(rowCount.stmt) != SQLITE_DONE)
                fail(CoreErrorCode::RecoveryRequired, message);
        };

        if (hasMetaTable) {
            checkTableColumns("PRAGMA main.table_xinfo(scrobble_meta)", metaColumns);
            requireWithoutRowid("scrobble_meta");

            DeliveryStatement sourceQuery;
            if (prepareStatement("SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'",
                    sourceQuery) != SQLITE_OK)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger has no verified legacy source");
            const int step = sqlite3_step(sourceQuery.stmt);
            if (step == SQLITE_ROW) {
                const auto recorded = columnText(sourceQuery.stmt, 0);
                if (recorded.empty()) {
                    fail(CoreErrorCode::RecoveryRequired, "The delivery ledger has no verified legacy source");
                } else if (recorded != expectedSourceIdentity) {
                    fail(CoreErrorCode::WrongOwner, "The legacy installation does not own this delivery ledger");
                }
            } else if (step == SQLITE_DONE) {
                if (requireLedger)
                    fail(CoreErrorCode::RecoveryRequired, "The delivery ledger has no verified legacy source");
                // Initial confirmation may claim a newly initialized ledger with no
                // source marker only when every present ledger table is completely empty.
                requireEmptyTable("SELECT count(*) FROM scrobble_delivery",
                    "The delivery ledger has no verified legacy source");
                requireEmptyTable("SELECT count(*) FROM scrobble_meta",
                    "The delivery ledger has no verified legacy source");
                if (hasBridgePendingOpTable)
                    requireEmptyTable("SELECT count(*) FROM scrobble_bridge_pending_op",
                        "The delivery ledger has no verified legacy source");
                if (hasBridgePendingListenTable)
                    requireEmptyTable("SELECT count(*) FROM scrobble_bridge_pending_listen",
                        "The delivery ledger has no verified legacy source");
            } else {
                fail(CoreErrorCode::RecoveryRequired, "Cannot read the delivery ledger");
            }
        } else {
            // A genuine interrupted schema-creation prefix has no scrobble_meta yet and
            // must contain zero delivery rows.
            requireEmptyTable("SELECT count(*) FROM scrobble_delivery",
                "The delivery ledger schema is invalid");
        }
    }

    // Verify that ScrobbleDeliveryStore's exact startup, conflict-target, default-value,
    // and state-transition statements succeed on the private scratch copy without
    // touching bridge-runtime/state.
    {
        DeliveryStatement walMode;
        if (prepareStatement("PRAGMA journal_mode=WAL", walMode) != SQLITE_OK
            || sqlite3_step(walMode.stmt) != SQLITE_ROW
            || columnText(walMode.stmt, 0) != "wal")
            fail(CoreErrorCode::RecoveryRequired, "Cannot initialize the delivery ledger WAL mode");
    }
    const auto execChecked = [&](const char *sql) {
        if (sqlite3_exec(connection.db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema cannot be initialized");
    };
    execChecked("PRAGMA synchronous=FULL");
    execChecked("BEGIN IMMEDIATE");
    execChecked(R"(CREATE TABLE IF NOT EXISTS scrobble_delivery(
        generation_id TEXT NOT NULL, listen_id TEXT NOT NULL, destination_id TEXT NOT NULL,
        listened_at INTEGER NOT NULL, track BLOB NOT NULL,
        ready INTEGER NOT NULL CHECK(ready IN(0,1)), sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1)),
        PRIMARY KEY(generation_id,listen_id,destination_id)) WITHOUT ROWID)");
    execChecked(R"(CREATE INDEX IF NOT EXISTS scrobble_pending
        ON scrobble_delivery(generation_id,destination_id,ready,sent,listened_at,listen_id))");
    execChecked(R"(CREATE TABLE IF NOT EXISTS scrobble_meta(
        generation_id TEXT NOT NULL, key TEXT NOT NULL, value TEXT NOT NULL,
        PRIMARY KEY(generation_id,key)) WITHOUT ROWID)");
    execChecked("COMMIT");
    {
        std::optional<std::string> pendingOpDdl;
        {
            DeliveryStatement ddlQuery;
            if (prepareStatement(
                    "SELECT sql FROM sqlite_master WHERE type='table' AND name='scrobble_bridge_pending_op'",
                    ddlQuery) != SQLITE_OK)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            const int step = sqlite3_step(ddlQuery.stmt);
            if (step == SQLITE_ROW) {
                pendingOpDdl = std::string(columnText(ddlQuery.stmt, 0));
            } else if (step != SQLITE_DONE) {
                fail(CoreErrorCode::RecoveryRequired, "Cannot inspect the delivery ledger schema");
            }
        }
        if (!pendingOpDdl) {
            execChecked(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_op(
                op_id TEXT PRIMARY KEY,
                kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
                destination_id TEXT NOT NULL,
                cutoff_listen_id INTEGER NOT NULL,
                adopted_applied INTEGER,
                member_count INTEGER,
                member_checksum TEXT) WITHOUT ROWID)");
        } else if (!pendingOpDdl->contains("mark_owed")) {
            execChecked("BEGIN IMMEDIATE");
            execChecked("ALTER TABLE scrobble_bridge_pending_op RENAME TO scrobble_bridge_pending_op_old");
            execChecked(R"(CREATE TABLE scrobble_bridge_pending_op(
                op_id TEXT PRIMARY KEY,
                kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
                destination_id TEXT NOT NULL,
                cutoff_listen_id INTEGER NOT NULL,
                adopted_applied INTEGER,
                member_count INTEGER,
                member_checksum TEXT) WITHOUT ROWID)");
            execChecked(
                "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
                "SELECT op_id, kind, destination_id, cutoff_listen_id FROM scrobble_bridge_pending_op_old");
            execChecked("DROP TABLE scrobble_bridge_pending_op_old");
            execChecked("COMMIT");
        } else if (!bridgePendingOpHasExtendedColumns) {
            execChecked("BEGIN IMMEDIATE");
            execChecked("ALTER TABLE scrobble_bridge_pending_op ADD COLUMN adopted_applied INTEGER");
            execChecked("ALTER TABLE scrobble_bridge_pending_op ADD COLUMN member_count INTEGER");
            execChecked("ALTER TABLE scrobble_bridge_pending_op ADD COLUMN member_checksum TEXT");
            execChecked("COMMIT");
        }
        execChecked(R"(CREATE TABLE IF NOT EXISTS scrobble_bridge_pending_listen(
            op_id TEXT NOT NULL,
            destination_id TEXT NOT NULL,
            listen_id INTEGER NOT NULL,
            PRIMARY KEY(op_id, destination_id, listen_id)) WITHOUT ROWID)");
    }
    {
        DeliveryStatement deliveryWriteCheck;
        if (prepareStatement(
                "INSERT INTO scrobble_delivery(generation_id,listen_id,destination_id,listened_at,track,ready,sent) "
                "VALUES(?,?,?,?,?,?,?) ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING",
                deliveryWriteCheck) != SQLITE_OK)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        DeliveryStatement metaWriteCheck;
        if (prepareStatement(
                "INSERT INTO scrobble_meta VALUES(?,?,?) "
                "ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value",
                metaWriteCheck) != SQLITE_OK)
            fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");

        // Exercise ScrobbleDeliveryStore's exact owe, accept, clearPending, markSent,
        // discard/delete, seedLegacy, and metadata transitions on the scratch copy.
        execChecked("BEGIN IMMEDIATE");
        constexpr std::string_view probeGen = "__muzaiten_delivery_verify__";
        constexpr std::string_view probeListen = "listen_00000000000000000000000000";
        constexpr std::string_view probeDest = "verify-destination";
        constexpr std::string_view probeTrack = "{}";
        constexpr std::string_view probeMetaKey = "__muzaiten_meta_verify__";
        const auto bindText = [](sqlite3_stmt *stmt, int index, std::string_view value) {
            return sqlite3_bind_text(stmt, index, value.data(), static_cast<int>(value.size()), SQLITE_STATIC) == SQLITE_OK;
        };
        const auto assertDeliveryRow = [&](int expectedReady, int expectedSent) {
            DeliveryStatement readBack;
            if (prepareStatement(
                    "SELECT ready, sent FROM scrobble_delivery WHERE generation_id=?1 AND listen_id=?2 AND destination_id=?3",
                    readBack) != SQLITE_OK
                || !bindText(readBack.stmt, 1, probeGen)
                || !bindText(readBack.stmt, 2, probeListen)
                || !bindText(readBack.stmt, 3, probeDest)
                || sqlite3_step(readBack.stmt) != SQLITE_ROW
                || sqlite3_column_type(readBack.stmt, 0) != SQLITE_INTEGER
                || sqlite3_column_int(readBack.stmt, 0) != expectedReady
                || sqlite3_column_type(readBack.stmt, 1) != SQLITE_INTEGER
                || sqlite3_column_int(readBack.stmt, 1) != expectedSent
                || sqlite3_step(readBack.stmt) != SQLITE_DONE)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        };
        const auto deleteProbeRow = [&](bool expectChange) {
            DeliveryStatement clearProbe;
            if (prepareStatement(
                    "DELETE FROM scrobble_delivery WHERE generation_id=?1 AND listen_id=?2 AND destination_id=?3",
                    clearProbe) != SQLITE_OK
                || !bindText(clearProbe.stmt, 1, probeGen)
                || !bindText(clearProbe.stmt, 2, probeListen)
                || !bindText(clearProbe.stmt, 3, probeDest)
                || sqlite3_step(clearProbe.stmt) != SQLITE_DONE
                || (expectChange && sqlite3_changes(connection.db) != 1))
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        };
        const auto insertOweProbe = [&](int readyValue) {
            DeliveryStatement oweProbe;
            if (prepareStatement(
                    "INSERT INTO scrobble_delivery(generation_id,listen_id,destination_id,listened_at,track,ready) "
                    "VALUES(?,?,?,?,?,?) ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING",
                    oweProbe) != SQLITE_OK
                || !bindText(oweProbe.stmt, 1, probeGen)
                || !bindText(oweProbe.stmt, 2, probeListen)
                || !bindText(oweProbe.stmt, 3, probeDest)
                || sqlite3_bind_int64(oweProbe.stmt, 4, 1) != SQLITE_OK
                || sqlite3_bind_blob(oweProbe.stmt, 5, probeTrack.data(), static_cast<int>(probeTrack.size()), SQLITE_STATIC) != SQLITE_OK
                || sqlite3_bind_int(oweProbe.stmt, 6, readyValue) != SQLITE_OK
                || sqlite3_step(oweProbe.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        };

        // ready=0 -> accept (ready=1) -> clearPending (ready=0) -> discard (DELETE)
        deleteProbeRow(false);
        insertOweProbe(0);
        assertDeliveryRow(0, 0);
        {
            DeliveryStatement acceptProbe;
            if (prepareStatement(
                    "UPDATE scrobble_delivery SET ready=1 WHERE generation_id=?1 AND listen_id=?2",
                    acceptProbe) != SQLITE_OK
                || !bindText(acceptProbe.stmt, 1, probeGen)
                || !bindText(acceptProbe.stmt, 2, probeListen)
                || sqlite3_step(acceptProbe.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            assertDeliveryRow(1, 0);
        }
        {
            DeliveryStatement clearPendingProbe;
            if (prepareStatement(
                    "UPDATE scrobble_delivery SET ready=0 WHERE generation_id=?1 AND destination_id=?2 AND ready=1 AND sent=0",
                    clearPendingProbe) != SQLITE_OK
                || !bindText(clearPendingProbe.stmt, 1, probeGen)
                || !bindText(clearPendingProbe.stmt, 2, probeDest)
                || sqlite3_step(clearPendingProbe.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            assertDeliveryRow(0, 0);
        }
        {
            DeliveryStatement discardProbe;
            if (prepareStatement(
                    "DELETE FROM scrobble_delivery WHERE generation_id=?1 AND listen_id=?2 AND ready=0",
                    discardProbe) != SQLITE_OK
                || !bindText(discardProbe.stmt, 1, probeGen)
                || !bindText(discardProbe.stmt, 2, probeListen)
                || sqlite3_step(discardProbe.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        }

        // ready=1 (default sent=0) -> markSent (sent=1) -> DELETE
        insertOweProbe(1);
        assertDeliveryRow(1, 0);
        {
            DeliveryStatement markSentProbe;
            if (prepareStatement(
                    "UPDATE scrobble_delivery SET sent=1 WHERE generation_id=?1 AND destination_id=?2 AND listen_id=?3 AND ready=1",
                    markSentProbe) != SQLITE_OK
                || !bindText(markSentProbe.stmt, 1, probeGen)
                || !bindText(markSentProbe.stmt, 2, probeDest)
                || !bindText(markSentProbe.stmt, 3, probeListen)
                || sqlite3_step(markSentProbe.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            assertDeliveryRow(1, 1);
        }
        deleteProbeRow(true);

        // seedLegacy with sent=1 -> DELETE
        {
            DeliveryStatement seedProbe;
            if (prepareStatement(
                    "INSERT INTO scrobble_delivery(generation_id,listen_id,destination_id,listened_at,track,ready,sent) "
                    "VALUES(?1,?2,?3,1,?4,1,1) ON CONFLICT(generation_id,listen_id,destination_id) DO NOTHING",
                    seedProbe) != SQLITE_OK
                || !bindText(seedProbe.stmt, 1, probeGen)
                || !bindText(seedProbe.stmt, 2, probeListen)
                || !bindText(seedProbe.stmt, 3, probeDest)
                || sqlite3_bind_blob(seedProbe.stmt, 4, probeTrack.data(), static_cast<int>(probeTrack.size()), SQLITE_STATIC) != SQLITE_OK
                || sqlite3_step(seedProbe.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            assertDeliveryRow(1, 1);
        }
        deleteProbeRow(true);

        // scrobble_meta upsert, update, readback, and delete
        for (const std::string_view value : {std::string_view{"v1"}, std::string_view{"v2"}}) {
            DeliveryStatement upsertMeta;
            if (prepareStatement(
                    "INSERT INTO scrobble_meta VALUES(?1,?2,?3) "
                    "ON CONFLICT(generation_id,key) DO UPDATE SET value=excluded.value",
                    upsertMeta) != SQLITE_OK
                || !bindText(upsertMeta.stmt, 1, probeGen)
                || !bindText(upsertMeta.stmt, 2, probeMetaKey)
                || !bindText(upsertMeta.stmt, 3, value)
                || sqlite3_step(upsertMeta.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            DeliveryStatement readMeta;
            if (prepareStatement(
                    "SELECT value FROM scrobble_meta WHERE generation_id=?1 AND key=?2",
                    readMeta) != SQLITE_OK
                || !bindText(readMeta.stmt, 1, probeGen)
                || !bindText(readMeta.stmt, 2, probeMetaKey)
                || sqlite3_step(readMeta.stmt) != SQLITE_ROW
                || columnText(readMeta.stmt, 0) != value
                || sqlite3_step(readMeta.stmt) != SQLITE_DONE)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        }
        {
            DeliveryStatement deleteMeta;
            if (prepareStatement(
                    "DELETE FROM scrobble_meta WHERE generation_id=?1 AND key=?2",
                    deleteMeta) != SQLITE_OK
                || !bindText(deleteMeta.stmt, 1, probeGen)
                || !bindText(deleteMeta.stmt, 2, probeMetaKey)
                || sqlite3_step(deleteMeta.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        }
        // scrobble_bridge_pending_op and scrobble_bridge_pending_listen transitions
        constexpr std::string_view probeOpId = "__muzaiten_pending_op_verify__";
        for (const std::string_view kind : {
                 std::string_view{"clear_pending"},
                 std::string_view{"forget_destination"},
                 std::string_view{"mark_owed"},
             }) {
            DeliveryStatement clearOp;
            if (prepareStatement("DELETE FROM scrobble_bridge_pending_op WHERE op_id=?1", clearOp) != SQLITE_OK
                || !bindText(clearOp.stmt, 1, probeOpId)
                || sqlite3_step(clearOp.stmt) != SQLITE_DONE)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            DeliveryStatement insertOp;
            if (prepareStatement(
                    "INSERT INTO scrobble_bridge_pending_op("
                    "op_id, kind, destination_id, cutoff_listen_id, adopted_applied, member_count, member_checksum) "
                    "VALUES(?1,?2,?3,1,0,1,'verify')",
                    insertOp) != SQLITE_OK
                || !bindText(insertOp.stmt, 1, probeOpId)
                || !bindText(insertOp.stmt, 2, kind)
                || !bindText(insertOp.stmt, 3, probeDest)
                || sqlite3_step(insertOp.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            DeliveryStatement deleteOp;
            if (prepareStatement("DELETE FROM scrobble_bridge_pending_op WHERE op_id=?1", deleteOp) != SQLITE_OK
                || !bindText(deleteOp.stmt, 1, probeOpId)
                || sqlite3_step(deleteOp.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        }
        {
            DeliveryStatement clearListen;
            if (prepareStatement(
                    "DELETE FROM scrobble_bridge_pending_listen WHERE op_id=?1 AND destination_id=?2 AND listen_id=1",
                    clearListen) != SQLITE_OK
                || !bindText(clearListen.stmt, 1, probeOpId)
                || !bindText(clearListen.stmt, 2, probeDest)
                || sqlite3_step(clearListen.stmt) != SQLITE_DONE)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            DeliveryStatement insertListen;
            if (prepareStatement(
                    "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) VALUES(?1,?2,1)",
                    insertListen) != SQLITE_OK
                || !bindText(insertListen.stmt, 1, probeOpId)
                || !bindText(insertListen.stmt, 2, probeDest)
                || sqlite3_step(insertListen.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
            DeliveryStatement deleteListen;
            if (prepareStatement(
                    "DELETE FROM scrobble_bridge_pending_listen WHERE op_id=?1 AND destination_id=?2 AND listen_id=1",
                    deleteListen) != SQLITE_OK
                || !bindText(deleteListen.stmt, 1, probeOpId)
                || !bindText(deleteListen.stmt, 2, probeDest)
                || sqlite3_step(deleteListen.stmt) != SQLITE_DONE
                || sqlite3_changes(connection.db) != 1)
                fail(CoreErrorCode::RecoveryRequired, "The delivery ledger schema is invalid");
        }
        execChecked("ROLLBACK");
    }

    struct stat afterStateInfo{};
    if (::lstat(stateDir.c_str(), &afterStateInfo) != 0
        || afterStateInfo.st_dev != stateInfo.st_dev || afterStateInfo.st_ino != stateInfo.st_ino
        || afterStateInfo.st_mode != stateInfo.st_mode)
        fail(CoreErrorCode::UnsafePath, "Bridge runtime state directory changed during verification");
    const auto afterMain = inspectDeliveryFile(deliveryFile, true);
    const auto afterWal = inspectDeliveryFile(walFile, false);
    const auto afterShm = inspectDeliveryFile(shmFile, false);
    const auto afterJournal = inspectDeliveryFile(journalFile, false);
    if (!afterMain || !deliveryStatUnchanged(*mainInfo, *afterMain)
        || (walInfo.has_value() != afterWal.has_value())
        || (walInfo && !deliveryStatUnchanged(*walInfo, *afterWal))
        || (shmInfo.has_value() != afterShm.has_value())
        || (shmInfo && !deliveryStatUnchanged(*shmInfo, *afterShm))
        || (journalInfo.has_value() != afterJournal.has_value())
        || (journalInfo && !deliveryStatUnchanged(*journalInfo, *afterJournal)))
        fail(CoreErrorCode::UnsafePath, "Scrobble delivery database changed during verification");
    checkDeliveryLockAvailability();
}

void checkPreparedFootprint(int fd, bool moved)
{
    const int copy = ::dup(fd);
    if (copy < 0) ioFailure("Cannot enumerate the prepared pair");
    const auto close = [](DIR *directory) { ::closedir(directory); };
    const std::unique_ptr<DIR, decltype(close)> entries(::fdopendir(copy), close);
    if (!entries) {
        ::close(copy);
        ioFailure("Cannot enumerate the prepared pair");
    }
    errno = 0;
    while (const auto *entry = ::readdir(entries.get())) {
        const std::string_view name(entry->d_name);
        if (name == "." || name == ".." || (moved && name == "bridge-runtime")) continue;
        if (!allowedGenerationFile(name, /*allowActivationFiles=*/false, /*allowTempWitness=*/false))
            fail(CoreErrorCode::WrongOwner, "Prepared generation contains a borrowed entry");
        struct stat info{};
        if (::fstatat(fd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0)
            ioFailure("Cannot inspect a prepared pair file");
        checkOwnedFileStat(info);
        errno = 0;
    }
    if (errno != 0) ioFailure("Cannot enumerate the prepared pair");
}

std::size_t admitLegacyPlaylistMatches(const Database &db, const LegacyPreparation &command,
    const native::Json &receipt, const ReadLegacyPlaylistMatches &readMatches, const PortableStop &stop)
{
    const auto origin = native::getString(receipt, "source_origin");
    const auto generation = native::getString(native::getObjectOrEmpty(receipt, "preview"), "source_generation");
    checkIdentity(origin, "origin");
    checkIdentity(generation, "generation");
    if (!Query(db, R"(SELECT 1 FROM principal_trust t JOIN identity i ON i.rid=t.origin_rid
        WHERE i.public_id=?1 AND t.basis='predecessor')", origin).next())
        fail(CoreErrorCode::WrongOwner, "Legacy playlist evidence requires the adopted predecessor origin");

    const auto digest = valueDigest(stringValue(command.sourceDigest));
    Query originals(db, R"(SELECT kind,body FROM ops_portable_inert
        WHERE digest=?1 AND carrier=?2 AND kind IN ('section','occurrence') ORDER BY seq)",
        ByteView(digest), RowId(Carrier::Mlb));
    std::string originalPlaylist;
    const auto nextOriginal = [&]() -> std::optional<Value> {
        while (originals.next()) {
            checkCancelled(stop);
            auto body = decodeRecord(originals.bytes(1));
            if (originals.text(0) == "section") {
                originalPlaylist = textMember(body, "kind") == "playlist" ? textMember(body, "playlist") : "";
            } else if (!originalPlaylist.empty()) {
                return body;
            }
        }
        return {};
    };
    const auto hasCoordinate = [](const Value &body, const char *key, RowId coordinate) {
        const auto *value = member(body, key);
        if (coordinate < 0) {
            const auto *actual = get<Negative>(value);
            return actual && actual->argument == static_cast<std::uint64_t>(-(coordinate + 1));
        }
        const auto *actual = get<std::uint64_t>(value);
        return actual && *actual == static_cast<std::uint64_t>(coordinate);
    };
    std::vector<Bytes> pending;
    std::size_t count = 0, bytes = 0;
    const auto flush = [&] {
        if (pending.empty()) return;
        std::vector<CatalogueRecord> records;
        records.reserve(pending.size());
        for (const auto &body : pending) records.push_back({RecordKind::Evidence, body});
        (void)acceptCatalogue(db, {{Carrier::Mlb, origin, generation, {}, ValueProfile::Muzaiten, true}, records}, stop);
        count += pending.size();
        pending.clear();
        bytes = 0;
    };

    readMatches(origin, generation, [&](std::string_view playlist, RowId row, RowId ordinal, const Value &evidence) {
        if (textMember(evidence, "origin") != origin || textMember(evidence, "kind") != legacyPlaylistMatchKind ||
            textMember(evidence, "class") != "private" || textMember(evidence, "method") != "native-bridge")
            fail(CoreErrorCode::WrongOwner, "Invalid legacy playlist evidence provenance");
        const auto subject = textMember(evidence, "subject");
        const auto original = nextOriginal();
        const auto *legacy = original ? member(member(*original, "extensions"), "org.muzaiten.legacy-source.v1") : nullptr;
        if (!legacy || originalPlaylist != playlist || textMember(*original, "id") != subject ||
            !hasCoordinate(*legacy, "row", row) || !hasCoordinate(*legacy, "ordinal", ordinal) ||
            !Query(db, R"(SELECT 1 FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                JOIN playlist p USING(playlist_rid) JOIN identity owner ON owner.rid=o.playlist_rid
                JOIN ops_portable_occurrence_owner binding ON binding.id=i.public_id AND binding.owner=owner.public_id
                WHERE i.public_id=?1 AND owner.public_id=?2 AND p.kind='playlist')", subject, playlist).next())
            fail(CoreErrorCode::WrongOwner, "Legacy occurrence does not match its adopted playlist and row");

        auto body = encodeRecord(evidence);
        if (body.size() > CatalogueBatch::maxRecordBytes)
            fail(CoreErrorCode::ResourceRefused, "Legacy playlist evidence exceeds the record limit");
        Query held(db, R"(SELECT r.body FROM record r JOIN identity i USING(rid)
            WHERE i.public_id=?1)", textMember(evidence, "id"));
        if (held.next()) {
            if (!std::ranges::equal(held.bytes(0), body))
                fail(CoreErrorCode::WrongOwner, "Existing legacy playlist evidence differs from the reviewed cut");
            return;
        }
        if (pending.size() == CatalogueBatch::maxRecords || body.size() > CatalogueBatch::maxBytes - bytes) flush();
        bytes += body.size();
        pending.push_back(std::move(body));
    });
    if (nextOriginal()) fail(CoreErrorCode::WrongOwner, "Legacy cut is missing an adopted playlist row");
    flush();
    return count;
}

}

CoreResult<native::Json> prepareLegacyPair(const LegacyPreparation &command,
    const PrepareLegacyRecords &records, const LegacyPairFence &fence, const PortableStop &stop)
{
    return storeResult([&] {
        checkOperationId(command.operation);
        const auto destination = command.workspace / ("prepared-" + command.operation);
        if (command.unattended) checkUpgradeDestination(destination, command.home);
        else checkIsolatedDestination(destination, command.workspace / ".legacy-lineage.sqlite", false);
        const Descriptor parent(::open(command.workspace.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        const auto workspaceOwner = privateDirectory(parent.fd);
        if (::flock(parent.fd, LOCK_EX | LOCK_NB) != 0)
            fail(CoreErrorCode::Busy, "Legacy preparation workspace is busy");
        const auto leaf = destination.filename().string();
        const auto input = legacyInput(command, parent.fd, workspaceOwner);
        const auto seal = [&](const HistoryPath &path) {
            const auto lease = GenerationLease::acquire(path.corePath(), false);
            std::string digest;
            fence(path, [&](const std::string &value) { digest = value; });
            return digest;
        };
        const auto complete = [&](const HistoryPath &path, native::Json result) {
            const auto &corePath = path.corePath();
            const auto pair = fs::path(corePath.profilePaths().data) / "generations" / corePath.generationId().text();
            readThrough(pair / "core.sqlite", stop);
            readThrough(pair / "history.sqlite", stop);
            PairProtocol::verifyWritable(path, stop);
            const auto [core, history] = reopen(path, true);
            if (core.listener != native::getString(result, "listener") || core.listener != history.listener ||
                core.writerOrigin != native::getString(result, "core_origin") ||
                history.writerOrigin != native::getString(result, "history_origin"))
                fail(CoreErrorCode::WrongOwner, "The prepared pair differs from its receipt");
            const auto store = checkedResult(HistoryStore::open(path));
            const auto reopenedCore = checkedResult(CoreStore::open(path.corePath()));
            const auto &coreSql = PairProtocol::sql(reopenedCore);
            const auto &historySql = PairProtocol::sql(store);
            const auto count = [](const Database &db, const char *query) {
                return static_cast<std::int64_t>(pragma(db, query));
            };
            result["reopened_history"] = native::Json{
                {"listens", count(historySql, "SELECT count(*) FROM history_listen")},
                {"imported", count(historySql, "SELECT count(*) FROM history_evidence WHERE kind='org.muzaiten.legacy-import/1'")},
                {"play_events", count(historySql, "SELECT count(*) FROM history_runtime WHERE kind='play-event/1'")},
                {"radio_picks", count(historySql, "SELECT count(*) FROM history_runtime WHERE kind='org.muzaiten.radio-pick/1'")},
                {"queue_removals", count(historySql, "SELECT count(*) FROM history_runtime WHERE kind='org.muzaiten.queue-removal/1'")},
            };
            result["reopened_core"] = native::Json{
                {"recordings", count(coreSql, "SELECT count(*) FROM record WHERE kind='recording'")},
                {"files", count(coreSql, "SELECT count(*) FROM record WHERE kind='file'")},
                {"playlists", count(coreSql, "SELECT count(*) FROM playlist WHERE kind='playlist' AND retired=0")},
                {"queues", count(coreSql, "SELECT count(*) FROM ops_queue_doc WHERE retired=0")},
                {"occurrences", count(coreSql, "SELECT count(*) FROM occurrence WHERE current=1")},
                {"rating_contexts", count(coreSql, "SELECT count(*) FROM evidence WHERE kind='rating-context/1'")},
            };

            Query recordedSubjects(coreSql, "SELECT i.public_id FROM record r JOIN identity i USING(rid)"
                " WHERE r.kind='recording' ORDER BY r.rid LIMIT 24");
            std::vector<std::string> subjects;
            while (recordedSubjects.next()) subjects.emplace_back(recordedSubjects.text(0));
            native::Json reviews = native::Json::array();
            for (const auto &view : checkedResult(reopenedCore.personalViews(core.listener, subjects))) {
                native::Json row{
                    {"recording", view.subject},
                    {"cleared", view.active.state == PersonalState::Cleared},
                    {"conflict", view.ratings.conflict()},
                    {"heads", static_cast<std::int64_t>(view.ratings.heads.size())},
                };
                if (view.active.score) row["value"] = static_cast<int>(*view.active.score);
                const auto observations = checkedResult(reopenedCore.evidenceFor(view.subject,
                    "org.muzaiten.rating-reconstruction/1", 1));
                if (!observations.empty()) {
                    const auto held = decodeRecord(observations.front().body);
                    const auto *value = member(held, "value");
                    if (value) {
                        const auto original = textMember(*value, "path");
                        row["path"] = std::string(original);
                        if (const auto *score = get<std::uint64_t>(member(*value, "legacy_effective")))
                            row["legacy_effective"] = static_cast<std::int64_t>(*score);
                    }
                }
                reviews.push_back(std::move(row));
            }
            result["rating_sample"] = std::move(reviews);
            result["output"] = decodeNativePath(destination);
            result["ok"] = true;
            return result;
        };
        const bool reclaimed = reclaimFreshStage(parent.fd, command.workspace, leaf);
        if (reclaimed) sync(parent.fd);
        const Descriptor existing(::openat(parent.fd, leaf.c_str(),
            O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (existing.fd >= 0) {
            privateDirectory(existing.fd);
            const auto raw = readPrivateFileAt(existing.fd, legacyReceiptName, 1024 * 1024,
                CoreErrorCode::WrongOwner, "Invalid legacy preparation receipt");
            if (!raw) fail(CoreErrorCode::WrongOwner, "Legacy preparation destination is occupied");
            auto saved = legacyReceipt(*raw);
            if (native::getString(saved, "schema") != "muzaiten-legacy-preparation/2" ||
                native::getObjectOrEmpty(saved, "input") != input)
                fail(CoreErrorCode::WrongOwner, "Legacy preparation destination belongs to another cut or operation");
            const auto generation = checkedResult(GenerationId::parse(native::getString(saved, "generation")));
            const auto path = checkedResult(HistoryPath::checked(profileAt(destination), generation));
            auto result = complete(path, saved);
            result["replayed"] = true;
            result["reviewable"] = native::getString(saved, "prior_selector") == "legacy" &&
                seal(path) == native::getString(saved, "pair_seal");
            result["preparation_digest"] = legacyDigest(*raw);
            if (!reclaimed) sync(parent.fd);
            return result;
        }
        if (errno != ENOENT) fail(CoreErrorCode::UnsafePath, "Legacy preparation destination is unsafe");

        auto converted = records();
        checkCancelled(stop);
        const auto generation = GenerationId::mint();
        OwnedFreshStage staging(parent.fd, command.workspace, leaf, generation, command.operation);
        const auto &root = staging.path();
        const auto path = checkedResult(HistoryPath::forFreshStaging(profileAt(root), generation));
        if (command.progress)
            converted.stage->onAdmitted = [&](std::uint64_t done, std::uint64_t total) {
                command.progress(LegacyStep::Write, done, total);
            };
        PairProtocol::restoreFresh(path, *converted.stage, {converted.listener, converted.origin}, stop);
        converted.stage.reset();
        PairProtocol::carryLegacyFiles(path, converted.enabledRoots, stop);
        if (command.progress) command.progress(LegacyStep::Verify, 0, 0);
        const auto [core, history] = reopen(path, false);
        native::Json receipt{
            {"schema", "muzaiten-legacy-preparation/2"},
            {"input", input},
            {"delivery_continuity", true},
            {"generation", generation.text()},
            {"listener", converted.listener},
            {"source_origin", converted.origin},
            {"core_origin", core.writerOrigin},
            {"history_origin", history.writerOrigin},
            {"preview", converted.preview.is_object() ? converted.preview : native::Json::object()},
            {"replayed", false},
        };
        auto result = complete(path, receipt);
        const auto selected = readOptionalSelected(command.home);
        const auto generationDir = root / "data" / "generations" / generation.text();
        const Descriptor preparedDir(::open(generationDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        receipt["generation_identity"] = directoryIdentity(preparedDir.fd, privateDirectory(preparedDir.fd));
        receipt["prior_selector"] = selected ? selected->generation.text() : std::string("legacy");
        receipt["pair_seal"] = seal(path);
        {
            const auto verifyCore = checkedResult(CoreStore::open(path.corePath()));
            const auto verifyHistory = checkedResult(HistoryStore::open(path));
            staging.recordStagedCut(readStagedStoreCut(verifyCore, verifyHistory));
        }
        const auto raw = legacyJson(receipt);
        for (const auto *key : {"generation_identity", "prior_selector", "pair_seal"}) result[key] = receipt[key];
        result["reviewable"] = !selected;
        result["preparation_digest"] = legacyDigest(bytesOf(raw));
        const Descriptor directory(::open(root.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        privateDirectory(directory.fd);
        writePrivateFileAt(directory.fd, legacyReceiptTempName,
            {reinterpret_cast<const std::uint8_t *>(raw.data()), raw.size()},
            "Cannot write legacy preparation receipt");
        if (::renameat2(directory.fd, legacyReceiptTempName, directory.fd, legacyReceiptName, RENAME_NOREPLACE) != 0)
            ioFailure("Cannot publish legacy preparation receipt");
        sync(directory.fd);
        for (const auto *sub : {"state", "cache", "config"})
            createPrivateDirectories(root / sub);
        syncTree(root, stop);
        checkCancelled(stop);
        if (::renameat2(parent.fd, root.filename().c_str(), parent.fd, leaf.c_str(), RENAME_NOREPLACE) != 0)
            ioFailure("Cannot publish prepared legacy profile");
        staging.markPublished();
        sync(parent.fd);
        staging.clearOwner(true);
        return result;
    });
}

CoreResult<native::Json> selectLegacyPair(const LegacyPreparation &command, LegacyCutover action,
    const std::string &digest, const fs::path &publicationScratch, const LegacyPairFence &fence, const LegacyRecheck &recheck,
    const PrepareLegacyRuntime &initializeRuntime, const PrepareLegacyRuntime &retainPlayback,
    const ReadLegacyPlaylistMatches &playlistMatches, const PortableStop &stop)
{
    return storeResult([&] {
        checkOperationId(command.operation);
        const Descriptor workspace(::open(command.workspace.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        const auto input = legacyInput(command, workspace.fd, privateDirectory(workspace.fd));
        if (::flock(workspace.fd, LOCK_EX | LOCK_NB) != 0)
            fail(CoreErrorCode::Busy, "Legacy preparation workspace is busy");
        const auto output = command.workspace / ("prepared-" + command.operation);
        const Descriptor prepared(::open(output.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        privateDirectory(prepared.fd);
        const auto reviewed = readPrivateFileAt(prepared.fd, legacyReceiptName, 1024 * 1024,
            CoreErrorCode::WrongOwner, "Invalid legacy preparation receipt");
        if (!reviewed || legacyDigest(*reviewed) != digest)
            fail(CoreErrorCode::StaleRevision, "Preparation differs from the reviewed digest");
        const auto receipt = legacyReceipt(*reviewed);
        if (native::getString(native::getObjectOrEmpty(receipt, "input"), "source_identity") != command.sourceIdentity)
            fail(CoreErrorCode::WrongOwner,
                "The original databases were moved, copied or replaced since this preparation was made");
        if (native::getString(receipt, "schema") != "muzaiten-legacy-preparation/2" ||
            native::getObjectOrEmpty(receipt, "input") != input ||
            native::getString(receipt, "prior_selector") != "legacy")
            fail(CoreErrorCode::WrongOwner, "Preparation belongs to another cut or prior selection");
        const auto generation = checkedResult(GenerationId::parse(native::getString(receipt, "generation")));
        const auto target = checkedResult(HistoryPath::checked(command.home, generation));
        const auto directory = checkedResult(HistoryPath::selectedFile(command.home)).parent_path();
        if (action == LegacyCutover::Confirm) {
            createPrivateDirectories(directory);
            const Descriptor data(::open(directory.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (data.fd < 0) ioFailure("Cannot open the legacy data directory");
            sync(data.fd);
        }
        const Descriptor parent(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        const auto homeStat = privateDirectory(parent.fd);
        const Descriptor scratch(::open(publicationScratch.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (privateDirectory(scratch.fd).st_dev != homeStat.st_dev)
            fail(CoreErrorCode::WrongOwner, "Legacy publication scratch uses a different filesystem");
        if (::flock(parent.fd, LOCK_EX | LOCK_NB) != 0)
            fail(CoreErrorCode::Busy, "Store generations are busy");
        if (entryExists(parent.fd, stageOwnerName) || entryExists(parent.fd, stageOwnerTempName) ||
            entryExists(parent.fd, selectedTempName))
            fail(CoreErrorCode::Busy, "Finish the pending checkpoint selection operation first");

        const auto adoption = readAdoption(parent.fd);
        if (adoption && !std::ranges::equal(*adoption, *reviewed))
            fail(CoreErrorCode::WrongOwner, "This installation already has another legacy adoption");
        const auto selected = readOptionalSelected(command.home);
        const auto selection = encodeRecord(selectedGenerationValue(generation.text(), command.operation));
        const auto rollback = readPrivateFileAt(parent.fd, legacyRollbackName, 4096,
            CoreErrorCode::WrongOwner, "Invalid legacy rollback receipt");
        if ((selected && (!adoption || selected->generation.text() != generation.text() ||
                selected->operation != command.operation || !selected->priorGeneration.empty())) ||
            (rollback && (!adoption || selected || *rollback != selection)))
            fail(CoreErrorCode::StaleRevision, "The current selector differs from the reviewed legacy adoption");
        if (action == LegacyCutover::RecoverMatches && !(adoption && selected && !rollback))
            fail(CoreErrorCode::WrongOwner, "Playlist match recovery requires the active reviewed legacy adoption");
        if (action != LegacyCutover::Confirm && (!adoption || (!selected && !rollback)))
            fail(CoreErrorCode::Rejected, "Complete the original legacy confirmation first");

        const auto generationDir = directory / generation.text();
        const bool moved = entryExists(parent.fd, generation.text().c_str());
        if (moved && !adoption) fail(CoreErrorCode::WrongOwner, "Legacy generation destination is occupied");
        const auto original = output / "data" / "generations";
        const auto currentPath = moved ? target : checkedResult(HistoryPath::checked(profileAt(output), generation));
        const Descriptor held(::open((moved ? generationDir : original / generation.text()).c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        const auto heldStat = privateDirectory(held.fd);
        if (!directoryIdentityMatches(held.fd, heldStat, native::getString(receipt, "generation_identity")) ||
            homeStat.st_dev != heldStat.st_dev)
            fail(CoreErrorCode::WrongOwner, "Prepared generation changed or uses a different filesystem");
        const auto owner = GenerationLease::acquire(currentPath.corePath(), false);
        owner->publishReaders();
        const bool enrichMatches = action == LegacyCutover::RecoverMatches;
        const auto checkOwners = [&](const CoreInstallation &core, const HistoryInstallation &history) {
            if (core.listener != native::getString(receipt, "listener") ||
                core.writerOrigin != native::getString(receipt, "core_origin") ||
                history.writerOrigin != native::getString(receipt, "history_origin"))
                fail(CoreErrorCode::WrongOwner, "Prepared pair identities differ from the receipt");
        };
        if (!enrichMatches) {
            const auto [core, history] = reopen(currentPath, false);
            checkOwners(core, history);
        }

        const bool initial = !selected && !rollback;
        const bool publish = (initial && action == LegacyCutover::Confirm) ||
            (rollback && action == LegacyCutover::Resume);
        const bool revert = selected && action == LegacyCutover::Rollback;
        const bool replayed = !publish && !revert;
        if (action != LegacyCutover::Rollback) {
            struct stat receiptInfo{};
            if (::fstatat(held.fd, activationReceiptName, &receiptInfo, AT_SYMLINK_NOFOLLOW) == 0)
                fail(CoreErrorCode::RecoveryRequired,
                    "The adopted legacy generation carries an unexpected activation receipt");
            if (errno != ENOENT)
                fail(errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
                    "Cannot inspect activation receipt in adopted legacy generation");
        }
        std::size_t addedMatches = 0;
        const auto runtime = profileAt(generationDir / "bridge-runtime");
        const bool deliveryContinuity = native::getBool(receipt, "delivery_continuity", false);
        const auto validateRuntimeProfile = [&](bool requireDeliveryLedger) {
            try {
                const auto checked = StoreGeneration::bridgeRuntimeProfile(
                    command.home, generation.text());
                for (const auto &path : {checked.root, checked.data, checked.state, checked.cache, checked.config}) {
                    if (StorePaths::resolvedPath(path) != StorePaths::absolute(path))
                        fail(CoreErrorCode::UnsafePath, "Bridge runtime uses an aliased directory");
                }
                if (deliveryContinuity) {
                    validateLegacyDeliveryLedger(checked, publicationScratch, command.sourceIdentity,
                        requireDeliveryLedger, stop);
                }
            } catch (const StorePaths::Refusal &failure) {
                fail(CoreErrorCode::UnsafePath, failure.what());
            }
        };
        const std::string previewMediaDigest = native::getString(native::getObjectOrEmpty(receipt, "preview"), "media_witness_digest");
        if (!replayed) {
            if (initial) {
                checkPreparedFootprint(held.fd, moved);
                validateRuntimeProfile(false);
            }
            const auto targetOwner = moved ? owner : GenerationLease::acquire(target.corePath(), true);
            fence(currentPath, [&](const std::string &actual) {
                if (initial && actual != native::getString(receipt, "pair_seal"))
                    fail(CoreErrorCode::StaleRevision, "Prepared Core or History changed after review");
                checkCancelled(stop);
                recheck(publish ? previewMediaDigest : std::string());
                if (!adoption) publishLegacyFile(parent.fd, scratch.fd, legacyAdoptionName, *reviewed, stop);
                if (!moved) {
                    const Descriptor from(::open(original.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
                    privateDirectory(from.fd);
                    if (::renameat2(from.fd, generation.text().c_str(), parent.fd,
                            generation.text().c_str(), RENAME_NOREPLACE) != 0)
                        ioFailure("Cannot move the prepared pair into this installation");
                    sync(from.fd);
                    sync(parent.fd);
                }
                if (initial) {
                    for (const auto &path : {runtime.root, runtime.data, runtime.state, runtime.cache, runtime.config}) {
                        const auto native = StorePaths::absolute(path);
                        if (StorePaths::resolvedPath(path) != native)
                            fail(CoreErrorCode::UnsafePath, "Bridge runtime uses an aliased directory");
                        createPrivateDirectories(native);
                        const Descriptor fd(::open(native.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
                        privateDirectory(fd.fd);
                        sync(fd.fd);
                    }
                    initializeRuntime(runtime);
                    retainPlayback(runtime);
                    validateRuntimeProfile(true);
                    syncTree(StorePaths::absolute(runtime.root), stop);
                    sync(held.fd);
                } else if (publish) {
                    validateRuntimeProfile(true);
                    retainPlayback(runtime);
                }
                checkCancelled(stop);
                recheck(publish ? previewMediaDigest : std::string());
                if (initial) {
                    publishLegacyFile(parent.fd, scratch.fd, selectedName, selection, stop);
                } else {
                    if (::renameat2(parent.fd, revert ? selectedName : legacyRollbackName, parent.fd,
                             revert ? legacyRollbackName : selectedName, RENAME_NOREPLACE) != 0)
                        ioFailure("Cannot change the legacy generation selector");
                    sync(parent.fd);
                }
            });
        } else if (enrichMatches) {
            addedMatches = PairProtocol::enrichLegacyPlaylistMatches(currentPath, owner, checkOwners, [&](const Database &db) {
                const auto added = admitLegacyPlaylistMatches(db, command, receipt, playlistMatches, stop);
                recheck({});
                return added;
            }, stop);
            sync(parent.fd);
        } else {
            if (selected && (action == LegacyCutover::Confirm || action == LegacyCutover::Resume)) {
                validateRuntimeProfile(true);
                recheck({});
                retainPlayback(runtime);
            }
            sync(parent.fd);
        }
        const bool active = (selected && !revert) || publish;
        bool settled = false;
        try {
            // Match recovery does not keep the sign-ins that settling needs.
            if (active)
                settled = enrichMatches
                    ? StoreGeneration::legacyAdoption(command.home) == StoreGeneration::LegacyAdoption::Settled
                    : StoreGeneration::settleLegacyAdoption(command.home);
        } catch (const StorePaths::Refusal &failure) {
            // The selection stands. The next start tries again.
            native::logWarn("Cannot settle the adopted library: " + std::string(failure.what()) + " (" + failure.path + ")");
        }
        return native::Json{
            {"ok", true},
            {"generation", native::getValue(receipt, "generation")},
            {"replayed", replayed},
            {"playlist_match_evidence_added", static_cast<std::int64_t>(addedMatches)},
            {"prior_selector", "legacy"},
            {"selected", active ? native::getValue(receipt, "generation") : native::Json("legacy")},
            {"settled", settled},
            {"delivery", deliveryContinuity ? "local-ledger" : "dormant"},
            {"retained_edits", "Edits to the adopted pair remain in its explicit generation."},
        };
    });
}

CoreResult<void> withdrawLegacyPair(const LegacyPreparation &command, const std::string &generation,
    const LegacyPairFence &fence, const std::function<bool()> &runtimeUnused)
{
    return storeResult([&] {
        const auto require = [](bool proven, const char *found) {
            if (!proven) fail(CoreErrorCode::RecoveryRequired, found);
        };
        const Descriptor workspace(::open(command.workspace.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        const auto workspaceStat = privateDirectory(workspace.fd);
        const auto directory = checkedResult(HistoryPath::selectedFile(command.home)).parent_path();
        const Descriptor parent(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        privateDirectory(parent.fd);
        for (const auto fd : {workspace.fd, parent.fd})
            if (::flock(fd, LOCK_EX | LOCK_NB) != 0) fail(CoreErrorCode::Busy, "Store generations are busy");
        for (const auto *name : {selectedName, legacyRollbackName, legacySettledName, stageOwnerName, selectedTempName})
            require(!entryExists(parent.fd, name), "The library has been selected before");

        const auto raw = readAdoption(parent.fd);
        const auto receipt = raw ? legacyReceipt(*raw) : native::Json::object();
        const auto input = native::getObjectOrEmpty(receipt, "input");
        require(native::getString(receipt, "schema") == "muzaiten-legacy-preparation/2" &&
            native::getString(receipt, "generation") == generation && native::getString(receipt, "prior_selector") == "legacy" &&
            native::getString(input, "operation") == command.operation && native::getBool(input, "unattended", false) &&
            native::getString(input, "home") == command.home.installationPath() &&
            directoryIdentityMatches(workspace.fd, workspaceStat, native::getString(input, "workspace_identity")),
            "The adoption receipt belongs to another operation");
        const auto id = checkedResult(GenerationId::parse(generation));
        std::shared_ptr<GenerationLease> owner;
        if (entryExists(parent.fd, generation.c_str())) {
            const Descriptor held(::openat(parent.fd, generation.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            require(directoryIdentityMatches(held.fd, privateDirectory(held.fd),
                native::getString(receipt, "generation_identity")), "Another library took the place of the prepared one");
            require(!entryExists(held.fd, activationReceiptName), "The library carries an activation receipt");
            const auto target = checkedResult(HistoryPath::checked(command.home, id));
            owner = GenerationLease::acquire(target.corePath(), false);
            fence(target, [&](const std::string &actual) {
                require(actual == native::getString(receipt, "pair_seal"), "The library has changed since it was prepared");
                require(runtimeUnused(), "The library has been opened since it was prepared");
                if (::renameat2(parent.fd, generation.c_str(), workspace.fd, ("discarded-" + generation).c_str(),
                        RENAME_NOREPLACE) != 0)
                    ioFailure("Cannot take the prepared pair back");
                sync(workspace.fd);
                sync(parent.fd);
            });
        }
        if (::unlinkat(parent.fd, legacyAdoptionName, 0) != 0) ioFailure("Cannot take the adoption receipt back");
        sync(parent.fd);
        (void)::unlinkat(parent.fd, (generation + ".lock").c_str(), 0);
    });
}

CoreResult<void> discardLegacyPreparation(const LegacyPreparation &command)
{
    return storeResult([&] {
        const Descriptor workspace(::open(command.workspace.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        privateDirectory(workspace.fd);
        const auto generations = checkedResult(HistoryPath::selectedFile(command.home)).parent_path();
        const Descriptor parent(::open(generations.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (parent.fd < 0 && errno != ENOENT) ioFailure("Cannot open the store generations");
        for (const auto fd : {workspace.fd, parent.fd})
            if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) fail(CoreErrorCode::Busy, "Store generations are busy");
        const auto adoption = parent.fd >= 0 ? readAdoption(parent.fd) : std::nullopt;
        const auto adopted = adoption ? native::getString(legacyReceipt(*adoption), "generation") : std::string();
        const auto selected = parent.fd >= 0 ? readOptionalSelected(command.home) : std::nullopt;

        const auto target = "prepared-" + command.operation;
        const auto removed = [&](const FreshStageOwnerSlot &slot) {
            const auto record = storeResult([&] {
                return decodeFreshStageOwner(readPrivateFileAt(workspace.fd, slot.ownerName.c_str(), 4096,
                    CoreErrorCode::UnsafePath, "Invalid restore staging ownership file").value());
            });
            if (!record || record->target != target || record->generation == adopted
                || (selected && selected->generation.text() == record->generation)) return false;
            const Descriptor stage(::openat(workspace.fd, record->stage.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            struct stat info{};
            if (stage.fd >= 0 && record->ino && ::fstat(stage.fd, &info) == 0 && info.st_ino == record->ino)
                return fs::remove_all(command.workspace / record->stage) > 0;
            // The record precedes its directory and holds the inode once that exists.
            return ::unlinkat(workspace.fd, record->stage.c_str(), AT_REMOVEDIR) == 0 || errno == ENOENT;
        };
        for (const auto &slot : {primaryFreshStageOwnerSlot(), scopedFreshStageOwnerSlot(target)}) {
            if (!entryExists(workspace.fd, slot.ownerName.c_str())) continue;
            // An unproven stage and its record stay, under a name that no preparation reads.
            if (!removed(slot) && ::renameat2(workspace.fd, slot.ownerName.c_str(), workspace.fd,
                    (slot.ownerName + ".unproven-" + GenerationId::mint().text()).c_str(), RENAME_NOREPLACE) != 0)
                ioFailure("Cannot set an unproven staging record aside");
            clearFreshStageOwner(workspace.fd, slot, true);
        }
    });
}

CoreResult<native::Json> readLegacyFacts(const HistoryPath &path, std::string_view after)
{
    return storeResult([&] {
        const auto core = checkedResult(CoreStore::open(path.corePath()));
        const auto installation = checkedResult(core.installation());
        Query rows(PairProtocol::sql(core), R"(SELECT i.public_id,r.body FROM evidence e
            JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
            JOIN identity subject ON subject.rid=e.subject_rid
            JOIN principal_trust trust ON trust.origin_rid=e.origin_rid
            WHERE subject.public_id=?1 AND e.kind IN (?2,?3) AND trust.basis='predecessor' AND i.public_id>?4
            ORDER BY i.public_id LIMIT 101)", installation.listener, legacyAlbumRatingKind, legacyPlaycountKind, after);
        native::Json facts = native::Json::array();
        std::set<std::pair<std::string, std::string>> albumKeys;
        std::string next;
        while (rows.next()) {
            if (facts.size() == 100) break;
            next = std::string(rows.text(0));
            const auto twin = dumpTwinRecord(rows.bytes(1));
            const auto parsedFact = native::parseJson(twin);
            const auto fact = (parsedFact && parsedFact->is_object())
                ? *parsedFact
                : native::Json::object();
            if (native::getString(fact, "kind") == legacyAlbumRatingKind) {
                const auto key = native::getObjectOrEmpty(fact, "value");
                albumKeys.emplace(native::getString(key, "album_artist"), native::getString(key, "album"));
            }
            facts.push_back(fact);
        }
        native::Json editionCandidates = native::Json::array();
        if (!albumKeys.empty()) {
            auto listed = core.visitBridgedLocalFiles([&](auto file, auto, auto recording, const Value &columns) {
                if (editionCandidates.size() >= 100) return;
                const std::string artist(textMember(columns, "album_artist_name"));
                const std::string title(textMember(columns, "album_title"));
                if (!albumKeys.contains({artist, title})) return;
                editionCandidates.push_back(native::Json{
                    {"album_artist", artist},
                    {"album", title},
                    {"file", std::string(file)},
                    {"path", std::string(textMember(columns, "path"))},
                    {"recording", std::string(recording)},
                    {"stated_release", std::string(textMember(columns, "musicbrainz_release_id"))},
                });
            });
            if (!listed) throw Failure{std::move(listed.error())};
        }
        if (facts.size() < 100) next.clear();
        return native::Json{
            {"ok", true},
            {"facts", std::move(facts)},
            {"edition_candidates", std::move(editionCandidates)},
            {"next", std::move(next)},
        };
    });
}

CoreResult<CheckpointRestoreOutcome> restoreCheckpoint(const RestoreCheckpoint &command,
    CheckpointLimits limits, const std::function<bool()> &cancelled, FreshRestoreProgress progress)
{
    return storeResult([&] {
        try {
            return restore(command, limits, cancelled, progress);
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access the checkpoint restore profile");
        } catch (const std::bad_alloc &) {
            fail(CoreErrorCode::ResourceRefused, "Checkpoint restore exceeds its memory limit");
        }
    });
}

bool isUnpublishedInstallation(const AppPaths::Profile &profile, std::string_view entry)
{
    return storeResult([&] {
        const Descriptor generationsFd(::open((StorePaths::absolute(profile.data) / "generations").c_str(),
            O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (generationsFd.fd < 0) return false;
        const auto raw = readPrivateFileAt(generationsFd.fd, stageOwnerName, 4096, CoreErrorCode::UnsafePath,
            "Invalid activation staging ownership file");
        if (!raw) return false;
        const auto owner = decodeUsedStageOwner(*raw);
        if (!owner.priorGeneration.empty()) return false;
        if (entry == usedStageName(owner.stage) || entry == reclaimStageName(owner.stage)) return true;
        // The staged pointer is durable before the directory gets its final name.
        // Publishing renames it away, and a reclaim removes the directory first.
        return entry == owner.stage && hasMatchingStagedPointer(generationsFd.fd, owner);
    }).value_or(false);
}

CoreResult<GenerationId> createNewInstallation(const AppPaths::Profile &profile, ActivationProgress progress)
{
    return storeResult([&] {
        try {
            return createInstallation(profile, progress);
        } catch (const StorePaths::Refusal &error) {
            fail(CoreErrorCode::UnsafePath, std::string(error.what()) + " (" + error.path + ")");
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access the new library");
        }
    });
}

CoreResult<CheckpointRestorePreview> previewCheckpointRestore(const PreviewCheckpointRestore &command,
    CheckpointLimits limits, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        try {
            return preview(command, limits, cancelled);
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access the checkpoint preview profile");
        } catch (const std::bad_alloc &) {
            fail(CoreErrorCode::ResourceRefused, "Checkpoint preview exceeds its memory limit");
        }
    });
}

CoreResult<CheckpointActivationOutcome> activateCheckpointRestore(const ActivateCheckpointRestore &command,
    CheckpointLimits limits, const std::function<bool()> &cancelled, ActivationProgress progress)
{
    return storeResult([&] {
        try {
            return activate(command, limits, cancelled, progress);
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access the checkpoint activation profile");
        } catch (const std::bad_alloc &) {
            fail(CoreErrorCode::ResourceRefused, "Checkpoint activation exceeds its memory limit");
        }
    });
}

}
