#include "domain/CheckpointSurvivor.h"

#include "app/StorePathChecks.h"
#include "domain/CheckpointGenreSettings.h"
#include "domain/CheckpointInventory.h"
#include "domain/CoreGraph.h"
#include "domain/CorePlaylists.h"
#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/HistoryCountSchema.h"
#include "domain/HistorySchema.h"
#include "domain/PairSchema.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <map>
#include <poll.h>
#include <set>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <tuple>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
using enum RecordKind;
namespace fs = std::filesystem;

constexpr std::size_t maxWitnessBytes = 512;
constexpr std::size_t maxChangedFieldNames = 8;
constexpr std::size_t maxMalformedPendingExamples = 8;
constexpr auto trustKind = "org.muzaiten.recovery-trust/1";
constexpr auto archiveKind = checkpointArchiveRowKind;
constexpr auto archiveManifestKind = checkpointArchiveManifestKind;
constexpr auto historicalSectionKind = checkpointHistoricalSectionKind;
constexpr auto inertExtKind = checkpointInertExtensionKind;
constexpr auto occurrenceKind = "org.muzaiten.recovery-listen-occurrence/1";
constexpr auto passageKind = "org.muzaiten.recovery-portable-passage/1";
constexpr auto proposalKind = "org.muzaiten.recovery-portable-order-proposal/1";
constexpr auto queueKey = "org.muzaiten.recovery-queue.v1";
constexpr std::string_view eventPrefix = "org.muzaiten.recovery-event-";

class Descriptor {
public:
    Descriptor() = default;
    explicit Descriptor(int handle) : fd(handle) {}
    ~Descriptor()
    {
        if (fd >= 0) ::close(fd);
    }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    Descriptor(Descriptor &&other) noexcept : fd(other.fd) { other.fd = -1; }
    Descriptor &operator=(Descriptor &&other) noexcept
    {
        if (this != &other) {
            if (fd >= 0) ::close(fd);
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }

    int fd = -1;
};

[[noreturn]] void ioFailure(std::string_view operation)
{
    const int code = errno;
    fail(code == ENOSPC || code == EDQUOT || code == EFBIG ? CoreErrorCode::ResourceRefused : CoreErrorCode::Storage,
        std::string(operation));
}

void checkStop(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Survivor inspection cancelled");
}

void checkLimits(const CheckpointLimits &limits, const InspectSurvivor &request)
{
    const CheckpointLimits maximum;
    if (limits.pinnedTime < std::chrono::milliseconds::zero() || limits.pinnedTime > maximum.pinnedTime
        || limits.walGrowthBytes > maximum.walGrowthBytes || limits.scratchBytes > maximum.scratchBytes
        || limits.decodedBytes > maximum.decodedBytes || limits.serializedBytes > maximum.serializedBytes
        || limits.verifierBytes > maximum.verifierBytes)
        fail(CoreErrorCode::ResourceRefused, "Survivor inspection limit exceeds the isolated caller budget");
    if (limits.scratchBytes < 64 * 1024)
        fail(CoreErrorCode::ResourceRefused, "Survivor inspection scratch limit is too small");
    if (request.maxReportedChanges > maxSurvivorReportedChanges
        || request.maxPendingPairEvents > maxSurvivorPendingPairEvents
        || request.maxPendingListensPerEvent > maxSurvivorPendingListensPerEvent)
        fail(CoreErrorCode::ResourceRefused, "Survivor inspection output cap exceeds its maximum");
}

bool overlaps(const fs::path &a, const fs::path &b)
{
    return StorePaths::within(a, b) || StorePaths::within(b, a);
}

fs::path requirePrivateDirectory(const fs::path &path, std::string_view label)
{
    struct stat info {};
    if (!path.is_absolute() || ::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)
        || info.st_uid != geteuid() || (info.st_mode & 0077) != 0 || fs::canonical(path) != path)
        fail(CoreErrorCode::UnsafePath, std::string(label) + " must be an absolute, canonical, private directory");
    return path;
}

std::optional<struct stat> inspectPrivateRegular(const fs::path &path, std::string_view label)
{
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return std::nullopt;
        if (errno == ELOOP) fail(CoreErrorCode::UnsafePath, std::string(label) + " uses a symbolic link");
        ioFailure("Cannot inspect survivor file");
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077) != 0 || info.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, std::string(label) + " must be a private regular file with one link");
    return info;
}

void checkNotOrdinaryProfile(const fs::path &path)
{
    const auto xdg = AppPaths::xdgProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &entry : {xdg.data, xdg.state, xdg.cache, xdg.config,
             ordinary.data, ordinary.state, ordinary.cache}) {
        if (entry.isEmpty()) continue;
        const auto target = StorePaths::resolvedPath(entry);
        if (overlaps(path, target))
            fail(CoreErrorCode::UnsafePath, "Survivor path overlaps the ordinary profile");
    }
}

struct StatStamp {
    bool present = false;
    dev_t device = 0;
    ino_t inode = 0;
    off_t size = 0;
    std::int64_t mtimeSec = 0;
    std::int64_t mtimeNsec = 0;
    std::int64_t ctimeSec = 0;
    std::int64_t ctimeNsec = 0;

    bool operator==(const StatStamp &) const = default;
};

StatStamp statStamp(const fs::path &path, bool allowDir = false)
{
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return {};
        if (errno == ELOOP) fail(CoreErrorCode::UnsafePath, "Survivor path uses a symbolic link");
        ioFailure("Cannot inspect survivor footprint");
    }
    if (allowDir) {
        if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077) != 0)
            fail(CoreErrorCode::UnsafePath, "Survivor directory is not private");
    } else {
        if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077) != 0 || info.st_nlink != 1)
            fail(CoreErrorCode::UnsafePath, "Survivor sidecar is not a private regular file");
    }
    return {true, info.st_dev, info.st_ino, info.st_size,
        static_cast<std::int64_t>(info.st_mtim.tv_sec), static_cast<std::int64_t>(info.st_mtim.tv_nsec),
        static_cast<std::int64_t>(info.st_ctim.tv_sec), static_cast<std::int64_t>(info.st_ctim.tv_nsec)};
}

struct SourceFootprint {
    StatStamp directory;
    StatStamp db;
    StatStamp wal;
    StatStamp shm;
    StatStamp journal;
    StatStamp witness;

    bool operator==(const SourceFootprint &) const = default;
};

std::vector<Descriptor> acquireExistingLeases(const std::vector<fs::path> &leaseCandidates)
{
    struct CandidateLease {
        Descriptor fd;
        struct stat info {};
        std::vector<fs::path> paths;
    };
    std::vector<CandidateLease> uniqueLeases;
    std::map<std::pair<dev_t, ino_t>, std::size_t> byInode;

    // Open and validate every existing candidate first, deduplicating by opened
    // device/inode so aliased paths to the same private lock file are flocked once.
    for (const auto &lockPath : leaseCandidates) {
        Descriptor fd(::open(lockPath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
        if (fd.fd < 0) {
            if (errno == ENOENT) continue;
            if (errno == ELOOP) fail(CoreErrorCode::UnsafePath, "Survivor lease file is a symbolic link");
            ioFailure("Cannot open survivor lease file");
        }
        struct stat info {};
        if (::fstat(fd.fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
            || (info.st_mode & 0077) != 0 || info.st_nlink != 1)
            fail(CoreErrorCode::UnsafePath, "Unsafe survivor lease file");
        const std::pair<dev_t, ino_t> key{info.st_dev, info.st_ino};
        if (const auto it = byInode.find(key); it != byInode.end()) {
            uniqueLeases[it->second].paths.push_back(lockPath);
            continue;
        }
        byInode.emplace(key, uniqueLeases.size());
        uniqueLeases.push_back({std::move(fd), info, {lockPath}});
    }

    std::vector<Descriptor> held;
    held.reserve(uniqueLeases.size());
    for (auto &candidate : uniqueLeases) {
        int status = 0;
        do {
            status = ::flock(candidate.fd.fd, LOCK_EX | LOCK_NB);
        } while (status != 0 && errno == EINTR);
        if (status != 0) {
            if (errno == EWOULDBLOCK || errno == EAGAIN)
                fail(CoreErrorCode::Busy, "Surviving store has an active writer; close it before inspecting");
            ioFailure("Cannot check survivor writer lease");
        }
        for (const auto &lockPath : candidate.paths) {
            struct stat named {};
            if (::lstat(lockPath.c_str(), &named) != 0
                || named.st_dev != candidate.info.st_dev || named.st_ino != candidate.info.st_ino)
                fail(CoreErrorCode::UnsafePath, "Survivor lease file was replaced during inspection");
        }
        held.push_back(std::move(candidate.fd));
    }
    return held;
}

std::uint32_t readBe32(const std::uint8_t *data)
{
    return (std::uint32_t(data[0]) << 24) | (std::uint32_t(data[1]) << 16)
        | (std::uint32_t(data[2]) << 8) | std::uint32_t(data[3]);
}

std::uint32_t readLe32(const std::uint8_t *data)
{
    return std::uint32_t(data[0]) | (std::uint32_t(data[1]) << 8)
        | (std::uint32_t(data[2]) << 16) | (std::uint32_t(data[3]) << 24);
}

struct CheckedHeader {
    SurvivorStoreKind store;
    unsigned version;
};

struct RawWitnessFile {
    bool present = false;
    bool oversized = false;
    QByteArray bytes;
};

class WorkDirGuard {
public:
    explicit WorkDirGuard(fs::path directory) : path(std::move(directory)) {}
    ~WorkDirGuard()
    {
        if (path.empty()) return;
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    WorkDirGuard(const WorkDirGuard &) = delete;
    WorkDirGuard &operator=(const WorkDirGuard &) = delete;

    fs::path path;
};

fs::path defaultDiskBackedScratchBase(const fs::path &survivorDir, const fs::path &checkpointDir)
{
    const auto tryCandidate = [&](const fs::path &base, bool createParent) -> std::optional<fs::path> {
        if (!base.is_absolute()) return std::nullopt;
        if (createParent) {
            if (::mkdir(base.c_str(), 0700) != 0 && errno != EEXIST) return std::nullopt;
        }
        struct stat parentInfo {};
        if (::lstat(base.c_str(), &parentInfo) != 0 || !S_ISDIR(parentInfo.st_mode))
            return std::nullopt;
        const auto scratchDir = base / "muzaiten-survivor-scratch";
        if (::mkdir(scratchDir.c_str(), 0700) != 0 && errno != EEXIST) return std::nullopt;
        struct stat info {};
        if (::lstat(scratchDir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)
            || info.st_uid != geteuid() || (info.st_mode & 0077) != 0)
            return std::nullopt;
        std::error_code ec;
        const auto canonical = fs::canonical(scratchDir, ec);
        if (ec || canonical != scratchDir) return std::nullopt;
        if (overlaps(canonical, survivorDir) || overlaps(canonical, checkpointDir)) return std::nullopt;
        return canonical;
    };

    if (const auto xdgCache = qEnvironmentVariable("XDG_CACHE_HOME"); !xdgCache.isEmpty()) {
        if (const auto chosen = tryCandidate(fs::path(QFile::encodeName(xdgCache).constData()), true))
            return *chosen;
    }
    if (const auto home = qEnvironmentVariable("HOME"); !home.isEmpty()) {
        if (const auto chosen = tryCandidate(fs::path(QFile::encodeName(home).constData()) / ".cache", true))
            return *chosen;
    }
    const auto fallback = fs::path(QFile::encodeName(QDir::tempPath()).constData());
    if (const auto chosen = tryCandidate(fallback, false)) return *chosen;
    fail(CoreErrorCode::UnsafePath, "Cannot resolve a private scratch directory; pass --scratch explicitly");
}

std::string randomHexSuffix()
{
    std::array<std::uint8_t, 16> raw {};
    std::size_t filled = 0;
    while (filled < raw.size()) {
        const auto count = ::getrandom(raw.data() + filled, raw.size() - filled, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ioFailure("Cannot generate private working directory name");
        filled += static_cast<std::size_t>(count);
    }
    return QByteArray(reinterpret_cast<const char *>(raw.data()),
        static_cast<qsizetype>(raw.size())).toHex().toStdString();
}

struct CaptureResult {
    bool ok = false;
    CoreErrorCode errorCode = CoreErrorCode::Storage;
    char message[160] {};
    SurvivorStoreKind store = SurvivorStoreKind::Core;
    unsigned headerVersion = 0;
    SourceFootprint footprint {};
    bool witnessPresent = false;
    bool witnessOversized = false;
};

struct CapturePaths {
    const char *survivorDir;
    const char *db;
    const char *wal;
    const char *shm;
    const char *journal;
    const char *witness;
    const char *workDir;
    const char *workDb;
    const char *workWal;
    const char *workJournal;
    const char *workWitness;
};

// Async-signal-safe helpers used only inside the short-lived capture child.
// Running file capture and SQLite read-lock guards in a dedicated child process
// ensures close() never drops POSIX F_SETLK locks held by any unrelated SQLite
// connection in the caller's process, and detects same-process raw SQLite writers.
namespace capture_child {

void setMessage(CaptureResult &out, const char *text) noexcept
{
    std::size_t i = 0;
    for (; i + 1 < sizeof(out.message) && text[i] != '\0'; ++i) out.message[i] = text[i];
    out.message[i] = '\0';
}

CoreErrorCode ioCode(int err) noexcept
{
    return (err == ENOSPC || err == EDQUOT || err == EFBIG)
        ? CoreErrorCode::ResourceRefused : CoreErrorCode::Storage;
}

bool setFailure(CaptureResult &out, CoreErrorCode code, const char *text) noexcept
{
    out.ok = false;
    out.errorCode = code;
    setMessage(out, text);
    return false;
}

enum class GuardStatus { Locked, Busy, IoError };

GuardStatus acquireReadGuard(int fd, off_t start, off_t len) noexcept
{
    struct flock fl {};
    fl.l_type = F_RDLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = len;
    fl.l_pid = 0;
#ifdef F_OFD_SETLK
    int rc = 0;
    do {
        rc = ::fcntl(fd, F_OFD_SETLK, &fl);
    } while (rc != 0 && errno == EINTR);
    if (rc == 0) return GuardStatus::Locked;
    if (errno == EAGAIN || errno == EACCES) return GuardStatus::Busy;
    if (errno != EINVAL) return GuardStatus::IoError;
#endif
    fl.l_type = F_RDLCK;
    fl.l_pid = 0;
    if (::fcntl(fd, F_GETLK, &fl) != 0) return GuardStatus::IoError;
    return fl.l_type != F_UNLCK ? GuardStatus::Busy : GuardStatus::Locked;
}

bool statStampRaw(const char *path, bool allowDir, uid_t uid, StatStamp &stamp, CaptureResult &out) noexcept
{
    stamp = {};
    struct stat info {};
    if (::lstat(path, &info) != 0) {
        if (errno == ENOENT) return true;
        if (errno == ELOOP) return setFailure(out, CoreErrorCode::UnsafePath, "Survivor path uses a symbolic link");
        return setFailure(out, ioCode(errno), "Cannot inspect survivor footprint");
    }
    if (allowDir) {
        if (!S_ISDIR(info.st_mode) || info.st_uid != uid || (info.st_mode & 0077) != 0)
            return setFailure(out, CoreErrorCode::UnsafePath, "Survivor directory is not private");
    } else {
        if (!S_ISREG(info.st_mode) || info.st_uid != uid || (info.st_mode & 0077) != 0 || info.st_nlink != 1)
            return setFailure(out, CoreErrorCode::UnsafePath, "Survivor file must be a private regular file with one link");
    }
    stamp.present = true;
    stamp.device = info.st_dev;
    stamp.inode = info.st_ino;
    stamp.size = info.st_size;
    stamp.mtimeSec = static_cast<std::int64_t>(info.st_mtim.tv_sec);
    stamp.mtimeNsec = static_cast<std::int64_t>(info.st_mtim.tv_nsec);
    stamp.ctimeSec = static_cast<std::int64_t>(info.st_ctim.tv_sec);
    stamp.ctimeNsec = static_cast<std::int64_t>(info.st_ctim.tv_nsec);
    return true;
}

bool captureFootprintRaw(const CapturePaths &paths, uid_t uid, SourceFootprint &fp, CaptureResult &out) noexcept
{
    return statStampRaw(paths.survivorDir, true, uid, fp.directory, out)
        && statStampRaw(paths.db, false, uid, fp.db, out)
        && statStampRaw(paths.wal, false, uid, fp.wal, out)
        && statStampRaw(paths.shm, false, uid, fp.shm, out)
        && statStampRaw(paths.journal, false, uid, fp.journal, out)
        && statStampRaw(paths.witness, false, uid, fp.witness, out);
}

int openPrivateReadOnlyRaw(const char *path, uid_t uid, struct stat &info, CaptureResult &out) noexcept
{
    const int fd = ::open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ELOOP) {
            setFailure(out, CoreErrorCode::UnsafePath, "Survivor file is a symbolic link");
        } else if (errno == ENOENT) {
            setFailure(out, CoreErrorCode::Unopened, "Surviving store file does not exist");
        } else {
            setFailure(out, ioCode(errno), "Cannot open surviving store file");
        }
        return -1;
    }
    if (::fstat(fd, &info) != 0) {
        const int err = errno;
        ::close(fd);
        setFailure(out, ioCode(err), "Cannot inspect surviving store file");
        return -1;
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != uid || (info.st_mode & 0077) != 0 || info.st_nlink != 1) {
        ::close(fd);
        setFailure(out, CoreErrorCode::UnsafePath, "Survivor file must be a private regular file with one link");
        return -1;
    }
    return fd;
}

bool copyDescriptorRaw(int sourceFd, off_t expectedSize, const char *destination, CaptureResult &out) noexcept
{
    const int target = ::open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (target < 0) return setFailure(out, ioCode(errno), "Cannot create closed working copy file");

    std::uint8_t buffer[65536];
    off_t offset = 0;
    while (offset < expectedSize) {
        const off_t left = expectedSize - offset;
        const std::size_t chunk = left < static_cast<off_t>(sizeof(buffer))
            ? static_cast<std::size_t>(left) : sizeof(buffer);
        const ssize_t readCount = ::pread(sourceFd, buffer, chunk, offset);
        if (readCount < 0 && errno == EINTR) continue;
        if (readCount < 0) {
            const int err = errno;
            ::close(target);
            return setFailure(out, ioCode(err), "Cannot read surviving store file");
        }
        if (readCount == 0) {
            ::close(target);
            return setFailure(out, CoreErrorCode::Busy, "Surviving store shrank during copy");
        }
        std::size_t written = 0;
        while (written < static_cast<std::size_t>(readCount)) {
            const ssize_t count = ::write(target, buffer + written, static_cast<std::size_t>(readCount) - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                const int err = errno;
                ::close(target);
                return setFailure(out, ioCode(err), "Cannot write closed working copy");
            }
            written += static_cast<std::size_t>(count);
        }
        offset += readCount;
    }
    ::close(target);

    std::uint8_t probe = 0;
    ssize_t extra = 0;
    do {
        extra = ::pread(sourceFd, &probe, 1, expectedSize);
    } while (extra < 0 && errno == EINTR);
    if (extra < 0) return setFailure(out, ioCode(errno), "Cannot verify surviving store end of file");
    if (extra > 0) return setFailure(out, CoreErrorCode::Busy, "Surviving store grew during copy");
    return true;
}

bool checkPhysicalHeaderRaw(int fd, off_t size, bool hasExpected, SurvivorStoreKind expectedStore,
    CaptureResult &out) noexcept
{
    if (size == 0) return setFailure(out, CoreErrorCode::Unopened, "Surviving store file is empty");
    std::uint8_t header[100] {};
    std::size_t received = 0;
    while (received < sizeof(header)) {
        const ssize_t count = ::pread(fd, header + received, sizeof(header) - received, static_cast<off_t>(received));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return setFailure(out, ioCode(errno), "Cannot read surviving store header");
        if (count == 0)
            return setFailure(out, CoreErrorCode::WrongApplication, "Surviving file is not a SQLite domain store");
        received += static_cast<std::size_t>(count);
    }
    static constexpr char magic[16] = {'S','Q','L','i','t','e',' ','f','o','r','m','a','t',' ','3','\0'};
    for (std::size_t i = 0; i < 16; ++i) {
        if (header[i] != static_cast<std::uint8_t>(magic[i]))
            return setFailure(out, CoreErrorCode::WrongApplication, "Surviving file is not a SQLite database");
    }
    const auto appId = readBe32(header + 68);
    const auto version = readBe32(header + 60);
    if (appId == static_cast<std::uint32_t>(applicationId)) {
        out.store = SurvivorStoreKind::Core;
        if (version < static_cast<unsigned>(catalogueSchemaVersion)
            || version > static_cast<unsigned>(schemaVersion))
            return setFailure(out, CoreErrorCode::UnknownSchema, "Unsupported surviving Core schema version");
    } else if (appId == historyApplicationId) {
        out.store = SurvivorStoreKind::History;
        if (version < initialHistorySchemaVersion || version > historySchemaVersion)
            return setFailure(out, CoreErrorCode::UnknownSchema, "Unsupported surviving History schema version");
    } else {
        return setFailure(out, CoreErrorCode::WrongApplication, "Surviving database belongs to another SQLite application");
    }
    if (hasExpected && expectedStore != out.store)
        return setFailure(out, CoreErrorCode::WrongApplication, "Surviving database store kind does not match the requested store");
    out.headerVersion = version;
    return true;
}

bool execute(const CapturePaths &paths, bool hasExpected, SurvivorStoreKind expectedStore,
    std::uint64_t scratchLimit, uid_t uid, CaptureResult &out) noexcept
{
    struct stat dbInfo {};
    const int dbFd = openPrivateReadOnlyRaw(paths.db, uid, dbInfo, out);
    if (dbFd < 0) return false;
    int shmFd = -1;
    const auto closeGuards = [&]() noexcept {
        if (shmFd >= 0) ::close(shmFd);
        ::close(dbFd);
    };

    const auto dbGuard = acquireReadGuard(dbFd, 0x40000000, 512);
    if (dbGuard == GuardStatus::Busy) {
        closeGuards();
        return setFailure(out, CoreErrorCode::Busy,
            "Surviving store has an active SQLite writer; close it before inspecting");
    }
    if (dbGuard == GuardStatus::IoError) {
        const int err = errno;
        closeGuards();
        return setFailure(out, ioCode(err), "Cannot check SQLite writer locks on surviving store");
    }

    struct stat shmInfo {};
    StatStamp shmPre {};
    if (!statStampRaw(paths.shm, false, uid, shmPre, out)) {
        closeGuards();
        return false;
    }
    if (shmPre.present) {
        shmFd = openPrivateReadOnlyRaw(paths.shm, uid, shmInfo, out);
        if (shmFd < 0) {
            closeGuards();
            return false;
        }
        const auto shmGuard = acquireReadGuard(shmFd, 120, 3);
        if (shmGuard == GuardStatus::Busy) {
            closeGuards();
            return setFailure(out, CoreErrorCode::Busy,
                "Surviving store WAL has an active SQLite writer or checkpointer; close it before inspecting");
        }
        if (shmGuard == GuardStatus::IoError) {
            const int err = errno;
            closeGuards();
            return setFailure(out, ioCode(err), "Cannot check SQLite WAL locks on surviving store");
        }
    }

    SourceFootprint before {};
    if (!captureFootprintRaw(paths, uid, before, out)) {
        closeGuards();
        return false;
    }
    if (!before.db.present || before.db.device != dbInfo.st_dev || before.db.inode != dbInfo.st_ino) {
        closeGuards();
        return setFailure(out, CoreErrorCode::Busy, "Surviving store changed while acquiring read guards");
    }
    if (before.shm.present != (shmFd >= 0)
        || (shmFd >= 0 && (before.shm.device != shmInfo.st_dev || before.shm.inode != shmInfo.st_ino))) {
        closeGuards();
        return setFailure(out, CoreErrorCode::Busy, "Surviving store WAL sidecar changed while acquiring read guards");
    }

    if (!checkPhysicalHeaderRaw(dbFd, dbInfo.st_size, hasExpected, expectedStore, out)) {
        closeGuards();
        return false;
    }

    const std::uint64_t dbBytes = before.db.size > 0 ? static_cast<std::uint64_t>(before.db.size) : 0;
    const std::uint64_t walBytes = before.wal.size > 0 ? static_cast<std::uint64_t>(before.wal.size) : 0;
    const std::uint64_t journalBytes = before.journal.size > 0 ? static_cast<std::uint64_t>(before.journal.size) : 0;
    if (dbBytes > scratchLimit || walBytes > scratchLimit - dbBytes
        || journalBytes > scratchLimit - dbBytes - walBytes) {
        closeGuards();
        return setFailure(out, CoreErrorCode::ResourceRefused,
            "Surviving store footprint exceeds the scratch copy limit");
    }

    if (::mkdir(paths.workDir, 0700) != 0) {
        const int err = errno;
        closeGuards();
        return setFailure(out, ioCode(err), "Cannot create private working directory for survivor inspection");
    }

    if (!copyDescriptorRaw(dbFd, dbInfo.st_size, paths.workDb, out)) {
        closeGuards();
        return false;
    }
    if (before.wal.present) {
        struct stat walInfo {};
        const int walFd = openPrivateReadOnlyRaw(paths.wal, uid, walInfo, out);
        if (walFd < 0) {
            closeGuards();
            return false;
        }
        const bool sameWal = (walInfo.st_dev == before.wal.device && walInfo.st_ino == before.wal.inode
            && walInfo.st_size == before.wal.size);
        const bool copied = sameWal && copyDescriptorRaw(walFd, walInfo.st_size, paths.workWal, out);
        ::close(walFd);
        if (!sameWal) {
            closeGuards();
            return setFailure(out, CoreErrorCode::Busy, "Surviving store WAL changed during copy");
        }
        if (!copied) {
            closeGuards();
            return false;
        }
    }
    if (before.journal.present) {
        struct stat journalInfo {};
        const int journalFd = openPrivateReadOnlyRaw(paths.journal, uid, journalInfo, out);
        if (journalFd < 0) {
            closeGuards();
            return false;
        }
        const bool sameJournal = (journalInfo.st_dev == before.journal.device
            && journalInfo.st_ino == before.journal.inode && journalInfo.st_size == before.journal.size);
        const bool copied = sameJournal && copyDescriptorRaw(journalFd, journalInfo.st_size, paths.workJournal, out);
        ::close(journalFd);
        if (!sameJournal) {
            closeGuards();
            return setFailure(out, CoreErrorCode::Busy, "Surviving store journal changed during copy");
        }
        if (!copied) {
            closeGuards();
            return false;
        }
    }
    if (before.witness.present) {
        struct stat witnessInfo {};
        const int witnessFd = openPrivateReadOnlyRaw(paths.witness, uid, witnessInfo, out);
        if (witnessFd < 0) {
            closeGuards();
            return false;
        }
        const bool sameWitness = (witnessInfo.st_dev == before.witness.device
            && witnessInfo.st_ino == before.witness.inode && witnessInfo.st_size == before.witness.size);
        if (!sameWitness) {
            ::close(witnessFd);
            closeGuards();
            return setFailure(out, CoreErrorCode::Busy, "Survivor accepted-write witness changed during copy");
        }
        out.witnessPresent = true;
        if (witnessInfo.st_size > static_cast<off_t>(maxWitnessBytes)) {
            out.witnessOversized = true;
            ::close(witnessFd);
        } else {
            const bool copied = copyDescriptorRaw(witnessFd, witnessInfo.st_size, paths.workWitness, out);
            ::close(witnessFd);
            if (!copied) {
                closeGuards();
                return false;
            }
        }
    }

    SourceFootprint after {};
    if (!captureFootprintRaw(paths, uid, after, out)) {
        closeGuards();
        return false;
    }
    closeGuards();
    if (!(before == after)) {
        return setFailure(out, CoreErrorCode::Busy,
            "Surviving store changed while building its closed working copy");
    }

    out.footprint = before;
    out.ok = true;
    return true;
}

void writeAllAndExit(int writeFd, const CaptureResult &res) noexcept
{
    const auto *ptr = reinterpret_cast<const std::uint8_t *>(&res);
    std::size_t sent = 0;
    while (sent < sizeof(res)) {
        const ssize_t n = ::write(writeFd, ptr + sent, sizeof(res) - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += static_cast<std::size_t>(n);
    }
    ::close(writeFd);
    ::_exit(0);
}

} // namespace capture_child

CaptureResult captureClosedWorkingCopy(const fs::path &survivorPath, const fs::path &workDir,
    const std::optional<SurvivorStoreKind> &expectedStore, std::uint64_t scratchLimit,
    const std::function<bool()> &cancelled)
{
    const std::string dirStr = survivorPath.parent_path().native();
    const std::string dbStr = survivorPath.native();
    const std::string walStr = dbStr + "-wal";
    const std::string shmStr = dbStr + "-shm";
    const std::string journalStr = dbStr + "-journal";
    const std::string witnessStr = dbStr + ".accepted";
    const std::string workDirStr = workDir.native();
    const std::string workDbStr = (workDir / "store.sqlite").native();
    const std::string workWalStr = workDbStr + "-wal";
    const std::string workJournalStr = workDbStr + "-journal";
    const std::string workWitnessStr = workDbStr + ".accepted";

    const CapturePaths paths{
        dirStr.c_str(), dbStr.c_str(), walStr.c_str(), shmStr.c_str(), journalStr.c_str(), witnessStr.c_str(),
        workDirStr.c_str(), workDbStr.c_str(), workWalStr.c_str(), workJournalStr.c_str(), workWitnessStr.c_str(),
    };
    const bool hasExpected = expectedStore.has_value();
    const SurvivorStoreKind expectedKind = expectedStore.value_or(SurvivorStoreKind::Core);
    const uid_t uid = ::geteuid();

    int pipeFds[2] {-1, -1};
    if (::pipe2(pipeFds, O_CLOEXEC) != 0) ioFailure("Cannot create closed working-copy capture pipe");
    Descriptor readEnd(pipeFds[0]);
    Descriptor writeEnd(pipeFds[1]);

    const pid_t pid = ::fork();
    if (pid < 0) ioFailure("Cannot start closed working-copy capture process");
    if (pid == 0) {
        ::close(pipeFds[0]);
        CaptureResult res {};
        capture_child::execute(paths, hasExpected, expectedKind, scratchLimit, uid, res);
        capture_child::writeAllAndExit(pipeFds[1], res);
    }
    writeEnd = Descriptor{};

    CaptureResult result {};
    auto *dst = reinterpret_cast<std::uint8_t *>(&result);
    std::size_t received = 0;
    const auto reap = [&] {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return status;
    };

    while (received < sizeof(result)) {
        if (cancelled && cancelled()) {
            ::kill(pid, SIGKILL);
            reap();
            fail(CoreErrorCode::Cancelled, "Survivor inspection cancelled");
        }
        struct pollfd pfd {readEnd.fd, POLLIN | POLLHUP | POLLERR, 0};
        const int ready = ::poll(&pfd, 1, 25);
        if (ready < 0) {
            if (errno == EINTR) continue;
            ::kill(pid, SIGKILL);
            reap();
            ioFailure("Cannot monitor closed working-copy capture");
        }
        if (ready == 0) continue;
        const ssize_t n = ::read(readEnd.fd, dst + received, sizeof(result) - received);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            ::kill(pid, SIGKILL);
            reap();
            ioFailure("Cannot read closed working-copy capture result");
        }
        if (n == 0) break;
        received += static_cast<std::size_t>(n);
    }
    const int status = reap();
    if (received != sizeof(result) || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        fail(CoreErrorCode::Storage, "Closed working-copy capture terminated unexpectedly");
    if (!result.ok) fail(result.errorCode, result.message);
    return result;
}

RawWitnessFile readCopiedWitness(const fs::path &copiedWitnessPath, bool present, bool oversized)
{
    if (!present) return {};
    if (oversized) return {true, true, {}};
    Descriptor fd(::open(copiedWitnessPath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (fd.fd < 0) ioFailure("Cannot open copied accepted-write witness");
    struct stat info {};
    if (::fstat(fd.fd, &info) != 0) ioFailure("Cannot inspect copied accepted-write witness");
    if (info.st_size > static_cast<off_t>(maxWitnessBytes)) return {true, true, {}};
    QByteArray data(static_cast<qsizetype>(info.st_size), '\0');
    std::size_t received = 0;
    while (received < static_cast<std::size_t>(info.st_size)) {
        const auto count = ::pread(fd.fd, data.data() + received,
            static_cast<std::size_t>(info.st_size) - received, static_cast<off_t>(received));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ioFailure("Cannot read copied accepted-write witness");
        received += static_cast<std::size_t>(count);
    }
    return {true, false, std::move(data)};
}

void walChecksum(const std::uint8_t *data, std::size_t length, bool bigEndianWords,
    std::uint32_t &s0, std::uint32_t &s1)
{
    for (std::size_t i = 0; i < length; i += 8) {
        const auto x0 = bigEndianWords ? readBe32(data + i) : readLe32(data + i);
        const auto x1 = bigEndianWords ? readBe32(data + i + 4) : readLe32(data + i + 4);
        s0 += x0 + s1;
        s1 += x1 + s0;
    }
}

void scanWorkingWal(const fs::path &walPath, SurvivorWalReport &report, const std::function<bool()> &cancelled)
{
    if (!report.walPresent || report.walBytes == 0) return;
    Descriptor fd(::open(walPath.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (fd.fd < 0) ioFailure("Cannot open working WAL copy");
    if (report.walBytes < 32) {
        report.uncommittedWalTail = true;
        return;
    }
    std::array<std::uint8_t, 32> header {};
    if (::pread(fd.fd, header.data(), header.size(), 0) != 32)
        ioFailure("Cannot read working WAL header");
    const auto magic = readBe32(header.data());
    if (magic != 0x377f0682u && magic != 0x377f0683u) return;
    const bool bigEndianWords = (magic == 0x377f0683u);
    if (readBe32(header.data() + 4) != 3007000u) return;
    const auto pageSize = readBe32(header.data() + 8);
    if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)) != 0) return;
    const auto salt1 = readBe32(header.data() + 16);
    const auto salt2 = readBe32(header.data() + 20);
    std::uint32_t s0 = 0, s1 = 0;
    walChecksum(header.data(), 24, bigEndianWords, s0, s1);
    if (s0 != readBe32(header.data() + 24) || s1 != readBe32(header.data() + 28)) return;

    const std::size_t frameSize = 24u + pageSize;
    std::vector<std::uint8_t> frame(frameSize);
    std::uint64_t offset = 32;
    std::uint64_t validFrames = 0;
    while (offset < report.walBytes) {
        checkStop(cancelled);
        const auto remaining = report.walBytes - offset;
        if (remaining < frameSize) {
            if (remaining >= 16) {
                std::array<std::uint8_t, 16> tail {};
                if (::pread(fd.fd, tail.data(), tail.size(), static_cast<off_t>(offset)) == 16
                    && readBe32(tail.data() + 8) == salt1 && readBe32(tail.data() + 12) == salt2)
                    report.uncommittedWalTail = true;
            }
            break;
        }
        std::size_t readTotal = 0;
        while (readTotal < frameSize) {
            const auto count = ::pread(fd.fd, frame.data() + readTotal, frameSize - readTotal,
                static_cast<off_t>(offset + readTotal));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) ioFailure("Cannot read working WAL frame");
            readTotal += static_cast<std::size_t>(count);
        }
        if (readBe32(frame.data() + 8) != salt1 || readBe32(frame.data() + 12) != salt2) break;
        walChecksum(frame.data(), 8, bigEndianWords, s0, s1);
        walChecksum(frame.data() + 24, pageSize, bigEndianWords, s0, s1);
        if (s0 != readBe32(frame.data() + 16) || s1 != readBe32(frame.data() + 20)) break;
        ++validFrames;
        if (readBe32(frame.data() + 4) > 0) {
            report.committedWalFrames = validFrames;
            ++report.committedWalTransactions;
        }
        offset += frameSize;
    }
    if (validFrames > report.committedWalFrames) report.uncommittedWalTail = true;
}

bool validTypedId(std::string_view value, std::string_view expectedPrefix, bool requireV7)
{
    try {
        const auto id = TypeId::parse(value);
        return id.prefix == expectedPrefix && id.format() == value
            && (!requireV7 || (id.uuid[6] >> 4 == 7 && id.uuid[8] >> 6 == 2));
    } catch (const CodecError &) {
        return false;
    }
}

void verifyCoreSchemaAndMeta(const Database &db, unsigned headerVersion, SurvivorIdentity &identity)
{
    if (pragma(db, "PRAGMA application_id") != applicationId)
        fail(CoreErrorCode::WrongApplication, "Surviving Core database has the wrong application ID");
    const auto version = pragma(db, "PRAGMA user_version");
    if (version < catalogueSchemaVersion || version > schemaVersion)
        fail(CoreErrorCode::UnknownSchema, "Unsupported surviving Core schema");
    if (static_cast<unsigned>(version) < headerVersion)
        fail(CoreErrorCode::UnknownSchema, "Surviving Core WAL predates its checkpointed schema");

    verifyCoreSchemaObjects(db, version);

    const auto meta = readInstallation(db);
    if (!GenerationId::parse(meta.localGeneration)
        || !validTypedId(meta.listener, "listener", version < restoreProposalSchemaVersion)
        || !validTypedId(meta.writerOrigin, "origin", true))
        fail(CoreErrorCode::UnknownSchema, "Invalid surviving Core installation identity");
    Query basis(db, R"(SELECT 1 FROM identity i JOIN principal_trust t ON t.origin_rid=i.rid
        WHERE i.public_id=?1 AND t.basis='own-origin')", meta.writerOrigin);
    if (!basis.next()) fail(CoreErrorCode::UnknownSchema, "Surviving Core is missing its local writer basis");

    identity.store = SurvivorStoreKind::Core;
    identity.installation = meta.localGeneration;
    identity.localListener = meta.listener;
    identity.coreOrigin = meta.writerOrigin;
    identity.frontier = meta.frontier;
    identity.schemaVersion = static_cast<int>(version);
    if (version >= pairSchemaVersion) {
        Query bound(db, "SELECT history_origin FROM ops_pair_progress WHERE singleton=1");
        if (bound.next()) {
            const auto peer = bound.text(0);
            if (!validTypedId(peer, "origin", true) || peer == meta.writerOrigin)
                fail(CoreErrorCode::UnknownSchema, "Surviving Core has an invalid paired History origin");
            identity.historyOrigin = std::string(peer);
        }
    }
}

void verifyHistorySchemaAndMeta(const Database &db, unsigned headerVersion, SurvivorIdentity &identity)
{
    if (pragma(db, "PRAGMA application_id") != static_cast<RowId>(historyApplicationId))
        fail(CoreErrorCode::WrongApplication, "Surviving History database has the wrong application ID");
    const auto version = pragma(db, "PRAGMA user_version");
    if (version < static_cast<RowId>(initialHistorySchemaVersion)
        || version > static_cast<RowId>(historySchemaVersion))
        fail(CoreErrorCode::UnknownSchema, "Unsupported surviving History schema");
    if (static_cast<unsigned>(version) < headerVersion)
        fail(CoreErrorCode::UnknownSchema, "Surviving History WAL predates its checkpointed schema");

    std::set<std::string_view> definitions(std::begin(historySchema), std::end(historySchema));
    if (version >= static_cast<RowId>(pairedHistorySchemaVersion))
        definitions.insert(std::begin(historyPairSchema), std::end(historyPairSchema));
    if (version >= static_cast<RowId>(componentHistorySchemaVersion))
        definitions.insert(std::begin(historyCountSchema), std::end(historyCountSchema));
    if (version >= static_cast<RowId>(componentHistorySchemaVersion)
        && version < static_cast<RowId>(historySchemaVersion))
        definitions.insert(historyCountSubjectV3);
    if (version == static_cast<RowId>(componentHistorySchemaVersion)) {
        definitions.insert(historyCountComponentV3);
        definitions.insert(historyCountScopeV3);
    }
    if (version >= static_cast<RowId>(singletonHistorySchemaVersion))
        definitions.insert(std::begin(historySingletonCountSchema), std::end(historySingletonCountSchema));
    if (version >= static_cast<RowId>(runtimeHistorySchemaVersion))
        definitions.insert(std::begin(historyRuntimeSchema), std::end(historyRuntimeSchema));
    if (version >= static_cast<RowId>(timelineHistorySchemaVersion))
        definitions.insert(std::begin(historyTimelineSchema), std::end(historyTimelineSchema));
    if (version >= static_cast<RowId>(selectionHistorySchemaVersion))
        definitions.insert(std::begin(historySelectionIndexes), std::end(historySelectionIndexes));
    if (version >= static_cast<RowId>(recoveryOccurrenceHistorySchemaVersion))
        definitions.insert(recoveryOccurrenceSchema);
    if (version >= static_cast<RowId>(historySchemaVersion))
        definitions.insert(historyCountEditOriginSchema);

    Query objects(db, R"(SELECT sql FROM sqlite_master WHERE sql IS NOT NULL
        AND NOT (type='table' AND name GLOB 'sqlite_stat[1-4]'))");
    while (objects.next()) {
        if (!definitions.erase(objects.text(0)))
            fail(CoreErrorCode::UnknownSchema, "Unexpected surviving History schema object");
    }
    if (!definitions.empty()) fail(CoreErrorCode::UnknownSchema, "Incomplete surviving History schema");

    Query meta(db, R"(SELECT local_generation,listener_id,writer_origin,core_writer_origin,frontier
        FROM history_meta WHERE singleton=1)");
    if (!meta.next() || meta.integer(4) < 0)
        fail(CoreErrorCode::UnknownSchema, "Incomplete surviving History metadata");
    const auto installation = std::string(meta.text(0));
    const auto listener = std::string(meta.text(1));
    const auto writerOrigin = std::string(meta.text(2));
    const auto coreOrigin = std::string(meta.text(3));
    if (!GenerationId::parse(installation) || !validTypedId(listener, "listener", false)
        || !validTypedId(writerOrigin, "origin", true) || !validTypedId(coreOrigin, "origin", true)
        || writerOrigin == coreOrigin)
        fail(CoreErrorCode::UnknownSchema, "Invalid surviving History installation identity");

    identity.store = SurvivorStoreKind::History;
    identity.installation = installation;
    identity.localListener = listener;
    identity.coreOrigin = coreOrigin;
    identity.historyOrigin = writerOrigin;
    identity.frontier = static_cast<std::uint64_t>(meta.integer(4));
    identity.schemaVersion = static_cast<int>(version);
}

std::optional<std::uint64_t> parseNonNegative(const QByteArray &field)
{
    if (field.isEmpty()) return std::nullopt;
    std::uint64_t value = 0;
    const auto *end = field.constData() + field.size();
    const auto parsed = std::from_chars(field.constData(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    if (value > static_cast<std::uint64_t>(std::numeric_limits<RowId>::max())) return std::nullopt;
    return value;
}

std::optional<std::string> lookupStampToken(const Database &db, std::uint64_t serial)
{
    if (serial == 0) return std::string("baseline");
    Query row(db, "SELECT token FROM ops_stamp WHERE serial=?1", static_cast<RowId>(serial));
    return row.next() ? std::optional<std::string>(row.text(0)) : std::nullopt;
}

SurvivorWitnessReport inspectWitness(const Database &db, const SurvivorIdentity &identity, const RawWitnessFile &raw)
{
    SurvivorWitnessReport report;
    report.filePresent = raw.present;
    const bool hasStampTable = (identity.store == SurvivorStoreKind::Core && identity.schemaVersion >= pairSchemaVersion)
        || (identity.store == SurvivorStoreKind::History && identity.schemaVersion >= static_cast<int>(pairedHistorySchemaVersion));
    const auto expectedOrigin = identity.store == SurvivorStoreKind::Core
        ? identity.coreOrigin : identity.historyOrigin.value_or(std::string{});
    if (hasStampTable) {
        const auto last = pragma(db, "SELECT COALESCE(max(serial),0) FROM ops_stamp");
        report.committedStampSerial = last > 0 ? static_cast<std::uint64_t>(last) : 0;
    }

    if (!raw.present) {
        if (report.committedStampSerial > 0) {
            report.status = SurvivorWitnessStatus::Missing;
            report.detail = "Accepted-write witness file is missing while ops_stamp has committed writes";
        } else {
            report.status = SurvivorWitnessStatus::BaselineAbsent;
            report.detail = "No accepted-write witness file is present and ops_stamp has no entries";
        }
        return report;
    }
    if (!hasStampTable) {
        report.status = SurvivorWitnessStatus::WitnessAheadOfStore;
        report.detail = "Accepted-write witness exists while store schema predates ops_stamp";
        return report;
    }
    if (raw.oversized) {
        report.status = SurvivorWitnessStatus::Malformed;
        report.detail = "Accepted-write witness file exceeds its maximum byte size";
        return report;
    }
    const auto fields = raw.bytes.split('\n');
    if ((fields.size() != 4 && fields.size() != 5) || !fields.back().isEmpty()) {
        report.status = SurvivorWitnessStatus::Malformed;
        report.detail = "Accepted-write witness file has an invalid line structure";
        return report;
    }
    const auto fileOrigin = fields[0].toStdString();
    const auto serial = parseNonNegative(fields[1]);
    const auto token = fields[2].toStdString();
    if (!serial || token.empty()) {
        report.status = SurvivorWitnessStatus::Malformed;
        report.detail = "Accepted-write witness serial or token is malformed";
        return report;
    }
    report.acknowledgedSerial = *serial;
    report.acknowledgedToken = token;
    if (fields.size() == 5) {
        const auto pin = fields[3].split(' ');
        const auto peerSerial = pin.size() == 3 ? parseNonNegative(pin[1]) : std::nullopt;
        if (pin.size() != 3 || pin[0].isEmpty() || !peerSerial || pin[2].isEmpty()) {
            report.status = SurvivorWitnessStatus::Malformed;
            report.detail = "Accepted-write witness companion pin is malformed";
            return report;
        }
        report.peerPin = SurvivorPeerPin{pin[0].toStdString(), *peerSerial, pin[2].toStdString()};
    }
    if (fileOrigin != expectedOrigin) {
        report.status = SurvivorWitnessStatus::OriginMismatch;
        report.detail = "Accepted-write witness origin (" + fileOrigin
            + ") differs from surviving store writer origin (" + expectedOrigin + ")";
        return report;
    }
    if (*serial > report.committedStampSerial) {
        report.status = SurvivorWitnessStatus::WitnessAheadOfStore;
        report.detail = "Accepted-write witness serial " + std::to_string(*serial)
            + " exceeds surviving store ops_stamp serial " + std::to_string(report.committedStampSerial)
            + " (store may be rewound or missing WAL)";
        return report;
    }
    const auto storedToken = lookupStampToken(db, *serial);
    if (!storedToken || *storedToken != token) {
        report.status = SurvivorWitnessStatus::TokenMismatch;
        report.detail = "Surviving store ops_stamp token at serial " + std::to_string(*serial)
            + " disagrees with accepted-write witness";
        return report;
    }
    if (*serial < report.committedStampSerial) {
        report.status = SurvivorWitnessStatus::UnacknowledgedCommits;
        report.detail = "Surviving store has committed writes through stamp serial "
            + std::to_string(report.committedStampSerial) + " beyond accepted witness serial "
            + std::to_string(*serial);
        return report;
    }
    report.status = SurvivorWitnessStatus::Matched;
    report.detail = "Accepted-write witness matches committed store stamp serial " + std::to_string(*serial);
    return report;
}

void inspectCorePairAndInFlight(const Database &db, int version, std::size_t maxPendingEvents,
    std::size_t maxPendingListens, SurvivorPairState &pair, SurvivorInFlightWork &inFlight,
    std::vector<std::string> &divergenceReasons, const std::function<bool()> &cancelled)
{
    if (version >= pairSchemaVersion) {
        const auto admitted = pragma(db, "SELECT COALESCE(max(seq),0) FROM ops_pair_event");
        pair.admitted = admitted > 0 ? static_cast<std::uint64_t>(admitted) : 0;
        Query prog(db, "SELECT settled,quarantined,first_quarantine FROM ops_pair_progress WHERE singleton=1");
        if (prog.next()) {
            pair.settled = static_cast<std::uint64_t>(std::max<RowId>(0, prog.integer(0)));
            pair.quarantined = static_cast<std::uint64_t>(std::max<RowId>(0, prog.integer(1)));
            if (!prog.null(2)) pair.firstQuarantine = std::string(prog.text(2));
            Query ledger(db, R"(SELECT count(*),count(*) FILTER(WHERE seq<=?1 AND state!=0),
                count(*) FILTER(WHERE state!=0),count(*) FILTER(WHERE state=2) FROM ops_pair_event)",
                static_cast<RowId>(*pair.settled));
            if (!ledger.next() || ledger.integer(0) != admitted
                || ledger.integer(1) != static_cast<RowId>(*pair.settled)
                || ledger.integer(2) != static_cast<RowId>(*pair.settled)
                || ledger.integer(3) != static_cast<RowId>(*pair.quarantined))
                divergenceReasons.push_back("Core pair event sequence has a hole or mismatched settlement");
        } else if (admitted > 0) {
            divergenceReasons.push_back("Core has pair events without ops_pair_progress");
        }

        const auto pendingCount = pragma(db, "SELECT count(*) FROM ops_pair_event WHERE state=0");
        inFlight.pendingPairEventCount = pendingCount > 0 ? static_cast<std::uint64_t>(pendingCount) : 0;
        inFlight.pendingPairEventsTruncated = inFlight.pendingPairEventCount > maxPendingEvents;

        if (inFlight.pendingPairEventCount > 0) {
            std::uint64_t malformedPendingCount = 0;
            Query pending(db, R"(SELECT seq,core_frontier,command_id,request FROM ops_pair_event
                WHERE state=0 ORDER BY seq)");
            while (pending.next()) {
                checkStop(cancelled);
                const auto sequence = static_cast<std::uint64_t>(pending.integer(0));
                const bool keepSample = inFlight.pendingPairEvents.size() < maxPendingEvents;
                std::optional<SurvivorPendingPairEvent> item;
                if (keepSample) {
                    item.emplace();
                    item->sequence = sequence;
                    item->coreFrontier = static_cast<std::uint64_t>(std::max<RowId>(0, pending.integer(1)));
                    if (!pending.null(2)) item->commandId = std::string(pending.text(2));
                }
                if (!pending.null(3)) {
                    if (item) item->hasMixedObservation = true;
                    try {
                        const auto request = decodeRecord(pending.bytes(3), 4 * CatalogueBatch::maxBytes);
                        const auto &historyItems = items(member(request, "history"));
                        if (item) item->pendingHistoryRecords = historyItems.size();
                        for (const auto &entry : historyItems) {
                            checkStop(cancelled);
                            const auto *parts = get<Value::Array>(&entry);
                            if (!parts || parts->size() != 2) continue;
                            if (asText((*parts)[0]) != "listen") continue;
                            const auto *raw = get<Bytes>(&(*parts)[1]);
                            if (!raw) continue;
                            const auto listenBody = decodeRecord(*raw, CatalogueBatch::maxRecordBytes);
                            const auto listenId = textMember(listenBody, "id");
                            if (item && !listenId.empty()) {
                                ++item->pendingListenCount;
                                if (item->pendingListenIds.size() < maxPendingListens)
                                    item->pendingListenIds.emplace_back(listenId);
                                else
                                    item->pendingListenIdsTruncated = true;
                            }
                        }
                    } catch (const CodecError &) {
                        ++malformedPendingCount;
                        if (malformedPendingCount <= maxMalformedPendingExamples) {
                            divergenceReasons.push_back("Pending Core pair event " + std::to_string(sequence)
                                + " carries a malformed mixed-observation payload");
                        }
                    }
                }
                if (item) inFlight.pendingPairEvents.push_back(std::move(*item));
            }
            if (malformedPendingCount > maxMalformedPendingExamples) {
                divergenceReasons.push_back("Additional "
                    + std::to_string(malformedPendingCount - maxMalformedPendingExamples)
                    + " pending Core pair event(s) carry malformed mixed-observation payloads");
            }
        }
    }
    if (version >= ratingIntentSchemaVersion) {
        const auto unsettled = pragma(db, "SELECT count(*) FROM ops_rating_publication WHERE settled=0");
        inFlight.unsettledRatingPublications = unsettled > 0 ? static_cast<std::uint64_t>(unsettled) : 0;
    }
}

void inspectHistoryPairAndInFlight(const Database &db, int version, std::uint64_t frontier,
    SurvivorPairState &pair, SurvivorInFlightWork &inFlight, std::vector<std::string> &divergenceReasons)
{
    if (version >= static_cast<int>(pairedHistorySchemaVersion)) {
        const auto applied = pragma(db, "SELECT COALESCE(max(seq),0) FROM ops_pair_receipt");
        const auto count = pragma(db, "SELECT count(*) FROM ops_pair_receipt");
        pair.applied = applied > 0 ? static_cast<std::uint64_t>(applied) : 0;
        if (applied != count) {
            pair.receiptSequenceBroken = true;
            divergenceReasons.push_back("History pair receipt sequence has a hole");
        }
        Query stats(db, R"(SELECT COALESCE(max(core_frontier),0),
            COALESCE(max(history_frontier),0),
            count(*) FILTER(WHERE diagnostic IS NOT NULL) FROM ops_pair_receipt)");
        if (stats.next()) {
            if (applied > 0)
                pair.maxReceiptCoreFrontier = static_cast<std::uint64_t>(std::max<RowId>(0, stats.integer(0)));
            const auto maxHistory = stats.integer(1);
            if (maxHistory < 0 || static_cast<std::uint64_t>(maxHistory) > frontier)
                divergenceReasons.push_back("History pair receipt exceeds surviving History frontier");
            pair.receiptQuarantined = static_cast<std::uint64_t>(std::max<RowId>(0, stats.integer(2)));
        }
    }
    if (version >= static_cast<int>(componentHistorySchemaVersion)) {
        Query cut(db, "SELECT sequence,frontier,dirty FROM history_count_cut WHERE singleton=1");
        if (cut.next()) {
            const auto appliedSeq = static_cast<RowId>(pair.applied.value_or(0));
            if (cut.integer(2) != 0 || cut.integer(0) != appliedSeq
                || static_cast<std::uint64_t>(std::max<RowId>(0, cut.integer(1))) != frontier
                || pragma(db, "SELECT EXISTS(SELECT 1 FROM history_count_dirty)") != 0)
                pair.countsDirty = true;
        }
    }
    if (version >= static_cast<int>(runtimeHistorySchemaVersion)) {
        Query pending(db, "SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'");
        if (pending.next() && pending.integer(0) > 0)
            inFlight.pendingDeliveryAssociations = static_cast<std::uint64_t>(pending.integer(0));
    }
}

std::string hexDigest(const Digest &digest)
{
    return QByteArray(reinterpret_cast<const char *>(digest.data()),
        static_cast<qsizetype>(digest.size())).toHex().toStdString();
}

unsigned protectionRank(const Value &value)
{
    const auto label = text(std::get<Tag>(value.data).item.get());
    if (label == "private") return 3;
    if (label == "personal") return 2;
    return label == "unclassified" ? 1 : 0;
}

bool isPureDisclosure(const Value &before, const Value &after)
{
    const auto *left = get<Value::Map>(&before);
    const auto *right = get<Value::Map>(&after);
    if (!left || !right) return false;
    bool sawEnrichment = false;
    for (const auto &[key, value] : *left) {
        const auto name = asText(key);
        const auto *next = member(after, name);
        if (!next) return false;
        if (encodeRecord(value) == encodeRecord(*next)) continue;
        if (std::holds_alternative<std::monostate>(value.data) || marked(&value)) {
            if (std::holds_alternative<std::monostate>(next->data)) return false;
            if (marked(next) && (!marked(&value) || protectionRank(*next) <= protectionRank(value)))
                return false;
            sawEnrichment = true;
        } else if (get<Value::Map>(&value) && get<Value::Map>(next)) {
            if (!isPureDisclosure(value, *next)) return false;
            sawEnrichment = true;
        } else {
            return false;
        }
    }
    for (const auto &[key, value] : *right) {
        const auto name = asText(key);
        if (member(before, name)) continue;
        if (std::holds_alternative<std::monostate>(value.data) || marked(&value)) return false;
        sawEnrichment = true;
    }
    return sawEnrichment;
}

std::string describeMapDiff(const Value &before, const Value &after, bool disclosed)
{
    const auto *left = get<Value::Map>(&before);
    const auto *right = get<Value::Map>(&after);
    if (!left || !right) return disclosed ? "disclosed" : "updated";
    std::vector<std::string> fields;
    std::set<std::string> keys;
    for (const auto &[k, _] : *left) keys.emplace(asText(k));
    for (const auto &[k, _] : *right) keys.emplace(asText(k));
    for (const auto &name : keys) {
        const auto *a = member(before, name);
        const auto *b = member(after, name);
        if (a && b && encodeRecord(*a) == encodeRecord(*b)) continue;
        if (fields.size() < maxChangedFieldNames) fields.push_back(name);
    }
    if (fields.empty()) return disclosed ? "disclosed" : "updated";
    std::string summary = disclosed ? "disclosed fields: " : "changed fields: ";
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i) summary += ", ";
        summary += fields[i];
    }
    return summary;
}

Value signedValue(RowId n)
{
    return n < 0 ? Value{Negative{static_cast<std::uint64_t>(-(n + 1))}} : Value{static_cast<std::uint64_t>(n)};
}

void addQueueMetadata(Value &section, Query &row)
{
    if (row.null(4)) return;
    auto queue = object();
    for (const auto &[column, name] : {std::pair{4, "role"}, {5, "key"}, {6, "name"}, {9, "source_kind"},
        {10, "source_playlist"}, {11, "source_name"}, {14, "radio_session"}}) {
        if (!row.null(column)) setMember(queue, name, stringValue(row.text(column)));
    }
    for (const auto &[column, name] : {std::pair{7, "current_index"}, {8, "play_next_index"},
        {12, "saved_at"}, {13, "ring_sequence"}})
        setMember(queue, name, signedValue(row.integer(column)));
    if (!get<Value::Map>(member(section, "extensions"))) setMember(section, "extensions", object());
    setMember(*editMember(section, "extensions"), queueKey, std::move(queue));
}

RowId integerField(const Value &map, std::string_view key)
{
    const auto *entry = member(map, key);
    if (const auto *n = get<std::uint64_t>(entry); n && *n <= static_cast<std::uint64_t>(INT64_MAX))
        return static_cast<RowId>(*n);
    if (const auto *n = get<Negative>(entry); n && n->argument <= static_cast<std::uint64_t>(INT64_MAX))
        return -1 - static_cast<RowId>(n->argument);
    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery integer in verified checkpoint");
}

std::string_view recoveryText(const Value &map, std::string_view key)
{
    if (const auto *value = get<std::string>(member(map, key))) return *value;
    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery text in verified checkpoint");
}

const Value &recoveryMap(const Value &body, std::string_view key)
{
    const auto *value = member(body, key);
    if (!get<Value::Map>(value))
        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery payload map in verified checkpoint");
    return *value;
}

std::string recoveryDigest(const Value &map, std::string_view key)
{
    const auto text = recoveryText(map, key);
    const auto encoded = QByteArray::fromStdString(std::string(text));
    const auto raw = QByteArray::fromHex(encoded);
    if (raw.size() != 32 || raw.toHex() != encoded)
        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery digest in verified checkpoint");
    return std::string(text);
}

void recoveryIdentity(std::string_view id, std::string_view kind)
{
    try {
        checkIdentity(id, kind);
    } catch (const CodecError &) {
        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery identity in verified checkpoint");
    } catch (const Failure &failure) {
        if (failure.error.code == CoreErrorCode::Cancelled) throw;
        fail(CoreErrorCode::RecoveryRequired, failure.error.detail);
    }
}

std::string_view recoveryOwner(const Value &ext, std::string_view kind)
{
    const auto &about = items(member(ext, "about"));
    if (about.size() != 1)
        fail(CoreErrorCode::RecoveryRequired, "Recovery extension needs one subject");
    const auto id = asText(about[0]);
    recoveryIdentity(id, kind);
    return id;
}

Carrier recoveryCarrier(std::string_view name)
{
    if (name == "mzt") return Carrier::Mzt;
    if (name == "mlb") return Carrier::Mlb;
    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery section carrier in verified checkpoint");
}

Carrier recoveryPassageCarrier(std::string_view name)
{
    if (name == "mzt") return Carrier::Mzt;
    if (name == "mhm") return Carrier::Mhm;
    if (name == "mlb") return Carrier::Mlb;
    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery passage carrier in verified checkpoint");
}

RecordKind recoveryRecordKind(std::string_view name)
{
    try {
        return recordKind(name);
    } catch (const CodecError &) {
        fail(CoreErrorCode::RecoveryRequired, "Unknown recovery record kind in verified checkpoint");
    } catch (const Failure &failure) {
        if (failure.error.code == CoreErrorCode::Cancelled) throw;
        fail(CoreErrorCode::RecoveryRequired, failure.error.detail);
    }
}

void collectSectionRecordIds(RecordKind kind, const Value &body, std::set<std::string> &out)
{
    if (kind == Occurrence || kind == Former || kind == Version || kind == Revision || kind == Proposal) {
        if (const auto recId = textMember(body, "id"); !recId.empty())
            out.emplace(recId);
    } else if (kind == Trace) {
        for (const auto &episode : items(member(body, "episodes"))) {
            if (const auto epId = textMember(episode, "id"); !epId.empty())
                out.emplace(epId);
        }
    }
}

std::string extKey(const Value &body)
{
    const auto id = textMember(body, "id");
    if (!id.empty()) return std::string(id);
    const auto extKind = textMember(body, "kind");
    return items(member(body, "about")).empty() ? "." + std::string(extKind) : "#" + hexDigest(valueDigest(body));
}

bool isRecoveryOrDeliveryExt(const Value &body)
{
    const auto extKind = textMember(body, "kind");
    return extKind.starts_with("org.muzaiten.recovery-") || extKind == "org.muzaiten.delivery-obligation/1";
}

Database openSeededScratch(const fs::path &file)
{
    seedDatabase(file, true);
    return Database(file, true);
}

class ScratchCompare {
public:
    ScratchCompare(const fs::path &file, std::uint64_t budget) : db(openSeededScratch(file))
    {
        db.exec("PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF; PRAGMA cache_size=-8192; PRAGMA temp_store=FILE");
        const auto pages = budget / static_cast<std::uint64_t>(pragma(db, "PRAGMA page_size"));
        db.exec(("PRAGMA max_page_count=" + std::to_string(pages)).c_str());
        db.exec(R"(
            CREATE TABLE cut_incoming(
                pos INTEGER PRIMARY KEY,
                segment INTEGER NOT NULL,
                kind INTEGER NOT NULL,
                id TEXT NOT NULL,
                owner TEXT NOT NULL,
                body BLOB NOT NULL
            );
            CREATE INDEX cut_incoming_id ON cut_incoming(id,pos);

            CREATE TABLE fact(
                side INTEGER NOT NULL,
                kind INTEGER NOT NULL,
                key TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,kind,key)
            ) WITHOUT ROWID;

            CREATE TABLE section_row(
                side INTEGER NOT NULL,
                playlist TEXT NOT NULL,
                kind INTEGER NOT NULL,
                seq INTEGER NOT NULL,
                pos TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,playlist,kind,seq,pos)
            ) WITHOUT ROWID;

            CREATE TABLE retired_row(
                side INTEGER NOT NULL,
                playlist TEXT NOT NULL,
                kind INTEGER NOT NULL,
                seq INTEGER NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,playlist,kind,seq,body)
            ) WITHOUT ROWID;

            CREATE TABLE cut_ancestor_section(
                section_id INTEGER PRIMARY KEY,
                playlist TEXT NOT NULL,
                segment INTEGER NOT NULL,
                retired INTEGER NOT NULL,
                header BLOB NOT NULL
            );
            CREATE INDEX cut_ancestor_section_playlist ON cut_ancestor_section(playlist,section_id DESC);

            CREATE TABLE cut_ancestor_row(
                section_id INTEGER NOT NULL,
                seq INTEGER NOT NULL,
                kind INTEGER NOT NULL,
                row_id TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(section_id,seq)
            ) WITHOUT ROWID;

            CREATE TABLE cut_section_state(
                playlist TEXT NOT NULL,
                pos INTEGER NOT NULL,
                segment INTEGER NOT NULL,
                retired INTEGER NOT NULL,
                PRIMARY KEY(playlist,pos)
            ) WITHOUT ROWID;

            CREATE TABLE cut_passage_ext(
                key TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(key,body)
            ) WITHOUT ROWID;

            CREATE TABLE trust_entry(
                side INTEGER NOT NULL,
                origin TEXT NOT NULL,
                basis TEXT NOT NULL,
                PRIMARY KEY(side,origin,basis)
            ) WITHOUT ROWID;

            CREATE TABLE passage(
                side INTEGER NOT NULL,
                digest TEXT NOT NULL,
                seq INTEGER NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,digest,seq)
            ) WITHOUT ROWID;

            CREATE TABLE proposal(
                side INTEGER NOT NULL,
                playlist TEXT NOT NULL,
                digest TEXT NOT NULL,
                seq INTEGER NOT NULL,
                record_kind TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,playlist,digest,seq)
            ) WITHOUT ROWID;

            CREATE TABLE historical_section(
                side INTEGER NOT NULL,
                playlist TEXT NOT NULL,
                digest TEXT NOT NULL,
                seq INTEGER NOT NULL,
                record_kind TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,digest,seq)
            ) WITHOUT ROWID;

            CREATE TABLE inert_ext(
                side INTEGER NOT NULL,
                digest TEXT NOT NULL,
                seq INTEGER NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,digest,seq)
            ) WITHOUT ROWID;

            CREATE TABLE listen_fallback(
                side INTEGER NOT NULL,
                listen_id TEXT NOT NULL,
                occurrence TEXT NOT NULL,
                PRIMARY KEY(side,listen_id)
            ) WITHOUT ROWID;

            CREATE TABLE runtime_event(
                side INTEGER NOT NULL,
                event_id TEXT NOT NULL,
                seq INTEGER NOT NULL,
                kind TEXT NOT NULL,
                body BLOB NOT NULL,
                PRIMARY KEY(side,event_id)
            ) WITHOUT ROWID;

            CREATE TABLE cut_target(
                id TEXT PRIMARY KEY
            ) WITHOUT ROWID;

            CREATE TABLE cut_track(
                id TEXT PRIMARY KEY
            ) WITHOUT ROWID;

            CREATE TABLE surv_wire_target(
                id TEXT PRIMARY KEY
            ) WITHOUT ROWID;

            CREATE TABLE surv_ext_target(
                key TEXT NOT NULL,
                target TEXT NOT NULL,
                PRIMARY KEY(key,target)
            ) WITHOUT ROWID;
            CREATE INDEX surv_ext_target_reverse ON surv_ext_target(target,key);
        )");
    }

    enum Side : RowId { Cut = 0, Survivor = 1 };

    Database db;
};

class CutCollector final : public RecordVisitor {
public:
    CutCollector(ScratchCompare &owner, const std::function<bool()> &stop)
        : scratch(owner), cancelled(stop) {}

    void begin(Carrier) override
    {
        ++segment;
        currentSection.clear();
        sectionSeq = 0;
        currentSectionId = 0;
        ancestorRowSeq = 0;
        currentSectionRetired = false;
    }

    void record(Carrier, RecordKind kind, const Value &body, ByteView) override
    {
        checkStop(cancelled);
        if (kind == Header || kind == Trailer) return;
        auto encoded = encodeRecord(body);
        if (kind == Section) {
            currentSection = std::string(textMember(body, "playlist"));
            const auto secKind = std::string(textMember(body, "kind"));
            if (currentSection.empty() || secKind.empty())
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint section is missing its playlist identity or kind");
            const auto [kindIt, kindInserted] = sectionKinds.try_emplace(currentSection, secKind);
            if (!kindInserted && kindIt->second != secKind)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain changes playlist document kind");
            sectionSeq = 0;
            ancestorRowSeq = 0;
            const auto *retired = get<bool>(member(body, "retired"));
            currentSectionRetired = (retired && *retired);
            write(scratch.db, "DELETE FROM section_row WHERE side=0 AND playlist=?1", currentSection);
            write(scratch.db, "INSERT INTO cut_section_state VALUES(?1,?2,?3,?4)",
                currentSection, ++sectionStatePos, segment, RowId(currentSectionRetired ? 1 : 0));
            currentSectionId = ++nextSectionId;
            write(scratch.db, "INSERT INTO cut_ancestor_section VALUES(?1,?2,?3,?4,?5)",
                currentSectionId, currentSection, segment, RowId(currentSectionRetired ? 1 : 0), ByteView(encoded));
            write(scratch.db, "INSERT OR IGNORE INTO cut_target VALUES(?1)", currentSection);
            write(scratch.db, "INSERT INTO section_row VALUES(0,?1,?2,0,'',?3)",
                currentSection, static_cast<RowId>(Section), ByteView(encoded));
            return;
        }
        if (!currentSection.empty()) {
            if (kind == Occurrence || kind == Former)
                write(scratch.db, "INSERT OR IGNORE INTO cut_target VALUES(?1)", textMember(body, "id"));
            if (kind == Trace) {
                for (const auto &episode : items(member(body, "episodes")))
                    write(scratch.db, "INSERT OR IGNORE INTO cut_target VALUES(?1)", textMember(episode, "id"));
            } else if (kind >= Version && kind <= Binding) {
                const auto recId = textMember(body, "id");
                if (!recId.empty()) write(scratch.db, "INSERT OR IGNORE INTO cut_target VALUES(?1)", recId);
            }
            write(scratch.db, "INSERT INTO section_row VALUES(0,?1,?2,?3,'',?4)",
                currentSection, static_cast<RowId>(kind), sectionSeq++, ByteView(encoded));
            const auto rowId = (kind == Occurrence || kind == Former || kind == Version
                || kind == Revision || kind == Proposal) ? textMember(body, "id") : std::string_view{};
            write(scratch.db, "INSERT INTO cut_ancestor_row VALUES(?1,?2,?3,?4,?5)",
                currentSectionId, ancestorRowSeq++, static_cast<RowId>(kind), rowId, ByteView(encoded));
            return;
        }

        const auto id = textMember(body, "id");
        if (!id.empty()) write(scratch.db, "INSERT OR IGNORE INTO cut_target VALUES(?1)", id);
        if (kind == Release) {
            for (const auto &medium : items(member(body, "media"))) {
                for (const auto &track : items(member(medium, "tracks"))) {
                    const auto tid = textMember(track, "id");
                    if (!tid.empty()) {
                        write(scratch.db, "INSERT OR IGNORE INTO cut_target VALUES(?1)", tid);
                        write(scratch.db, "INSERT OR IGNORE INTO cut_track VALUES(?1)", tid);
                    }
                }
            }
        }
        std::string_view owner;
        if (kind == Link) owner = textMember(body, "from");
        else if (kind == Annotation || kind == Evidence) owner = textMember(body, "subject");
        write(scratch.db, "INSERT INTO cut_incoming VALUES(?1,?2,?3,?4,?5,?6)",
            ++pos, segment, static_cast<RowId>(kind), id, owner, ByteView(encoded));
    }

    void finish(const Digest &) override {}

private:
    ScratchCompare &scratch;
    const std::function<bool()> &cancelled;
    RowId segment = 0;
    RowId pos = 0;
    RowId sectionStatePos = 0;
    RowId nextSectionId = 0;
    RowId currentSectionId = 0;
    std::string currentSection;
    std::map<std::string, std::string> sectionKinds;
    RowId sectionSeq = 0;
    RowId ancestorRowSeq = 0;
    bool currentSectionRetired = false;
};

bool isCutHistoryOwner(const Database &scratchDb, std::string owner)
{
    std::set<std::string> seen;
    while (oneOf(prefix(owner), "link|annotation|evidence")) {
        if (!seen.insert(owner).second) return false;
        Query row(scratchDb, "SELECT owner FROM cut_incoming WHERE id=?1 ORDER BY pos DESC LIMIT 1", owner);
        if (!row.next()) return false;
        owner = std::string(row.text(0));
    }
    return oneOf(prefix(owner), "listen|history");
}

void upsertFact(const Database &scratchDb, ScratchCompare::Side side, RecordKind kind,
    std::string_view key, ByteView body)
{
    Bytes merged;
    if (immutableRecord(kind) && !key.empty() && key.front() != '#' && key.front() != '.') {
        Query prior(scratchDb, "SELECT body FROM fact WHERE side=?1 AND kind=?2 AND key=?3",
            static_cast<RowId>(side), static_cast<RowId>(kind), key);
        if (prior.next() && !std::ranges::equal(prior.bytes(0), body)) {
            auto earlier = decodeRecord(prior.bytes(0));
            auto incoming = decodeRecord(body);
            joinImmutableRecord(kind, earlier, incoming);
            merged = encodeRecord(earlier);
            body = merged;
        }
    }
    write(scratchDb, R"(INSERT INTO fact VALUES(?1,?2,?3,?4)
        ON CONFLICT(side,kind,key) DO UPDATE SET body=excluded.body)",
        static_cast<RowId>(side), static_cast<RowId>(kind), key, body);
}

void projectCutForStore(ScratchCompare &scratch, SurvivorStoreKind store, std::string_view cutCoreOrigin,
    std::optional<GenreSettings> &cutGenreSettings, const std::function<bool()> &cancelled)
{
    Transaction tx(scratch.db);
    Query rows(scratch.db, "SELECT segment,kind,id,owner,body FROM cut_incoming ORDER BY pos");
    RowId latestTrustSegment = -1;
    std::optional<RowId> latestGenreSegment;
    struct CutArchiveManifest {
        bool retired = false;
        std::uint64_t count = 0;
        std::string snapshot;
        RowId segment = 0;
    };
    struct TaggedArchiveRow {
        RecordKind kind;
        RowId seq;
        Bytes body;
        auto operator<=>(const TaggedArchiveRow &) const = default;
    };
    struct LegacyArchiveRow {
        std::string playlist;
        RecordKind kind;
        RowId seq;
        Bytes body;
        RowId segment;
    };
    struct CutHistoricalRow {
        RecordKind kind;
        RowId seq = 0;
        Bytes rawBody;
        Bytes payloadBytes;
    };
    struct CutHistoricalSection {
        Carrier carrier = Carrier::Mlb;
        RowId maxSegment = 0;
        std::map<RowId, CutHistoricalRow> rowsBySeq;
        std::set<std::string> definedIds;
    };
    std::map<std::string, CutArchiveManifest> latestArchiveManifest;
    std::map<std::pair<std::string, std::string>, std::set<TaggedArchiveRow>> archiveSnapshotRows;
    std::vector<LegacyArchiveRow> legacyArchiveRows;
    std::map<std::pair<std::string, std::string>, CutHistoricalSection> cutHistoricalSections;
    std::map<std::string, Bytes> cutWireExtById;
    std::map<std::string, Bytes> cutPassageExtById;
    std::map<std::string, std::vector<Bytes>> cutInertExtById;
    std::map<std::string, std::pair<Carrier, Bytes>> cutPassageScopes;
    std::map<std::pair<std::string, RowId>, Bytes> cutPassageRecords;
    struct CutProposalHeaderKey {
        Carrier carrier = Carrier::Mlb;
        bool retired = false;
        Bytes headerBytes;
        std::optional<std::string> segment;
    };
    std::map<std::pair<std::string, std::string>, CutProposalHeaderKey> cutProposalHeaders;
    std::map<std::tuple<std::string, std::string, RowId>, std::pair<std::string, Bytes>> cutProposalRows;
    struct CutInertRowKey {
        std::string playlist;
        Carrier carrier = Carrier::Mlb;
        RecordKind kind = Ext;
        Bytes body;
        bool operator==(const CutInertRowKey &) const = default;
    };
    std::map<std::pair<std::string, RowId>, CutInertRowKey> cutInertRows;
    std::set<std::string> cutReferencedTargets;
    std::map<std::string, Bytes> cutListens;
    std::vector<std::pair<std::string, std::string>> cutListenWitnesses;
    while (rows.next()) {
        checkStop(cancelled);
        const auto seg = rows.integer(0);
        const auto kind = static_cast<RecordKind>(rows.integer(1));
        const auto id = rows.text(2);
        const auto owner = rows.text(3);
        const auto raw = rows.bytes(4);

        if (kind == Ext) {
            const auto body = decodeRecord(raw);
            const auto extName = textMember(body, "kind");
            if (extName == checkpointGenreSettingsKind) {
                if (latestGenreSegment && *latestGenreSegment == seg)
                    fail(CoreErrorCode::Rejected, "Invalid checkpoint genre settings extension");
                const auto parsedGenre = decodeCheckpointGenreSettings(body);
                if (store == SurvivorStoreKind::Core) cutGenreSettings = parsedGenre;
                latestGenreSegment = seg;
                continue;
            }
            if (extName == trustKind) {
                if (store == SurvivorStoreKind::Core && seg >= latestTrustSegment) {
                    latestTrustSegment = seg;
                    write(scratch.db, "DELETE FROM trust_entry WHERE side=0");
                    for (const auto &entry : items(member(body, "value"))) {
                        const auto &pair = items(&entry);
                        if (pair.size() != 2) continue;
                        write(scratch.db, "INSERT OR IGNORE INTO trust_entry VALUES(0,?1,?2)",
                            asText(pair[0]), asText(pair[1]));
                    }
                }
                continue;
            }
            if (extName == archiveManifestKind) {
                const auto parsed = validateArchiveManifest(body, CoreErrorCode::RecoveryRequired);
                if (const auto it = latestArchiveManifest.find(parsed.playlist);
                    it != latestArchiveManifest.end() && it->second.segment == seg)
                    fail(CoreErrorCode::RecoveryRequired, "Duplicate archived section manifest in segment");
                latestArchiveManifest[parsed.playlist] = {parsed.retired, parsed.count, parsed.snapshot, seg};
                continue;
            }
            if (extName == archiveKind) {
                std::string playlist;
                std::optional<std::string> snap;
                RecordKind recKind = Ext;
                RowId seq = 0;
                Bytes rowBytes;
                validateArchiveRowFields(body, playlist, snap, recKind, seq, rowBytes,
                    CoreErrorCode::RecoveryRequired);
                if (snap) {
                    archiveSnapshotRows[{playlist, *snap}].insert({recKind, seq, std::move(rowBytes)});
                } else {
                    legacyArchiveRows.push_back({playlist, recKind, seq, std::move(rowBytes), seg});
                }
                continue;
            }
            if (extName == historicalSectionKind) {
                const auto playlist = std::string(recoveryOwner(body, "playlist"));
                if (textMember(body, "class") != "private")
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery historical section class");
                const auto &payload = recoveryMap(body, "value");
                const auto dig = recoveryDigest(payload, "digest");
                const auto format = recoveryCarrier(recoveryText(payload, "carrier"));
                const auto recKind = recoveryRecordKind(recoveryText(payload, "record"));
                const auto seq = integerField(payload, "sequence");
                if (seq < 0)
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery historical section sequence");
                const bool isHeader = (recKind == Header && format == Carrier::Mzt)
                    || (recKind == Section && format == Carrier::Mlb);
                if (!isHeader && (recKind < Occurrence || recKind > Binding))
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery historical section record kind");
                const auto &rowBody = recoveryMap(payload, "body");
                const auto rowRaw = encodeRecord(rowBody);
                const auto payloadBytes = encodeRecord(payload);

                const CutInertRowKey inertKey{playlist, format, recKind, rowRaw};
                const auto [inertIt, inertInserted] = cutInertRows.try_emplace({dig, seq}, inertKey);
                if (!inertInserted && !(inertIt->second == inertKey))
                    fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery historical section row");

                const auto key = std::pair{dig, playlist};
                auto [it, inserted] = cutHistoricalSections.try_emplace(key, CutHistoricalSection{format, seg, {}, {}});
                auto &sec = it->second;
                if (!inserted && sec.carrier != format)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery historical section mixes carrier formats");
                sec.maxSegment = std::max(sec.maxSegment, seg);
                const auto [rowIt, rowInserted] = sec.rowsBySeq.try_emplace(seq,
                    CutHistoricalRow{recKind, seq, rowRaw, payloadBytes});
                if (!rowInserted && (rowIt->second.kind != recKind || rowIt->second.rawBody != rowRaw))
                    fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery historical section row");
                if (!isHeader) collectSectionRecordIds(recKind, rowBody, sec.definedIds);
                continue;
            }
            if (extName == inertExtKind) {
                if (recoveryOwner(body, "origin") != cutCoreOrigin)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery inert extension has another checkpoint origin");
                if (textMember(body, "class") != "private")
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension class");
                const auto &payload = recoveryMap(body, "value");
                const auto dig = recoveryDigest(payload, "digest");
                const auto format = recoveryPassageCarrier(recoveryText(payload, "carrier"));
                const auto seq = integerField(payload, "sequence");
                if (seq < 0)
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension sequence");
                const auto &extBody = recoveryMap(payload, "body");
                try {
                    checkRecordShape(Ext, extBody, format, ValueProfile::Muzaiten);
                    checkSemanticRecord(Ext, extBody);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired, std::string("Invalid recovery inert extension: ") + error.what());
                }
                const auto extId = std::string(textMember(extBody, "id"));
                if (extId.empty())
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension identity");
                recoveryIdentity(extId, "ext");
                if (!isPortableConfigurationExt(extBody))
                    fail(CoreErrorCode::RecoveryRequired, "Recovery inert extension must be a portable configuration");
                const auto extRaw = encodeRecord(extBody);
                const auto payloadBytes = encodeRecord(payload);
                const CutInertRowKey inertKey{{}, format, Ext, extRaw};
                const auto [it, inserted] = cutInertRows.try_emplace({dig, seq}, inertKey);
                if (!inserted && !(it->second == inertKey))
                    fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery inert extension");
                if (inserted) cutInertExtById[extId].push_back(extRaw);
                write(scratch.db, R"(INSERT INTO inert_ext VALUES(0,?1,?2,?3)
                    ON CONFLICT(side,digest,seq) DO UPDATE SET body=excluded.body)",
                    dig, seq, ByteView(payloadBytes));
                continue;
            }
            if (extName == passageKind) {
                if (recoveryOwner(body, "origin") != cutCoreOrigin)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery passage has another checkpoint origin");
                const auto &payload = recoveryMap(body, "value");
                const auto dig = recoveryDigest(payload, "digest");
                const auto seq = integerField(payload, "sequence");
                const auto format = recoveryPassageCarrier(recoveryText(payload, "carrier"));
                const auto &scopeVal = recoveryMap(payload, "scope");
                const auto &extBody = recoveryMap(payload, "body");
                validateRecoveryPassageFields(format, seq, scopeVal, extBody, CoreErrorCode::RecoveryRequired);
                const auto scopeBytes = encodeRecord(scopeVal);
                const auto [scopeIt, scopeInserted] = cutPassageScopes.try_emplace(dig, std::pair{format, scopeBytes});
                if (!scopeInserted && (scopeIt->second.first != format || scopeIt->second.second != scopeBytes))
                    fail(CoreErrorCode::RecoveryRequired, "Recovery passage disagrees about its source scope");
                const auto extRaw = encodeRecord(extBody);
                const auto [recIt, recInserted] = cutPassageRecords.try_emplace({dig, seq}, extRaw);
                if (!recInserted && recIt->second != extRaw)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery passage disagrees about its source record");
                if (const auto extId = textMember(extBody, "id"); !extId.empty()) {
                    const auto key = std::string(extId);
                    auto [passIt, passInserted] = cutPassageExtById.try_emplace(key, extRaw);
                    if (!passInserted && passIt->second != extRaw) {
                        try {
                            auto earlier = decodeRecord(passIt->second);
                            auto incoming = decodeRecord(extRaw);
                            joinImmutableRecord(Ext, earlier, incoming);
                            passIt->second = encodeRecord(earlier);
                        } catch (const CodecError &error) {
                            fail(CoreErrorCode::RecoveryRequired,
                                std::string("Contradictory recovery passage extension: ") + error.what());
                        }
                    }
                }
                for (const auto &target : items(member(extBody, "about"))) {
                    const auto targetId = asText(target);
                    if (oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode"))
                        cutReferencedTargets.emplace(targetId);
                }
                const auto encoded = encodeRecord(payload);
                write(scratch.db, "INSERT OR IGNORE INTO passage VALUES(0,?1,?2,?3)",
                    dig, seq, ByteView(encoded));
                write(scratch.db, "INSERT OR IGNORE INTO cut_passage_ext VALUES(?1,?2)",
                    extKey(extBody), ByteView(extRaw));
                continue;
            }
            if (extName == proposalKind) {
                const auto playlist = std::string(recoveryOwner(body, "playlist"));
                const auto &payload = recoveryMap(body, "value");
                const auto dig = recoveryDigest(payload, "digest");
                const auto seq = integerField(payload, "sequence");
                const auto recKind = std::string(recoveryText(payload, "record"));
                const auto &recBody = recoveryMap(payload, "body");
                const auto recBodyRaw = encodeRecord(recBody);
                if (seq == -1) {
                    if (recKind != "header")
                        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal header");
                    const auto propCarrier = recoveryCarrier(recoveryText(payload, "carrier"));
                    const auto *retFlag = get<bool>(member(payload, "retired"));
                    if (!retFlag)
                        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal retired state");
                    std::optional<std::string> segOpt;
                    if (member(payload, "segment")) segOpt = recoveryDigest(payload, "segment");
                    const CutProposalHeaderKey hdrKey{propCarrier, *retFlag, recBodyRaw, segOpt};
                    const auto [hdrIt, hdrInserted] = cutProposalHeaders.try_emplace({playlist, dig}, hdrKey);
                    if (!hdrInserted) {
                        if (hdrIt->second.carrier != hdrKey.carrier || hdrIt->second.retired != hdrKey.retired
                            || hdrIt->second.headerBytes != hdrKey.headerBytes)
                            fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery proposal header");
                        if (hdrIt->second.segment != hdrKey.segment)
                            fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery proposal segment");
                    }
                } else if (seq >= 0) {
                    const auto rk = recoveryRecordKind(recKind);
                    if (rk <= Section || rk >= Trailer)
                        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal row");
                    const auto [rowIt, rowInserted] = cutProposalRows.try_emplace(
                        std::tuple{playlist, dig, seq}, std::pair{recKind, recBodyRaw});
                    if (!rowInserted && (rowIt->second.first != recKind || rowIt->second.second != recBodyRaw))
                        fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery proposal row");
                } else {
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal row");
                }
                const auto encoded = encodeRecord(payload);
                write(scratch.db, "INSERT OR IGNORE INTO proposal VALUES(0,?1,?2,?3,?4,?5)",
                    playlist, dig, seq, recKind, ByteView(encoded));
                continue;
            }
            if (extName == occurrenceKind) {
                auto [listenId, occId] = validateListenOccurrenceWitness(body, CoreErrorCode::RecoveryRequired);
                cutReferencedTargets.insert(occId);
                cutListenWitnesses.emplace_back(std::move(listenId), std::move(occId));
                continue;
            }
            if (extName.starts_with(eventPrefix)) {
                if (store == SurvivorStoreKind::History) {
                    const auto *payload = member(body, "value");
                    if (payload) {
                        const auto eventId = textMember(*payload, "id");
                        const auto eventKind = textMember(*payload, "kind");
                        const auto seq = integerField(*payload, "sequence");
                        const auto *jsonBytes = get<Bytes>(member(*payload, "json"));
                        if (!eventId.empty() && jsonBytes) {
                            write(scratch.db, R"(INSERT INTO runtime_event VALUES(0,?1,?2,?3,?4)
                                ON CONFLICT(side,event_id) DO UPDATE SET seq=excluded.seq,
                                kind=excluded.kind,body=excluded.body)",
                                eventId, seq, eventKind, ByteView(*jsonBytes));
                        }
                    }
                }
                continue;
            }
            if (isRecoveryOrDeliveryExt(body)) continue;
            for (const auto &target : items(member(body, "about"))) {
                const auto targetId = asText(target);
                if (oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode"))
                    cutReferencedTargets.emplace(targetId);
            }
            if (const auto extId = textMember(body, "id"); !extId.empty()) {
                const auto extKeyStr = std::string(extId);
                Bytes extBytes(raw.begin(), raw.end());
                if (const auto it = cutWireExtById.find(extKeyStr);
                    it != cutWireExtById.end() && it->second != extBytes) {
                    auto earlier = decodeRecord(it->second);
                    auto incoming = decodeRecord(extBytes);
                    joinImmutableRecord(Ext, earlier, incoming);
                    it->second = encodeRecord(earlier);
                } else {
                    cutWireExtById.emplace(extKeyStr, std::move(extBytes));
                }
            }
            if (store == SurvivorStoreKind::Core)
                upsertFact(scratch.db, ScratchCompare::Cut, Ext, extKey(body), raw);
            continue;
        }

        if (kind == Listen) {
            const auto listenId = std::string(id);
            Bytes listenBytes(raw.begin(), raw.end());
            if (const auto it = cutListens.find(listenId); it != cutListens.end() && it->second != listenBytes) {
                auto earlier = decodeRecord(it->second);
                auto incoming = decodeRecord(listenBytes);
                joinImmutableRecord(Listen, earlier, incoming);
                it->second = encodeRecord(earlier);
            } else {
                cutListens.emplace(listenId, std::move(listenBytes));
            }
            const auto listenBody = decodeRecord(cutListens.at(listenId));
            if (const auto occ = textMember(listenBody, "occurrence"); !occ.empty())
                cutReferencedTargets.emplace(occ);
        }
        bool isRatingContextEvidence = false;
        if (kind == Evidence) {
            const auto evBody = decodeRecord(raw);
            isRatingContextEvidence = textMember(evBody, "kind") == "rating-context/1";
        }
        const bool historyOwned = kind == History || kind == Listen
            || ((kind == Link || kind == Annotation || (kind == Evidence && !isRatingContextEvidence))
                && isCutHistoryOwner(scratch.db, std::string(owner)));
        if ((store == SurvivorStoreKind::History) != historyOwned) continue;
        upsertFact(scratch.db, ScratchCompare::Cut, kind, id, raw);
    }

    // Validate the checkpoint cut unconditionally regardless of whether Core or
    // History supplies the surviving database for comparison.
    {
        const auto stopFn = [&] { checkStop(cancelled); };
        std::map<std::string, bool> cutSectionRetired;
        std::map<std::string, Value> cutSectionHeaders;
        {
            Query sections(scratch.db, "SELECT playlist,body FROM section_row WHERE side=0 AND kind=?1",
                static_cast<RowId>(Section));
            while (sections.next()) {
                stopFn();
                const auto playlist = std::string(sections.text(0));
                auto header = decodeRecord(sections.bytes(1));
                const auto *retired = get<bool>(member(header, "retired"));
                cutSectionRetired.emplace(playlist, retired && *retired);
                cutSectionHeaders.emplace(playlist, std::move(header));
            }
        }

        const auto isCutTargetHeld = [&](std::string_view target) -> bool {
            const auto targetKind = prefix(target);
            if (targetKind == "track")
                return Query(scratch.db, "SELECT 1 FROM cut_track WHERE id=?1 LIMIT 1", target).next();
            if (targetKind == "playlist")
                return cutSectionRetired.contains(std::string(target));
            if (targetKind == "ext") {
                const auto targetStr = std::string(target);
                return cutWireExtById.contains(targetStr) || cutInertExtById.contains(targetStr)
                    || Query(scratch.db, "SELECT 1 FROM cut_passage_ext WHERE key=?1 LIMIT 1", target).next();
            }
            std::optional<RecordKind> recKind;
            try {
                recKind = recordKind(targetKind);
            } catch (const CodecError &) {
                return false;
            }
            return Query(scratch.db, "SELECT 1 FROM cut_incoming WHERE id=?1 AND kind=?2 LIMIT 1",
                target, static_cast<RowId>(*recKind)).next();
        };

        // Validate every portable order proposal unit first so proposal coverage
        // is verified before archive reconstruction and passage closure.
        std::set<std::string> cutProposalCovered;
        {
            std::vector<std::pair<std::string, std::string>> cutProposals;
            {
                Query propKeys(scratch.db,
                    "SELECT DISTINCT playlist,digest FROM proposal WHERE side=0 ORDER BY playlist,digest");
                while (propKeys.next()) {
                    stopFn();
                    cutProposals.emplace_back(std::string(propKeys.text(0)), std::string(propKeys.text(1)));
                }
            }
            for (const auto &[playlist, dig] : cutProposals) {
                stopFn();
                if (!cutSectionHeaders.contains(playlist))
                    fail(CoreErrorCode::RecoveryRequired, "Recovery proposal needs a held playlist");
                Query propRows(scratch.db, R"(SELECT seq,record_kind,body FROM proposal
                    WHERE side=0 AND playlist=?1 AND digest=?2 ORDER BY seq)", playlist, dig);
                if (!propRows.next() || propRows.integer(0) != -1 || propRows.text(1) != "header")
                    fail(CoreErrorCode::RecoveryRequired, "Recovery proposal is missing its header");
                const auto hdrPayload = decodeRecord(propRows.bytes(2));
                const auto propCarrier = recoveryCarrier(recoveryText(hdrPayload, "carrier"));
                const auto *retFlag = get<bool>(member(hdrPayload, "retired"));
                if (!retFlag)
                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal retired state");
                auto hdrBody = decodeRecord(encodeRecord(recoveryMap(hdrPayload, "body")));
                normalizeStoredHeaderDraft(hdrBody);

                std::vector<HistoricalSectionRow> orderedProposal;
                std::set<std::string> proposalIds;
                while (propRows.next()) {
                    stopFn();
                    const auto seq = propRows.integer(0);
                    const auto recKind = recoveryRecordKind(propRows.text(1));
                    const auto rowPayload = decodeRecord(propRows.bytes(2));
                    const auto &recBody = recoveryMap(rowPayload, "body");
                    collectSectionRecordIds(recKind, recBody, proposalIds);
                    orderedProposal.push_back({recKind, seq, encodeRecord(recBody)});
                }
                validatePortableProposal(propCarrier, playlist, textMember(cutSectionHeaders.at(playlist), "kind"),
                    hdrBody, *retFlag, orderedProposal, stopFn, CoreErrorCode::RecoveryRequired, isCutTargetHeld);
                cutProposalCovered.merge(proposalIds);
            }
        }

        // Validate every authoritative section-archive manifest against the cut's
        // section header, matched row count, canonical content digest, contiguous
        // current positions, row shapes, and control coordinates before projecting
        // any rows or reporting a relation.
        std::map<std::string, bool> cutRetiredHasRows;
        for (const auto &[playlist, manifest] : latestArchiveManifest) {
            stopFn();
            const auto secIt = cutSectionRetired.find(playlist);
            if (secIt == cutSectionRetired.end())
                fail(CoreErrorCode::RecoveryRequired, "Archived section has no held playlist");
            const bool isRetired = secIt->second;
            if (isRetired != manifest.retired)
                fail(CoreErrorCode::RecoveryRequired, "Archived section manifest disagrees with playlist state");

            std::vector<ArchiveSnapshotRow> orderedRows;
            if (const auto rowIt = archiveSnapshotRows.find({playlist, manifest.snapshot});
                rowIt != archiveSnapshotRows.end()) {
                orderedRows.reserve(rowIt->second.size());
                for (const auto &entry : rowIt->second)
                    orderedRows.push_back({entry.kind, entry.seq, entry.body});
            }
            if (orderedRows.size() != manifest.count)
                fail(CoreErrorCode::RecoveryRequired, "Archived section snapshot is incomplete or inconsistent");
            sortArchiveSnapshotRows(orderedRows);
            if (archiveSnapshotDigest(orderedRows) != manifest.snapshot)
                fail(CoreErrorCode::RecoveryRequired, "Archived section snapshot digest mismatch");

            std::vector<HistoricalSectionRow> unitRows;
            unitRows.reserve(orderedRows.size());
            for (const auto &entry : orderedRows)
                unitRows.push_back({entry.kind, entry.seq, entry.body});
            validateArchivedSectionRows(cutSectionHeaders.at(playlist), isRetired, unitRows,
                stopFn, CoreErrorCode::RecoveryRequired, isCutTargetHeld);
            if (isRetired) cutRetiredHasRows[playlist] = !orderedRows.empty();

            for (const auto &entry : orderedRows) {
                stopFn();
                write(scratch.db, "INSERT OR IGNORE INTO retired_row VALUES(0,?1,?2,?3,?4)",
                    playlist, static_cast<RowId>(entry.kind), entry.seq, ByteView(entry.body));
            }
        }

        // Apply the same newest-segment-first legacy untagged row precedence and
        // section retirement/reactivation transitions as own-library restore.
        struct SectionStateEntry {
            RowId segment = 0;
            bool retired = false;
        };
        std::map<std::string, std::vector<SectionStateEntry>> cutSectionStates;
        {
            Query states(scratch.db, "SELECT playlist,segment,retired FROM cut_section_state ORDER BY playlist,pos");
            while (states.next()) {
                stopFn();
                cutSectionStates[std::string(states.text(0))].push_back({states.integer(1), states.integer(2) != 0});
            }
        }
        std::map<std::string, std::set<std::string>> standardActiveOccs;
        {
            Query activeRows(scratch.db, R"(SELECT playlist,body FROM section_row
                WHERE side=0 AND kind IN (?1,?2))",
                static_cast<RowId>(Occurrence), static_cast<RowId>(Former));
            while (activeRows.next()) {
                stopFn();
                const auto playlist = std::string(activeRows.text(0));
                if (const auto secIt = cutSectionRetired.find(playlist);
                    secIt == cutSectionRetired.end() || secIt->second)
                    continue;
                const auto activeBody = decodeRecord(activeRows.bytes(1));
                const auto occId = textMember(activeBody, "id");
                if (!occId.empty()) standardActiveOccs[playlist].emplace(occId);
            }
        }

        struct LegacyOccSeen {
            RowId segment = 0;
            std::string playlist;
            RecordKind kind = Occurrence;
            RowId seq = 0;
            Bytes body;
        };
        struct LegacyCtrlSeen {
            RowId segment = 0;
            RecordKind kind = Version;
            Bytes body;
        };
        std::map<std::string, LegacyOccSeen> legacyOccSeen;
        std::map<std::pair<std::string, RowId>, LegacyCtrlSeen> legacyCtrlSeen;
        std::map<std::string, std::vector<HistoricalSectionRow>> selectedLegacyRetired;
        std::map<std::string, std::vector<ArchiveSnapshotRow>> selectedLegacyActiveFormers;

        for (auto it = legacyArchiveRows.rbegin(); it != legacyArchiveRows.rend(); ++it) {
            stopFn();
            const auto &row = *it;
            if (latestArchiveManifest.contains(row.playlist)) continue;
            const auto secIt = cutSectionRetired.find(row.playlist);
            if (secIt == cutSectionRetired.end())
                fail(CoreErrorCode::RecoveryRequired, "Archived row has no held playlist");
            const bool isRetired = secIt->second;
            const auto stateIt = cutSectionStates.find(row.playlist);

            if (!isRetired) {
                if (row.kind != Former || row.seq != -1) continue;
                if (stateIt != cutSectionStates.end()) {
                    std::optional<bool> priorRetired;
                    for (const auto &entry : stateIt->second) {
                        if (entry.segment <= row.segment) priorRetired = entry.retired;
                    }
                    if (priorRetired && *priorRetired) continue;
                }
            } else {
                if (stateIt != cutSectionStates.end()) {
                    bool superseded = false;
                    for (const auto &entry : stateIt->second) {
                        if (entry.segment > row.segment && !entry.retired) {
                            superseded = true;
                            break;
                        }
                    }
                    if (superseded) continue;
                }
                if ((row.kind == Former && row.seq != -1) || (row.kind != Former && row.seq < 0))
                    fail(CoreErrorCode::RecoveryRequired, "Invalid archived section row position");
            }

            Value rowVal;
            try {
                rowVal = decodeRecord(row.body);
                checkRecordShape(row.kind, rowVal, Carrier::Mzt, ValueProfile::Muzaiten);
                checkSemanticRecord(row.kind, rowVal);
            } catch (const CodecError &) {
                fail(CoreErrorCode::RecoveryRequired, "Invalid archived section row body");
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled) throw;
                fail(CoreErrorCode::RecoveryRequired, failure.error.detail);
            }

            if (row.kind == Occurrence || row.kind == Former) {
                const auto occId = std::string(textMember(rowVal, "id"));
                if (occId.empty())
                    fail(CoreErrorCode::RecoveryRequired, "Invalid archived occurrence identifier");
                if (!isRetired) {
                    if (const auto stdIt = standardActiveOccs.find(row.playlist);
                        stdIt != standardActiveOccs.end() && stdIt->second.contains(occId))
                        continue;
                }
                if (const auto seen = legacyOccSeen.find(occId); seen != legacyOccSeen.end()) {
                    if (seen->second.segment > row.segment) continue;
                    if (seen->second.playlist != row.playlist || seen->second.kind != row.kind
                        || seen->second.seq != row.seq || seen->second.body != row.body)
                        fail(CoreErrorCode::RecoveryRequired, "Contradictory archived occurrence");
                    continue;
                }
                legacyOccSeen.emplace(occId, LegacyOccSeen{row.segment, row.playlist, row.kind, row.seq, row.body});
            } else {
                const auto ctrlKey = std::pair{row.playlist, row.seq};
                if (const auto seen = legacyCtrlSeen.find(ctrlKey); seen != legacyCtrlSeen.end()) {
                    if (seen->second.segment > row.segment) continue;
                    if (seen->second.kind != row.kind || seen->second.body != row.body)
                        fail(CoreErrorCode::RecoveryRequired, "Contradictory archived order history");
                    continue;
                }
                legacyCtrlSeen.emplace(ctrlKey, LegacyCtrlSeen{row.segment, row.kind, row.body});
            }

            if (isRetired) {
                selectedLegacyRetired[row.playlist].push_back({row.kind, row.seq, row.body});
            } else {
                selectedLegacyActiveFormers[row.playlist].push_back({row.kind, row.seq, row.body});
            }
        }

        for (auto &[playlist, legacyFormers] : selectedLegacyActiveFormers) {
            stopFn();
            const auto &headerBody = cutSectionHeaders.at(playlist);
            const auto *sources = member(headerBody, "sources");
            const auto *srcArr = (sources && !marked(sources) && !std::holds_alternative<std::monostate>(sources->data))
                ? get<Value::Array>(sources) : nullptr;
            std::vector<ArchiveSnapshotRow> kept;
            for (auto &entry : legacyFormers) {
                const auto body = decodeRecord(entry.body);
                if (const auto *src = member(member(body, "source"), "source");
                    src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                    const auto *n = get<std::uint64_t>(src);
                    if (!n || !srcArr || *n >= srcArr->size()) continue;
                }
                kept.push_back(std::move(entry));
            }
            if (kept.empty()) continue;
            sortArchiveSnapshotRows(kept);
            std::vector<HistoricalSectionRow> unitRows;
            unitRows.reserve(kept.size());
            for (const auto &entry : kept) unitRows.push_back({entry.kind, entry.seq, entry.body});
            validateArchivedSectionRows(headerBody, false, unitRows, stopFn,
                CoreErrorCode::RecoveryRequired, isCutTargetHeld);
            for (const auto &entry : kept) {
                stopFn();
                write(scratch.db, "INSERT OR IGNORE INTO retired_row VALUES(0,?1,?2,?3,?4)",
                    playlist, static_cast<RowId>(entry.kind), entry.seq, ByteView(entry.body));
            }
        }

        // Reconcile both rowless and partial pre-manifest retired playlists
        // against verified active ancestor sections using the same identity and
        // source-coordinate rules as own-library restore.
        for (const auto &[playlist, isRetired] : cutSectionRetired) {
            stopFn();
            if (latestArchiveManifest.contains(playlist) || !isRetired) continue;
            std::vector<LegacyActiveAncestor> activeAncestors;
            {
                Query ancSecs(scratch.db, R"(SELECT section_id,header FROM cut_ancestor_section
                    WHERE playlist=?1 AND retired=0 ORDER BY section_id DESC)", playlist);
                while (ancSecs.next()) {
                    stopFn();
                    LegacyActiveAncestor anc;
                    anc.header = decodeRecord(ancSecs.bytes(1));
                    Query ancRows(scratch.db, R"(SELECT kind,row_id,body FROM cut_ancestor_row
                        WHERE section_id=?1 ORDER BY seq)", ancSecs.integer(0));
                    while (ancRows.next()) {
                        stopFn();
                        const auto rk = static_cast<RecordKind>(ancRows.integer(0));
                        const auto raw = ancRows.bytes(2);
                        RetiredSourceRow entry{rk, std::string(ancRows.text(1)), {raw.begin(), raw.end()}};
                        if (rk == Occurrence) anc.occurrences.push_back(std::move(entry));
                        else if (rk == Former) anc.formers.push_back(std::move(entry));
                        else anc.controls.push_back(std::move(entry));
                    }
                    activeAncestors.push_back(std::move(anc));
                }
            }
            std::vector<HistoricalSectionRow> unitRows;
            if (const auto it = selectedLegacyRetired.find(playlist); it != selectedLegacyRetired.end())
                unitRows = std::move(it->second);
            auto &cutHeader = cutSectionHeaders.at(playlist);
            const bool headerChanged = reconstructLegacyRetiredArchive(playlist, cutHeader, unitRows,
                activeAncestors, cutReferencedTargets, cutProposalCovered, stopFn,
                CoreErrorCode::RecoveryRequired, isCutTargetHeld);
            if (headerChanged) {
                const auto updatedHeader = encodeRecord(cutHeader);
                write(scratch.db, "UPDATE section_row SET body=?2 WHERE side=0 AND playlist=?1 AND kind=?3",
                    playlist, ByteView(updatedHeader), static_cast<RowId>(Section));
            }
            cutRetiredHasRows[playlist] = !unitRows.empty();
            for (const auto &entry : unitRows) {
                stopFn();
                write(scratch.db, "INSERT OR IGNORE INTO retired_row VALUES(0,?1,?2,?3,?4)",
                    playlist, static_cast<RowId>(entry.kind), entry.seq, ByteView(entry.body));
            }
        }

        std::set<std::string> cutCovered = cutProposalCovered;
        std::set<std::string> cutHeldOccurrences;
        {
            Query secRows(scratch.db, "SELECT kind,body FROM section_row WHERE side=0 AND kind<>?1",
                static_cast<RowId>(Section));
            while (secRows.next()) {
                stopFn();
                const auto rk = static_cast<RecordKind>(secRows.integer(0));
                const auto decoded = decodeRecord(secRows.bytes(1));
                collectSectionRecordIds(rk, decoded, cutCovered);
                if (rk == Occurrence || rk == Former) {
                    if (const auto occId = textMember(decoded, "id"); !occId.empty())
                        cutHeldOccurrences.emplace(occId);
                }
            }
            Query retRows(scratch.db, "SELECT kind,body FROM retired_row WHERE side=0");
            while (retRows.next()) {
                stopFn();
                const auto rk = static_cast<RecordKind>(retRows.integer(0));
                const auto decoded = decodeRecord(retRows.bytes(1));
                collectSectionRecordIds(rk, decoded, cutCovered);
                if (rk == Occurrence || rk == Former) {
                    if (const auto occId = textMember(decoded, "id"); !occId.empty())
                        cutHeldOccurrences.emplace(occId);
                }
            }
        }

        {
            std::map<std::string, std::string> checkedListenWitnesses;
            for (const auto &[listenId, occId] : cutListenWitnesses) {
                stopFn();
                const auto listenIt = cutListens.find(listenId);
                if (listenIt == cutListens.end())
                    fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence has no held listen");
                const auto listenBody = decodeRecord(listenIt->second);
                const auto *standard = member(listenBody, "occurrence");
                if (standard && !marked(standard) && asText(*standard) != occId)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence disagrees with the standard listen");
                if (!cutHeldOccurrences.contains(occId))
                    fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence has no held place");
                const auto [seenIt, seenInserted] = checkedListenWitnesses.try_emplace(listenId, occId);
                if (!seenInserted && seenIt->second != occId)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery listen has contradictory occurrence witnesses");
                if (store == SurvivorStoreKind::History) {
                    write(scratch.db, "INSERT OR IGNORE INTO listen_fallback VALUES(0,?1,?2)",
                        listenId, occId);
                }
            }
        }

        for (const auto &[key, sec] : cutHistoricalSections) {
            stopFn();
            if (!cutSectionHeaders.contains(key.second))
                fail(CoreErrorCode::RecoveryRequired, "Recovery historical section needs a held playlist");
            std::vector<HistoricalSectionRow> ordered;
            ordered.reserve(sec.rowsBySeq.size());
            for (const auto &[seq, row] : sec.rowsBySeq)
                ordered.push_back({row.kind, seq, row.rawBody});
            if (ordered.empty()
                || textMember(decodeRecord(ordered.front().body), "kind") != textMember(cutSectionHeaders.at(key.second), "kind"))
                fail(CoreErrorCode::RecoveryRequired, "Recovery historical section header disagrees with playlist kind");
            validateHistoricalSection(sec.carrier, key.second, ordered, stopFn,
                CoreErrorCode::RecoveryRequired, isCutTargetHeld);
        }

        std::set<std::string> cutNeededSectionTargets;
        std::set<std::pair<Carrier, std::string>> visitedCutWireExt;
        std::set<std::pair<Carrier, std::string>> visitedCutInertExt;
        std::set<std::pair<Carrier, std::string>> visitedCutPassageExt;
        for (const auto &[extId, passRaw] : cutPassageExtById) {
            if (const auto wireIt = cutWireExtById.find(extId);
                wireIt != cutWireExtById.end() && wireIt->second != passRaw) {
                try {
                    auto earlier = decodeRecord(wireIt->second);
                    auto incoming = decodeRecord(passRaw);
                    joinImmutableRecord(Ext, earlier, incoming);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Contradictory recovery passage extension: ") + error.what());
                }
            }
        }
        std::function<void(Carrier, const Value &)> checkCutExt = [&](Carrier passageCarrier, const Value &extBody) {
            for (const auto &targetVal : items(member(extBody, "about"))) {
                stopFn();
                const auto target = std::string(asText(targetVal));
                const auto kind = prefix(target);
                if (!carrierRequiresTarget(passageCarrier, kind)) continue;
                if (oneOf(kind, "occurrence|version|revision|proposal|episode")) {
                    cutNeededSectionTargets.insert(target);
                    continue;
                }
                if (kind == "ext") {
                    bool found = false;
                    if (const auto wireIt = cutWireExtById.find(target); wireIt != cutWireExtById.end()) {
                        found = true;
                        if (visitedCutWireExt.emplace(passageCarrier, target).second)
                            checkCutExt(passageCarrier, decodeRecord(wireIt->second));
                    }
                    if (const auto inertIt = cutInertExtById.find(target);
                        inertIt != cutInertExtById.end() && !inertIt->second.empty()) {
                        found = true;
                        if (visitedCutInertExt.emplace(passageCarrier, target).second) {
                            for (const auto &rawBody : inertIt->second)
                                checkCutExt(passageCarrier, decodeRecord(rawBody));
                        }
                    }
                    Query passExt(scratch.db, "SELECT body FROM cut_passage_ext WHERE key=?1 LIMIT 1", target);
                    if (passExt.next()) {
                        found = true;
                        const auto raw = passExt.bytes(0);
                        const Bytes copy(raw.begin(), raw.end());
                        if (visitedCutPassageExt.emplace(passageCarrier, target).second)
                            checkCutExt(passageCarrier, decodeRecord(copy));
                    }
                    if (!found) {
                        fail(CoreErrorCode::RecoveryRequired,
                            "Checkpoint cut extension targets an extension absent from the checkpoint");
                    }
                    continue;
                }
                if (kind == "playlist") {
                    if (!cutSectionRetired.contains(target))
                        fail(CoreErrorCode::RecoveryRequired,
                            "Checkpoint cut extension targets a playlist absent from the checkpoint");
                    continue;
                }
                if (kind == "track") {
                    if (!Query(scratch.db, "SELECT 1 FROM cut_track WHERE id=?1 LIMIT 1", target).next())
                        fail(CoreErrorCode::RecoveryRequired,
                            "Checkpoint cut extension targets a track absent from the checkpoint");
                    continue;
                }
                std::optional<RecordKind> recKind;
                try {
                    recKind = recordKind(kind);
                } catch (const CodecError &) {
                    recKind.reset();
                }
                if (!recKind || !Query(scratch.db, "SELECT 1 FROM cut_incoming WHERE id=?1 AND kind=?2 LIMIT 1",
                        target, static_cast<RowId>(*recKind)).next()) {
                    fail(CoreErrorCode::RecoveryRequired,
                        "Checkpoint cut extension targets a record absent from the checkpoint");
                }
            }
        };
        {
            Query passageRows(scratch.db, "SELECT body FROM passage WHERE side=0 ORDER BY digest,seq");
            while (passageRows.next()) {
                stopFn();
                const auto payload = decodeRecord(passageRows.bytes(0));
                const auto passageCarrier = recoveryPassageCarrier(recoveryText(payload, "carrier"));
                const auto &extBody = recoveryMap(payload, "body");
                if (const auto extId = textMember(extBody, "id"); !extId.empty())
                    visitedCutPassageExt.emplace(passageCarrier, std::string(extId));
                checkCutExt(passageCarrier, extBody);
            }
        }

        std::set<std::string> cutUncovered;
        for (const auto &target : cutNeededSectionTargets) {
            if (!cutCovered.contains(target)) cutUncovered.insert(target);
        }
        if (!cutUncovered.empty() && !cutHistoricalSections.empty()) {
            using HistKey = std::pair<std::string, std::string>;
            std::vector<HistKey> orderedKeys;
            orderedKeys.reserve(cutHistoricalSections.size());
            for (const auto &[key, _] : cutHistoricalSections) orderedKeys.push_back(key);
            std::ranges::sort(orderedKeys, [&](const HistKey &a, const HistKey &b) {
                const auto &sa = cutHistoricalSections.at(a);
                const auto &sb = cutHistoricalSections.at(b);
                if (sa.maxSegment != sb.maxSegment) return sa.maxSegment > sb.maxSegment;
                return a < b;
            });
            for (const auto &key : orderedKeys) {
                stopFn();
                if (cutUncovered.empty()) break;
                const auto &sec = cutHistoricalSections.at(key);
                bool coversNeeded = false;
                for (const auto &recId : sec.definedIds) {
                    if (cutUncovered.contains(recId)) {
                        coversNeeded = true;
                        break;
                    }
                }
                if (!coversNeeded) continue;
                for (const auto &[seq, row] : sec.rowsBySeq) {
                    write(scratch.db, R"(INSERT INTO historical_section VALUES(0,?1,?2,?3,?4,?5)
                        ON CONFLICT(side,digest,seq) DO UPDATE SET playlist=excluded.playlist,
                        record_kind=excluded.record_kind,body=excluded.body)",
                        key.second, key.first, seq, recordName(row.kind), ByteView(row.payloadBytes));
                }
                for (const auto &recId : sec.definedIds) cutUncovered.erase(recId);
            }
        }
        if (!cutUncovered.empty()) {
            // Verified standard active ancestor sections from earlier segments
            // satisfy passage closure with the same eligibility as own-library restore.
            Query ancSecs(scratch.db, R"(SELECT section_id,playlist,header FROM cut_ancestor_section
                WHERE retired=0 ORDER BY section_id DESC)");
            while (ancSecs.next() && !cutUncovered.empty()) {
                stopFn();
                const auto ancPlaylist = std::string(ancSecs.text(1));
                const auto hdrIt = cutSectionHeaders.find(ancPlaylist);
                if (hdrIt == cutSectionHeaders.end()) continue;
                const auto ancHeaderView = ancSecs.bytes(2);
                const Bytes ancHeaderRaw(ancHeaderView.begin(), ancHeaderView.end());
                const auto ancHeader = decodeRecord(ancHeaderRaw);
                if (textMember(ancHeader, "kind") != textMember(hdrIt->second, "kind")) continue;
                if (cutSectionRetired.at(ancPlaylist) && !cutRetiredHasRows[ancPlaylist]
                    && textMember(hdrIt->second, "revision") == textMember(ancHeader, "revision"))
                    continue;

                std::vector<HistoricalSectionRow> ancRows;
                ancRows.push_back({Section, 0, ancHeaderRaw});
                std::set<std::string> ancIds;
                Query ancRowQuery(scratch.db, R"(SELECT seq,kind,body FROM cut_ancestor_row
                    WHERE section_id=?1 ORDER BY seq)", ancSecs.integer(0));
                while (ancRowQuery.next()) {
                    stopFn();
                    const auto rk = static_cast<RecordKind>(ancRowQuery.integer(1));
                    const auto raw = ancRowQuery.bytes(2);
                    const Bytes bodyBytes(raw.begin(), raw.end());
                    collectSectionRecordIds(rk, decodeRecord(bodyBytes), ancIds);
                    ancRows.push_back({rk, ancRowQuery.integer(0) + 1, bodyBytes});
                }
                bool coversNeeded = false;
                for (const auto &recId : ancIds) {
                    if (cutUncovered.contains(recId)) {
                        coversNeeded = true;
                        break;
                    }
                }
                if (!coversNeeded) continue;
                validateHistoricalSection(Carrier::Mlb, ancPlaylist, ancRows, stopFn,
                    CoreErrorCode::RecoveryRequired, isCutTargetHeld);
                for (const auto &recId : ancIds) cutUncovered.erase(recId);
            }
        }
        if (!cutUncovered.empty()) {
            fail(CoreErrorCode::RecoveryRequired,
                "Checkpoint cut extension targets a section record absent from the checkpoint");
        }
    }
    tx.commit();
}

void collectCoreSurvivor(const Database &core, int version, ScratchCompare &scratch,
    std::uint64_t survivorFrontier, std::uint64_t cutCoreFrontier, std::string_view coreOrigin,
    std::optional<GenreSettings> &survGenreSettings, const std::function<bool()> &cancelled)
{
    if (version >= genreSettingsSchemaVersion)
        survGenreSettings = readGenreSettings(core);
    const auto stopFn = [&] { checkStop(cancelled); };
    Transaction tx(scratch.db);

    // Collect sections first so top-level extension retention uses only standard
    // wire places and controls (excluding archived private formers and retired rows),
    // matching CheckpointInventory's effective projection.
    std::set<std::string> survCoveredTargets;
    if (version >= playlistSchemaVersion) {
        const auto sectionSql = version >= queueSchemaVersion
            ? R"(SELECT p.playlist_rid,i.public_id,p.retired,p.header,
                q.role,q.queue_key,q.name,q.current_index,q.play_next_index,q.source_kind,q.source_playlist,
                q.source_name,q.saved_at,q.ring_seq,q.radio_session,p.kind
                FROM playlist p JOIN identity i ON i.rid=p.playlist_rid LEFT JOIN ops_queue_doc q USING(playlist_rid))"
            : R"(SELECT p.playlist_rid,i.public_id,p.retired,p.header,
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,p.kind
                FROM playlist p JOIN identity i ON i.rid=p.playlist_rid)";
        Query sections(core, sectionSql);
        while (sections.next()) {
            stopFn();
            const auto row = sections.integer(0);
            const auto playlist = std::string(sections.text(1));
            const bool retired = sections.integer(2) != 0;
            auto header = portableBundleSection(decodeRecord(sections.bytes(3)), retired);
            if (textMember(header, "kind") != sections.text(15))
                fail(CoreErrorCode::RecoveryRequired, "Playlist document kind disagrees with its header");
            addQueueMetadata(header, sections);
            const auto headerBytes = encodeRecord(header);
            write(scratch.db, "INSERT INTO section_row VALUES(1,?1,?2,0,'',?3)",
                playlist, static_cast<RowId>(Section), ByteView(headerBytes));
            write(scratch.db, "INSERT OR IGNORE INTO surv_wire_target VALUES(?1)", playlist);

            if (retired) {
                Query places(core, R"(SELECT o.current,o.place,i.public_id,o.body
                    FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1)", row);
                while (places.next()) {
                    stopFn();
                    const auto kind = places.integer(0) ? Occurrence : Former;
                    const auto occId = places.text(2);
                    const auto rawBody = places.bytes(3);
                    Value occBody;
                    try {
                        occBody = decodeRecord(rawBody);
                    } catch (const CodecError &error) {
                        fail(CoreErrorCode::RecoveryRequired,
                            std::string("Invalid playlist occurrence body: ") + error.what());
                    }
                    if (occId.empty() || textMember(occBody, "id") != occId)
                        fail(CoreErrorCode::RecoveryRequired, "Playlist occurrence body disagrees with its identity");
                    survCoveredTargets.emplace(occId);
                    write(scratch.db, "INSERT OR IGNORE INTO retired_row VALUES(1,?1,?2,?3,?4)",
                        playlist, static_cast<RowId>(kind), places.null(1) ? RowId(-1) : places.integer(1), rawBody);
                }
                Query revisions(core, "SELECT seq,kind,body,record_id FROM playlist_history WHERE playlist_rid=?1", row);
                while (revisions.next()) {
                    stopFn();
                    const auto kind = recordKind(revisions.text(1));
                    const auto rawBody = revisions.bytes(2);
                    if (!revisions.null(3)) survCoveredTargets.emplace(revisions.text(3));
                    if (kind == Trace) collectSectionRecordIds(Trace, decodeRecord(rawBody), survCoveredTargets);
                    write(scratch.db, "INSERT OR IGNORE INTO retired_row VALUES(1,?1,?2,?3,?4)",
                        playlist, static_cast<RowId>(kind), revisions.integer(0), rawBody);
                }
            } else {
                const auto part = partitionActiveSectionRows(core, row, header, stopFn);
                for (const auto &placeRow : part.wirePlaces) {
                    write(scratch.db, "INSERT OR IGNORE INTO surv_wire_target VALUES(?1)", placeRow.id);
                    survCoveredTargets.insert(placeRow.id);
                    write(scratch.db, "INSERT INTO section_row VALUES(1,?1,?2,?3,?4,?5)",
                        playlist, static_cast<RowId>(placeRow.kind), placeRow.seq,
                        placeRow.kind == Former ? std::string_view(placeRow.id) : std::string_view{},
                        ByteView(placeRow.body));
                }
                for (const auto &formerRow : part.archivedFormers) {
                    survCoveredTargets.insert(formerRow.id);
                    write(scratch.db, "INSERT OR IGNORE INTO retired_row VALUES(1,?1,?2,-1,?3)",
                        playlist, static_cast<RowId>(Former), ByteView(formerRow.body));
                }
                for (const auto &ctrlRow : part.wireControls) {
                    if (!ctrlRow.id.empty()) {
                        write(scratch.db, "INSERT OR IGNORE INTO surv_wire_target VALUES(?1)", ctrlRow.id);
                        survCoveredTargets.insert(ctrlRow.id);
                    }
                    if (ctrlRow.kind == Trace) {
                        const auto body = decodeRecord(ctrlRow.body);
                        for (const auto &episode : items(member(body, "episodes"))) {
                            if (const auto epId = textMember(episode, "id"); !epId.empty()) {
                                write(scratch.db, "INSERT OR IGNORE INTO surv_wire_target VALUES(?1)", epId);
                                survCoveredTargets.emplace(epId);
                            }
                        }
                    }
                    write(scratch.db, "INSERT INTO section_row VALUES(1,?1,?2,?3,'',?4)",
                        playlist, static_cast<RowId>(ctrlRow.kind), ctrlRow.seq, ByteView(ctrlRow.body));
                }
            }
        }
    }

    {
        Query tracks(core, R"(SELECT DISTINCT i.public_id FROM ext_about a JOIN track t ON t.track_rid=a.target_rid
            JOIN identity i ON i.rid=t.track_rid)");
        while (tracks.next()) {
            stopFn();
            write(scratch.db, "INSERT OR IGNORE INTO surv_wire_target VALUES(?1)", tracks.text(0));
        }
    }

    Query records(core, R"(SELECT r.kind,i.public_id,r.body FROM record r
        CROSS JOIN identity i ON i.rid=r.rid ORDER BY r.rid)");
    while (records.next()) {
        stopFn();
        const auto kind = recordKind(records.text(0));
        if (kind <= Header || kind >= Section) continue;
        const auto id = records.text(1);
        const auto raw = records.bytes(2);
        if (kind == Evidence) {
            const auto body = decodeRecord(raw);
            if (textMember(body, "kind") == "org.muzaiten.delivery-obligation/1") continue;
        }
        if (kind == Ext) {
            const auto body = decodeRecord(raw);
            if (isRecoveryOrDeliveryExt(body)) continue;
            const auto key = extKey(body);
            upsertFact(scratch.db, ScratchCompare::Survivor, Ext, key, raw);
            for (const auto &target : items(member(body, "about")))
                write(scratch.db, "INSERT OR IGNORE INTO surv_ext_target VALUES(?1,?2)", key, asText(target));
            continue;
        }
        upsertFact(scratch.db, ScratchCompare::Survivor, kind, id, raw);
    }

    // Match CheckpointInventory's recursive extension pruning when Core has not
    // advanced beyond the cut, and suppress pre-cut extension bodies already
    // protected identically as portable passages even after unrelated Core edits.
    if (survivorFrontier <= cutCoreFrontier) {
        scratch.db.exec(R"(WITH RECURSIVE missing(key) AS (
            SELECT e.key FROM surv_ext_target e WHERE
                e.target NOT GLOB 'listener_*' AND e.target NOT GLOB 'origin_*'
                AND e.target NOT GLOB 'edit_*' AND e.target NOT GLOB 'run_*'
                AND NOT EXISTS(SELECT 1 FROM fact f WHERE f.side=1 AND f.key=e.target)
                AND NOT EXISTS(SELECT 1 FROM surv_wire_target w WHERE w.id=e.target)
                AND NOT EXISTS(SELECT 1 FROM cut_target c WHERE c.id=e.target)
            UNION SELECT e.key FROM surv_ext_target e JOIN missing m ON e.target=m.key
        ) DELETE FROM fact WHERE side=1 AND kind=18 AND key IN (SELECT key FROM missing)
            AND NOT EXISTS(SELECT 1 FROM fact c WHERE c.side=0 AND c.kind=18 AND c.key=fact.key))");
    }
    scratch.db.exec(R"(DELETE FROM fact WHERE side=1 AND kind=18
        AND NOT EXISTS(SELECT 1 FROM fact c WHERE c.side=0 AND c.kind=18 AND c.key=fact.key)
        AND EXISTS(SELECT 1 FROM cut_passage_ext p WHERE p.key=fact.key AND p.body=fact.body))");

    Query trust(core, R"(SELECT i.public_id,t.basis FROM principal_trust t
        JOIN identity i ON t.origin_rid=i.rid ORDER BY i.public_id,t.basis)");
    while (trust.next()) {
        stopFn();
        write(scratch.db, "INSERT OR IGNORE INTO trust_entry VALUES(1,?1,?2)", trust.text(0), trust.text(1));
    }

    if (version >= portableProvenanceSchemaVersion) {
        (void)coreOrigin;
        const auto survInertExtById = loadInertExtensionsById(core, stopFn);
        std::set<std::string> survUsedInertExtIds;
        std::set<std::string> survPassageSectionTargets;
        std::set<std::pair<Carrier, std::string>> survVisitedExt;
        std::set<std::pair<Carrier, std::string>> survVisitedInertExt;
        std::function<void(Carrier, const Value &)> collectSurvPassageTargets = [&](Carrier passageCarrier, const Value &extBody) {
            for (const auto &target : items(member(extBody, "about"))) {
                stopFn();
                const auto targetId = std::string(asText(target));
                const auto kind = prefix(targetId);
                if (!carrierRequiresTarget(passageCarrier, kind)) continue;
                if (oneOf(kind, "occurrence|version|revision|proposal|episode")) {
                    survPassageSectionTargets.insert(targetId);
                } else if (kind == "ext") {
                    Query extRow(core, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                        WHERE i.public_id=?1 AND r.kind='ext')", targetId);
                    if (extRow.next()) {
                        if (survVisitedExt.emplace(passageCarrier, targetId).second)
                            collectSurvPassageTargets(passageCarrier, decodeRecord(extRow.bytes(0)));
                    }
                    const auto inertIt = survInertExtById.find(targetId);
                    if (inertIt != survInertExtById.end() && !inertIt->second.empty()) {
                        survUsedInertExtIds.insert(targetId);
                        if (survVisitedInertExt.emplace(passageCarrier, targetId).second) {
                            for (const auto &inertEntry : inertIt->second) {
                                stopFn();
                                Value inertBody;
                                (void)validateInertExtensionRecord(inertEntry, targetId, inertBody,
                                    CoreErrorCode::RecoveryRequired);
                                collectSurvPassageTargets(passageCarrier, inertBody);
                            }
                        }
                    }
                }
            }
        };
        std::map<std::string, Bytes> survPassageExtById;
        Query passages(core, R"(SELECT p.digest,lower(hex(p.digest)),s.carrier,s.scope,p.seq,p.body,s.digest
            FROM ops_portable_extension_source p
            LEFT JOIN ops_portable_scope s USING(digest)
            ORDER BY p.digest,p.seq)");
        while (passages.next()) {
            stopFn();
            const auto digHex = std::string(passages.text(1));
            if (passages.type(0) != SQLITE_BLOB || passages.bytes(0).size() != 32 || !validLowerHexDigest(digHex))
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has an invalid scoped passage digest");
            if (passages.null(6) || passages.type(2) != SQLITE_TEXT || passages.type(3) != SQLITE_BLOB)
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has a scoped passage missing its source scope");
            const auto carrierName = passages.text(2);
            const auto passageCarrier = recoveryPassageCarrier(carrierName);
            if (passages.type(4) != SQLITE_INTEGER)
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has an invalid scoped passage sequence");
            if (passages.type(5) != SQLITE_BLOB)
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has an invalid scoped passage body");
            const auto seq = passages.integer(4);
            Value scopeVal, passageBody;
            try {
                scopeVal = decodeRecord(passages.bytes(3));
                passageBody = decodeRecord(passages.bytes(5));
            } catch (const CodecError &error) {
                fail(CoreErrorCode::RecoveryRequired,
                    std::string("Surviving store has an invalid scoped passage: ") + error.what());
            }
            validateRecoveryPassageFields(passageCarrier, seq, scopeVal, passageBody, CoreErrorCode::RecoveryRequired);
            if (const auto extId = textMember(passageBody, "id"); !extId.empty()) {
                const auto key = std::string(extId);
                const auto passRaw = encodeRecord(passageBody);
                auto [passIt, passInserted] = survPassageExtById.try_emplace(key, passRaw);
                if (!passInserted && passIt->second != passRaw) {
                    try {
                        auto earlier = decodeRecord(passIt->second);
                        auto incoming = decodeRecord(passRaw);
                        joinImmutableRecord(Ext, earlier, incoming);
                        passIt->second = encodeRecord(earlier);
                    } catch (const CodecError &error) {
                        fail(CoreErrorCode::RecoveryRequired,
                            std::string("Contradictory recovery passage extension: ") + error.what());
                    }
                }
                Query wireExt(core, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                    WHERE i.public_id=?1 AND r.kind='ext')", key);
                if (wireExt.next() && !std::ranges::equal(wireExt.bytes(0), ByteView(passIt->second))) {
                    try {
                        auto held = decodeRecord(wireExt.bytes(0));
                        auto incoming = decodeRecord(passIt->second);
                        joinImmutableRecord(Ext, held, incoming);
                    } catch (const CodecError &error) {
                        fail(CoreErrorCode::RecoveryRequired,
                            std::string("Contradictory recovery passage extension: ") + error.what());
                    }
                }
                survVisitedExt.emplace(passageCarrier, key);
            }
            auto value = object();
            setMember(value, "digest", stringValue(digHex));
            setMember(value, "carrier", stringValue(carrierName));
            setMember(value, "scope", std::move(scopeVal));
            setMember(value, "sequence", signedValue(seq));
            collectSurvPassageTargets(passageCarrier, passageBody);
            setMember(value, "body", std::move(passageBody));
            const auto encoded = encodeRecord(value);
            write(scratch.db, R"(INSERT INTO passage VALUES(1,?1,?2,?3)
                ON CONFLICT(side,digest,seq) DO UPDATE SET body=excluded.body)",
                digHex, seq, ByteView(encoded));
        }

        for (const auto &extId : survUsedInertExtIds) {
            stopFn();
            for (const auto &inert : survInertExtById.at(extId)) {
                stopFn();
                Value inertBody;
                const auto format = validateInertExtensionRecord(inert, extId, inertBody,
                    CoreErrorCode::RecoveryRequired);
                auto value = object();
                setMember(value, "digest", stringValue(inert.digestHex));
                setMember(value, "carrier", stringValue(strictCarrierName(format, true)));
                setMember(value, "sequence", signedValue(inert.seq));
                setMember(value, "body", std::move(inertBody));
                const auto encoded = encodeRecord(value);
                write(scratch.db, R"(INSERT INTO inert_ext VALUES(1,?1,?2,?3)
                    ON CONFLICT(side,digest,seq) DO UPDATE SET body=excluded.body)",
                    inert.digestHex, inert.seq, ByteView(encoded));
            }
        }

        if (Query(core, R"(SELECT 1 FROM ops_portable_proposal_record r
                WHERE NOT EXISTS(SELECT 1 FROM ops_portable_proposal p
                    WHERE p.playlist_rid=r.playlist_rid AND p.digest=r.digest) LIMIT 1)").next())
            fail(CoreErrorCode::RecoveryRequired, "Surviving store has an order proposal record without a header");
        const auto proposalSql = version >= restoreProposalSchemaVersion
            ? R"(SELECT i.public_id,lower(hex(p.digest)),p.header,p.retired,c.carrier,p.playlist_rid,
                    p.digest,CASE WHEN g.segment IS NOT NULL THEN lower(hex(g.segment)) END,g.segment
                FROM ops_portable_proposal p LEFT JOIN identity i ON i.rid=p.playlist_rid
                LEFT JOIN ops_portable_proposal_carrier c USING(playlist_rid,digest)
                LEFT JOIN ops_portable_proposal_segment g USING(playlist_rid,digest))"
            : R"(SELECT i.public_id,lower(hex(p.digest)),p.header,p.retired,imp.carrier,p.playlist_rid,
                    p.digest,CASE WHEN g.segment IS NOT NULL THEN lower(hex(g.segment)) END,g.segment
                FROM ops_portable_proposal p LEFT JOIN identity i ON i.rid=p.playlist_rid
                LEFT JOIN ops_portable_import imp ON imp.digest=p.digest
                LEFT JOIN ops_portable_proposal_segment g USING(playlist_rid,digest))";
        Query proposals(core, proposalSql);
        while (proposals.next()) {
            stopFn();
            if (proposals.null(0))
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has an order proposal without a playlist identity");
            const auto playlist = proposals.text(0);
            const auto dig = proposals.text(1);
            if (proposals.type(6) != SQLITE_BLOB || proposals.bytes(6).size() != 32 || !validLowerHexDigest(dig))
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has an invalid order proposal digest");
            if (!proposals.null(7)
                && (proposals.type(8) != SQLITE_BLOB || proposals.bytes(8).size() != 32
                    || !validLowerHexDigest(proposals.text(7))))
                fail(CoreErrorCode::RecoveryRequired, "Surviving store has an invalid order proposal segment digest");
            const auto makePayload = [&](std::string_view recKind, RowId seq, ByteView body) {
                auto value = object();
                setMember(value, "digest", stringValue(dig));
                setMember(value, "record", stringValue(recKind));
                setMember(value, "sequence", signedValue(seq));
                setMember(value, "body", decodeRecord(body));
                return value;
            };
            auto headerBody = decodeRecord(proposals.bytes(2));
            normalizeStoredHeaderDraft(headerBody);
            auto header = object();
            setMember(header, "digest", stringValue(dig));
            setMember(header, "record", stringValue("header"));
            setMember(header, "sequence", signedValue(-1));
            setMember(header, "body", std::move(headerBody));
            setMember(header, "retired", Value{proposals.integer(3) != 0});
            if (!proposals.null(4)) {
                if (proposals.type(4) != SQLITE_INTEGER)
                    fail(CoreErrorCode::RecoveryRequired, "Surviving store has an invalid order proposal carrier");
                const auto carrier = strictCarrierValue(proposals.integer(4), false, CoreErrorCode::RecoveryRequired);
                setMember(header, "carrier", stringValue(strictCarrierName(carrier, false)));
            }
            if (!proposals.null(7)) setMember(header, "segment", stringValue(proposals.text(7)));
            const auto headerBytes = encodeRecord(header);
            write(scratch.db, R"(INSERT INTO proposal VALUES(1,?1,?2,-1,'header',?3)
                ON CONFLICT(side,playlist,digest,seq) DO UPDATE SET body=excluded.body)",
                playlist, dig, ByteView(headerBytes));

            Query rows(core, R"(SELECT kind,seq,body FROM ops_portable_proposal_record
                WHERE playlist_rid=?1 AND digest=?2 ORDER BY seq)",
                proposals.integer(5), proposals.bytes(6));
            while (rows.next()) {
                stopFn();
                const auto recKind = recordKind(rows.text(0));
                const auto rawBody = rows.bytes(2);
                collectSectionRecordIds(recKind, decodeRecord(rawBody), survCoveredTargets);
                auto rowVal = makePayload(rows.text(0), rows.integer(1), rawBody);
                const auto encoded = encodeRecord(rowVal);
                write(scratch.db, R"(INSERT INTO proposal VALUES(1,?1,?2,?3,?4,?5)
                    ON CONFLICT(side,playlist,digest,seq) DO UPDATE SET record_kind=excluded.record_kind,
                    body=excluded.body)",
                    playlist, dig, rows.integer(1), rows.text(0), ByteView(encoded));
            }
        }

        std::set<std::string> survUncovered;
        for (const auto &target : survPassageSectionTargets) {
            if (!survCoveredTargets.contains(target)) survUncovered.insert(target);
        }
        for (const auto &sec : collectProtectedHistoricalSections(core, std::move(survUncovered), stopFn)) {
            stopFn();
            for (const auto &row : sec.rows) {
                stopFn();
                auto value = object();
                setMember(value, "digest", stringValue(sec.digestHex));
                setMember(value, "carrier", stringValue(strictCarrierName(sec.carrier, false)));
                setMember(value, "record", stringValue(recordName(row.kind)));
                setMember(value, "sequence", signedValue(row.seq));
                setMember(value, "body", decodeRecord(row.body));
                const auto encoded = encodeRecord(value);
                write(scratch.db, R"(INSERT INTO historical_section VALUES(1,?1,?2,?3,?4,?5)
                    ON CONFLICT(side,digest,seq) DO UPDATE SET playlist=excluded.playlist,
                    record_kind=excluded.record_kind,body=excluded.body)",
                    sec.playlistId, sec.digestHex, row.seq, recordName(row.kind), ByteView(encoded));
            }
        }
    }
    tx.commit();
}

void collectHistorySurvivor(const Database &history, int version, ScratchCompare &scratch,
    const std::function<bool()> &cancelled)
{
    Transaction tx(scratch.db);
    Query records(history, R"(SELECT r.kind,i.public_id,r.body FROM history_record r
        CROSS JOIN history_identity i ON i.rid=r.rid ORDER BY r.rid)");
    while (records.next()) {
        checkStop(cancelled);
        const auto kind = recordKind(records.text(0));
        if (kind <= Header || kind >= Section) continue;
        upsertFact(scratch.db, ScratchCompare::Survivor, kind, records.text(1), records.bytes(2));
    }
    if (version >= static_cast<int>(recoveryOccurrenceHistorySchemaVersion)) {
        Query witnesses(history, "SELECT listen,occurrence FROM history_recovery_occurrence ORDER BY listen");
        while (witnesses.next()) {
            checkStop(cancelled);
            write(scratch.db, R"(INSERT INTO listen_fallback VALUES(1,?1,?2)
                ON CONFLICT(side,listen_id) DO UPDATE SET occurrence=excluded.occurrence)",
                witnesses.text(0), witnesses.text(1));
        }
    }
    if (version >= static_cast<int>(runtimeHistorySchemaVersion)) {
        Query events(history, R"(SELECT sequence,event_id,kind,body FROM history_runtime
            WHERE kind IN ('play-event/1','org.muzaiten.queue-removal/1','org.muzaiten.radio-pick/1',
                'org.muzaiten.forget-behavior/1') ORDER BY sequence)");
        while (events.next()) {
            checkStop(cancelled);
            const auto bytes = events.bytes(3);
            const auto parsed = QJsonDocument::fromJson(QByteArray(
                reinterpret_cast<const char *>(bytes.data()), static_cast<qsizetype>(bytes.size())));
            if (!parsed.isObject())
                fail(CoreErrorCode::RecoveryRequired, "Surviving History contains malformed runtime JSON");
            const auto clean = QJsonDocument(checkpointEventBody(parsed.object())).toJson(QJsonDocument::Compact);
            const ByteView view(reinterpret_cast<const std::uint8_t *>(clean.constData()),
                static_cast<std::size_t>(clean.size()));
            write(scratch.db, R"(INSERT INTO runtime_event VALUES(1,?1,?2,?3,?4)
                ON CONFLICT(side,event_id) DO UPDATE SET seq=excluded.seq,kind=excluded.kind,body=excluded.body)",
                events.text(1), events.integer(0), events.text(2), view);
        }
    }
    tx.commit();
}

void recordChange(SurvivorInspectionReport &report, std::size_t maxChanges, SurvivorChange change,
    bool forceForwardOnly = false)
{
    switch (change.kind) {
    case SurvivorChangeKind::Added: ++report.summary.added; break;
    case SurvivorChangeKind::Disclosed: ++report.summary.disclosed; break;
    case SurvivorChangeKind::Changed: ++report.summary.changed; break;
    case SurvivorChangeKind::Removed: ++report.summary.removed; break;
    case SurvivorChangeKind::MissingFromSurvivor: ++report.summary.missingFromSurvivor; break;
    case SurvivorChangeKind::OlderInSurvivor: ++report.summary.olderInSurvivor; break;
    }
    if (forceForwardOnly
        || change.kind == SurvivorChangeKind::Disclosed
        || (change.kind == SurvivorChangeKind::Added
            && !(change.category == SurvivorItemCategory::Trust && change.detail == "basis=user")
            && change.category != SurvivorItemCategory::GenreSetting
            && change.recordType != "historical-section"
            && change.recordType != "inert-extension")
        || (change.kind == SurvivorChangeKind::Changed
            && change.category != SurvivorItemCategory::Section
            && change.category != SurvivorItemCategory::OrderProposal
            && change.category != SurvivorItemCategory::GenreSetting
            && change.recordType != "historical-section"
            && change.recordType != "inert-extension")) {
        report.summary.hasForwardOnlyEvidence = true;
    }
    if (report.changes.size() < maxChanges) report.changes.push_back(std::move(change));
    else report.summary.truncated = true;
}

void diffCoreGenreSettings(const std::optional<GenreSettings> &cutSettings,
    const std::optional<GenreSettings> &survSettings, SurvivorInspectionReport &report,
    std::size_t maxChanges, const std::function<bool()> &cancelled)
{
    if (!cutSettings && !survSettings) return;
    if (cutSettings && !survSettings) {
        auto aliases = cutSettings->aliases.keys();
        auto ignored = cutSettings->ignored.values();
        std::ranges::sort(aliases);
        std::ranges::sort(ignored);
        for (const auto &alias : aliases) {
            checkStop(cancelled);
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::MissingFromSurvivor, "genre-alias", alias.toStdString(),
                "protected genre alias absent from survivor (-> "
                    + cutSettings->aliases.value(alias).toStdString() + ")"});
        }
        for (const auto &genre : ignored) {
            checkStop(cancelled);
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::MissingFromSurvivor, "ignored-radio-genre", genre.toStdString(),
                "protected ignored radio genre absent from survivor"});
        }
        if (aliases.isEmpty() && ignored.isEmpty()) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::OlderInSurvivor, "genre-settings", "ops_genre_settings",
                "explicit empty genre settings absent from survivor"});
        }
        return;
    }
    if (!cutSettings && survSettings) {
        // ops_genre_settings existence is monotonic once created, so a survivor
        // carrying a settings snapshot when the cut never had one is forward-only.
        auto aliases = survSettings->aliases.keys();
        auto ignored = survSettings->ignored.values();
        std::ranges::sort(aliases);
        std::ranges::sort(ignored);
        for (const auto &alias : aliases) {
            checkStop(cancelled);
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Added, "genre-alias", alias.toStdString(),
                "-> " + survSettings->aliases.value(alias).toStdString()}, true);
        }
        for (const auto &genre : ignored) {
            checkStop(cancelled);
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Added, "ignored-radio-genre", genre.toStdString(),
                "ignored in radio"}, true);
        }
        if (aliases.isEmpty() && ignored.isEmpty()) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Changed, "genre-settings", "ops_genre_settings",
                "explicit empty genre settings (absent in cut)"}, true);
        }
        return;
    }

    std::set<QString> aliasKeys;
    for (auto it = cutSettings->aliases.cbegin(); it != cutSettings->aliases.cend(); ++it)
        aliasKeys.insert(it.key());
    for (auto it = survSettings->aliases.cbegin(); it != survSettings->aliases.cend(); ++it)
        aliasKeys.insert(it.key());
    for (const auto &alias : aliasKeys) {
        checkStop(cancelled);
        const auto inCut = cutSettings->aliases.constFind(alias);
        const auto inSurv = survSettings->aliases.constFind(alias);
        if (inCut == cutSettings->aliases.cend()) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Added, "genre-alias", alias.toStdString(),
                "-> " + inSurv.value().toStdString()});
        } else if (inSurv == survSettings->aliases.cend()) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Removed, "genre-alias", alias.toStdString(),
                "removed (was -> " + inCut.value().toStdString() + ")"});
        } else if (inCut.value() != inSurv.value()) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Changed, "genre-alias", alias.toStdString(),
                inCut.value().toStdString() + " -> " + inSurv.value().toStdString()});
        }
    }

    std::set<QString> ignoredKeys;
    for (const auto &genre : cutSettings->ignored) ignoredKeys.insert(genre);
    for (const auto &genre : survSettings->ignored) ignoredKeys.insert(genre);
    for (const auto &genre : ignoredKeys) {
        checkStop(cancelled);
        const bool inCut = cutSettings->ignored.contains(genre);
        const bool inSurv = survSettings->ignored.contains(genre);
        if (!inCut && inSurv) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Added, "ignored-radio-genre", genre.toStdString(),
                "ignored in radio"});
        } else if (inCut && !inSurv) {
            recordChange(report, maxChanges, {SurvivorItemCategory::GenreSetting,
                SurvivorChangeKind::Removed, "ignored-radio-genre", genre.toStdString(),
                "unignored in radio"});
        }
    }
}

bool listenEquivalentThroughFallback(const Database &scratchDb, std::string_view listenId,
    ByteView cutBody, ByteView survivorBody)
{
    Query fallback(scratchDb, "SELECT occurrence FROM listen_fallback WHERE side=0 AND listen_id=?1", listenId);
    if (!fallback.next()) return false;
    auto normalized = decodeRecord(cutBody);
    const auto *existingOcc = member(normalized, "occurrence");
    if (existingOcc && !marked(existingOcc)) return false;
    setMember(normalized, "occurrence", stringValue(fallback.text(0)));
    return std::ranges::equal(encodeRecord(normalized), survivorBody);
}

void diffSharedFacts(const ScratchCompare &scratch, SurvivorStoreKind store,
    SurvivorInspectionReport &report, std::size_t maxChanges, const std::function<bool()> &cancelled)
{
    // Present in survivor, absent in cut -> Added.
    Query added(scratch.db, R"(SELECT s.kind,s.key FROM fact s
        WHERE s.side=1 AND NOT EXISTS(
            SELECT 1 FROM fact c WHERE c.side=0 AND c.kind=s.kind AND c.key=s.key)
        ORDER BY s.kind,s.key)");
    while (added.next()) {
        checkStop(cancelled);
        const auto kind = static_cast<RecordKind>(added.integer(0));
        recordChange(report, maxChanges, {SurvivorItemCategory::Holding, SurvivorChangeKind::Added,
            std::string(recordName(kind)), std::string(added.text(1)), "new holding beyond cut"});
    }

    // Present in both with differing canonical bytes -> Disclosed or Changed.
    Query modified(scratch.db, R"(SELECT s.kind,s.key,c.body,s.body FROM fact s
        JOIN fact c ON c.side=0 AND c.kind=s.kind AND c.key=s.key
        WHERE s.side=1 AND c.body<>s.body ORDER BY s.kind,s.key)");
    while (modified.next()) {
        checkStop(cancelled);
        const auto kind = static_cast<RecordKind>(modified.integer(0));
        const auto id = modified.text(1);
        const auto cutRaw = modified.bytes(2);
        const auto survRaw = modified.bytes(3);
        if (store == SurvivorStoreKind::History && kind == Listen
            && listenEquivalentThroughFallback(scratch.db, id, cutRaw, survRaw))
            continue;
        const auto cutVal = decodeRecord(cutRaw);
        const auto survVal = decodeRecord(survRaw);
        const bool disclosed = isPureDisclosure(cutVal, survVal);
        const bool olderInSurv = !disclosed && isPureDisclosure(survVal, cutVal);
        const auto changeKind = disclosed ? SurvivorChangeKind::Disclosed
            : olderInSurv ? SurvivorChangeKind::OlderInSurvivor : SurvivorChangeKind::Changed;
        const auto detail = olderInSurv
            ? "cut holds newer disclosure; " + describeMapDiff(survVal, cutVal, true)
            : describeMapDiff(cutVal, survVal, disclosed);
        recordChange(report, maxChanges, {SurvivorItemCategory::Holding, changeKind,
            std::string(recordName(kind)), std::string(id), detail});
    }

    // Present in cut, absent in survivor -> MissingFromSurvivor.
    Query missing(scratch.db, R"(SELECT c.kind,c.key FROM fact c
        WHERE c.side=0 AND NOT EXISTS(
            SELECT 1 FROM fact s WHERE s.side=1 AND s.kind=c.kind AND s.key=c.key)
        ORDER BY c.kind,c.key)");
    while (missing.next()) {
        checkStop(cancelled);
        const auto kind = static_cast<RecordKind>(missing.integer(0));
        recordChange(report, maxChanges, {SurvivorItemCategory::Holding, SurvivorChangeKind::MissingFromSurvivor,
            std::string(recordName(kind)), std::string(missing.text(1)),
            "protected cut holding absent from survivor"});
    }
}

void diffCoreSections(const ScratchCompare &scratch, SurvivorInspectionReport &report,
    std::size_t maxChanges, const std::function<bool()> &cancelled)
{
    Query added(scratch.db, R"(SELECT s.playlist FROM section_row s
        WHERE s.side=1 AND s.kind=?1 AND NOT EXISTS(
            SELECT 1 FROM section_row c WHERE c.side=0 AND c.kind=?1 AND c.playlist=s.playlist)
        ORDER BY s.playlist)", static_cast<RowId>(Section));
    while (added.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::Section, SurvivorChangeKind::Added,
            "section", std::string(added.text(0)), "new playlist or queue beyond cut"});
    }

    Query missing(scratch.db, R"(SELECT c.playlist FROM section_row c
        WHERE c.side=0 AND c.kind=?1 AND NOT EXISTS(
            SELECT 1 FROM section_row s WHERE s.side=1 AND s.kind=?1 AND s.playlist=c.playlist)
        ORDER BY c.playlist)", static_cast<RowId>(Section));
    while (missing.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::Section, SurvivorChangeKind::MissingFromSurvivor,
            "section", std::string(missing.text(0)), "protected cut playlist or queue absent from survivor"});
    }

    Query shared(scratch.db, R"(SELECT s.playlist,c.body,s.body FROM section_row s
        JOIN section_row c ON c.side=0 AND c.kind=?1 AND c.playlist=s.playlist
        WHERE s.side=1 AND s.kind=?1 ORDER BY s.playlist)", static_cast<RowId>(Section));
    while (shared.next()) {
        checkStop(cancelled);
        const auto playlist = std::string(shared.text(0));
        const auto cutHeaderRaw = shared.bytes(1);
        const auto survHeaderRaw = shared.bytes(2);
        const bool headerDiff = !std::ranges::equal(cutHeaderRaw, survHeaderRaw);

        const auto compareStream = [&](RowId kindLo, RowId kindHi) {
            constexpr auto sql = R"(SELECT kind,body FROM section_row
                WHERE side=?1 AND playlist=?2 AND kind BETWEEN ?3 AND ?4 ORDER BY kind,seq,pos)";
            Query c(scratch.db, sql, RowId(0), playlist, kindLo, kindHi);
            Query s(scratch.db, sql, RowId(1), playlist, kindLo, kindHi);
            while (c.next()) {
                if (!s.next() || c.integer(0) != s.integer(0) || !std::ranges::equal(c.bytes(1), s.bytes(1)))
                    return true;
            }
            return s.next();
        };
        const bool placesDiff = compareStream(static_cast<RowId>(Occurrence), static_cast<RowId>(Former));
        const bool historyDiff = compareStream(static_cast<RowId>(Version), static_cast<RowId>(Binding));

        bool retiredArchiveDiff = false;
        const auto survHeaderVal = decodeRecord(survHeaderRaw);
        const auto cutHeaderVal = decodeRecord(cutHeaderRaw);
        const auto *survRetired = get<bool>(member(survHeaderVal, "retired"));
        const auto *cutRetired = get<bool>(member(cutHeaderVal, "retired"));
        const bool survIsRetired = survRetired && *survRetired;
        const bool cutIsRetired = cutRetired && *cutRetired;
        if (survIsRetired == cutIsRetired) {
            constexpr auto rSql = "SELECT kind,seq,body FROM retired_row WHERE side=?1 AND playlist=?2 ORDER BY kind,seq,body";
            Query c(scratch.db, rSql, RowId(0), playlist);
            Query s(scratch.db, rSql, RowId(1), playlist);
            while (c.next()) {
                if (!s.next() || c.integer(0) != s.integer(0) || c.integer(1) != s.integer(1)
                    || !std::ranges::equal(c.bytes(2), s.bytes(2))) {
                    retiredArchiveDiff = true;
                    break;
                }
            }
            if (!retiredArchiveDiff && s.next()) retiredArchiveDiff = true;
        }

        if (!headerDiff && !placesDiff && !historyDiff && !retiredArchiveDiff) continue;

        std::vector<std::string> aspects;
        if (headerDiff) {
            const bool nowRetired = survRetired && *survRetired;
            const bool wasRetired = cutRetired && *cutRetired;
            if (nowRetired != wasRetired) aspects.push_back(nowRetired ? "retired" : "unretired");
            const auto *cutQueue = member(member(cutHeaderVal, "extensions"), queueKey);
            const auto *survQueue = member(member(survHeaderVal, "extensions"), queueKey);
            if ((cutQueue != nullptr) != (survQueue != nullptr)
                || (cutQueue && survQueue && encodeRecord(*cutQueue) != encodeRecord(*survQueue)))
                aspects.push_back("queue-metadata");
            aspects.push_back("header");
        }
        if (placesDiff) aspects.push_back("occurrences");
        if (historyDiff) aspects.push_back("history");
        if (retiredArchiveDiff) aspects.push_back("archived-rows");
        std::string detail;
        for (std::size_t i = 0; i < aspects.size(); ++i) {
            if (i) detail += ", ";
            detail += aspects[i];
        }
        recordChange(report, maxChanges, {SurvivorItemCategory::Section, SurvivorChangeKind::Changed,
            "section", playlist, std::move(detail)});

        // Compare all occurrence IDs (active, former, and retired archives) so
        // added, missing, disclosed, and edited occurrences are surfaced directly.
        std::map<std::string, Bytes> cutOccs, survOccs;
        const auto loadAllPlaces = [&](RowId side, std::map<std::string, Bytes> &out) {
            Query active(scratch.db, R"(SELECT body FROM section_row
                WHERE side=?1 AND playlist=?2 AND kind IN (?3,?4))",
                side, playlist, static_cast<RowId>(Occurrence), static_cast<RowId>(Former));
            while (active.next()) {
                const auto raw = active.bytes(0);
                const auto val = decodeRecord(raw);
                const auto occId = textMember(val, "id");
                if (!occId.empty()) out.emplace(std::string(occId), Bytes(raw.begin(), raw.end()));
            }
            Query archived(scratch.db, R"(SELECT body FROM retired_row
                WHERE side=?1 AND playlist=?2 AND kind IN (?3,?4))",
                side, playlist, static_cast<RowId>(Occurrence), static_cast<RowId>(Former));
            while (archived.next()) {
                const auto raw = archived.bytes(0);
                const auto val = decodeRecord(raw);
                const auto occId = textMember(val, "id");
                if (!occId.empty()) out.emplace(std::string(occId), Bytes(raw.begin(), raw.end()));
            }
        };
        loadAllPlaces(0, cutOccs);
        loadAllPlaces(1, survOccs);
        for (const auto &[occId, survBody] : survOccs) {
            const auto it = cutOccs.find(occId);
            if (it == cutOccs.end()) {
                recordChange(report, maxChanges, {SurvivorItemCategory::Section, SurvivorChangeKind::Added,
                    "occurrence", occId, "new occurrence in " + playlist});
                continue;
            }
            if (it->second == survBody) continue;
            const auto cutVal = decodeRecord(it->second);
            const auto survVal = decodeRecord(survBody);
            const bool disclosed = isPureDisclosure(cutVal, survVal);
            const bool olderInSurv = !disclosed && isPureDisclosure(survVal, cutVal);
            const auto changeKind = disclosed ? SurvivorChangeKind::Disclosed
                : olderInSurv ? SurvivorChangeKind::OlderInSurvivor : SurvivorChangeKind::Changed;
            recordChange(report, maxChanges, {SurvivorItemCategory::Section, changeKind,
                "occurrence", occId,
                "in " + playlist + "; " + (olderInSurv ? describeMapDiff(survVal, cutVal, true)
                    : describeMapDiff(cutVal, survVal, disclosed))});
        }
        for (const auto &[occId, _] : cutOccs) {
            if (survOccs.contains(occId)) continue;
            recordChange(report, maxChanges, {SurvivorItemCategory::Section, SurvivorChangeKind::MissingFromSurvivor,
                "occurrence", occId, "protected occurrence absent from survivor in " + playlist});
        }
    }
}

void diffCoreTrust(const ScratchCompare &scratch, SurvivorInspectionReport &report,
    std::size_t maxChanges, const std::function<bool()> &cancelled)
{
    Query added(scratch.db, R"(SELECT s.origin,s.basis FROM trust_entry s
        WHERE s.side=1 AND NOT EXISTS(
            SELECT 1 FROM trust_entry c WHERE c.side=0 AND c.origin=s.origin AND c.basis=s.basis)
        ORDER BY s.origin,s.basis)");
    while (added.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::Trust, SurvivorChangeKind::Added,
            "trust", std::string(added.text(0)), "basis=" + std::string(added.text(1))});
    }
    Query removed(scratch.db, R"(SELECT c.origin,c.basis FROM trust_entry c
        WHERE c.side=0 AND NOT EXISTS(
            SELECT 1 FROM trust_entry s WHERE s.side=1 AND s.origin=c.origin AND s.basis=c.basis)
        ORDER BY c.origin,c.basis)");
    while (removed.next()) {
        checkStop(cancelled);
        const auto basis = removed.text(1);
        const auto kind = (basis == "user")
            ? SurvivorChangeKind::Removed : SurvivorChangeKind::MissingFromSurvivor;
        recordChange(report, maxChanges, {SurvivorItemCategory::Trust, kind,
            "trust", std::string(removed.text(0)), "basis=" + std::string(basis)});
    }
}

void diffCorePortable(const ScratchCompare &scratch, SurvivorInspectionReport &report,
    std::size_t maxChanges, const std::function<bool()> &cancelled)
{
    Query addedPassages(scratch.db, R"(SELECT s.digest,s.seq FROM passage s
        WHERE s.side=1 AND NOT EXISTS(
            SELECT 1 FROM passage c WHERE c.side=0 AND c.digest=s.digest AND c.seq=s.seq)
        ORDER BY s.digest,s.seq)");
    while (addedPassages.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::Added,
            "portable-passage", std::string(addedPassages.text(0)) + "#" + std::to_string(addedPassages.integer(1)),
            "new scoped portable passage"});
    }
    Query changedPassages(scratch.db, R"(SELECT s.digest,s.seq FROM passage s
        JOIN passage c ON c.side=0 AND c.digest=s.digest AND c.seq=s.seq
        WHERE s.side=1 AND s.body<>c.body ORDER BY s.digest,s.seq)");
    while (changedPassages.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::Changed,
            "portable-passage", std::string(changedPassages.text(0)) + "#" + std::to_string(changedPassages.integer(1)),
            "scoped portable passage changed"});
    }
    Query missingPassages(scratch.db, R"(SELECT c.digest,c.seq FROM passage c
        WHERE c.side=0 AND NOT EXISTS(
            SELECT 1 FROM passage s WHERE s.side=1 AND s.digest=c.digest AND s.seq=c.seq)
        ORDER BY c.digest,c.seq)");
    while (missingPassages.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::MissingFromSurvivor,
            "portable-passage", std::string(missingPassages.text(0)) + "#" + std::to_string(missingPassages.integer(1)),
            "protected scoped portable passage absent from survivor"});
    }

    Query addedHistorical(scratch.db, R"(SELECT s.digest,s.seq FROM historical_section s
        WHERE s.side=1 AND NOT EXISTS(
            SELECT 1 FROM historical_section c WHERE c.side=0 AND c.digest=s.digest AND c.seq=s.seq)
        ORDER BY s.digest,s.seq)");
    while (addedHistorical.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::Added,
            "historical-section", std::string(addedHistorical.text(0)) + "#" + std::to_string(addedHistorical.integer(1)),
            "new protected historical section row"});
    }
    Query changedHistorical(scratch.db, R"(SELECT s.digest,s.seq FROM historical_section s
        JOIN historical_section c ON c.side=0 AND c.digest=s.digest AND c.seq=s.seq
        WHERE s.side=1 AND (s.playlist<>c.playlist OR s.record_kind<>c.record_kind OR s.body<>c.body)
        ORDER BY s.digest,s.seq)");
    while (changedHistorical.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::Changed,
            "historical-section", std::string(changedHistorical.text(0)) + "#" + std::to_string(changedHistorical.integer(1)),
            "protected historical section row changed"});
    }
    Query missingHistorical(scratch.db, R"(SELECT c.digest,c.seq FROM historical_section c
        WHERE c.side=0 AND NOT EXISTS(
            SELECT 1 FROM historical_section s WHERE s.side=1 AND s.digest=c.digest AND s.seq=c.seq)
        ORDER BY c.digest,c.seq)");
    while (missingHistorical.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::MissingFromSurvivor,
            "historical-section", std::string(missingHistorical.text(0)) + "#" + std::to_string(missingHistorical.integer(1)),
            "protected historical section row absent from survivor"});
    }

    Query addedInert(scratch.db, R"(SELECT s.digest,s.seq FROM inert_ext s
        WHERE s.side=1 AND NOT EXISTS(
            SELECT 1 FROM inert_ext c WHERE c.side=0 AND c.digest=s.digest AND c.seq=s.seq)
        ORDER BY s.digest,s.seq)");
    while (addedInert.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::Added,
            "inert-extension", std::string(addedInert.text(0)) + "#" + std::to_string(addedInert.integer(1)),
            "new protected inert portable extension"});
    }
    Query changedInert(scratch.db, R"(SELECT s.digest,s.seq FROM inert_ext s
        JOIN inert_ext c ON c.side=0 AND c.digest=s.digest AND c.seq=s.seq
        WHERE s.side=1 AND s.body<>c.body ORDER BY s.digest,s.seq)");
    while (changedInert.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::Changed,
            "inert-extension", std::string(changedInert.text(0)) + "#" + std::to_string(changedInert.integer(1)),
            "protected inert portable extension changed"});
    }
    Query missingInert(scratch.db, R"(SELECT c.digest,c.seq FROM inert_ext c
        WHERE c.side=0 AND NOT EXISTS(
            SELECT 1 FROM inert_ext s WHERE s.side=1 AND s.digest=c.digest AND s.seq=c.seq)
        ORDER BY c.digest,c.seq)");
    while (missingInert.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::PortablePassage, SurvivorChangeKind::MissingFromSurvivor,
            "inert-extension", std::string(missingInert.text(0)) + "#" + std::to_string(missingInert.integer(1)),
            "protected inert portable extension absent from survivor"});
    }

    Query proposals(scratch.db, R"(SELECT DISTINCT playlist,digest FROM proposal ORDER BY playlist,digest)");
    while (proposals.next()) {
        checkStop(cancelled);
        const auto playlist = std::string(proposals.text(0));
        const auto digest = std::string(proposals.text(1));
        const auto id = playlist + "@" + digest;
        const bool inCut = Query(scratch.db, "SELECT 1 FROM proposal WHERE side=0 AND playlist=?1 AND digest=?2 LIMIT 1",
            playlist, digest).next();
        const bool inSurv = Query(scratch.db, "SELECT 1 FROM proposal WHERE side=1 AND playlist=?1 AND digest=?2 LIMIT 1",
            playlist, digest).next();
        if (inSurv && !inCut) {
            recordChange(report, maxChanges, {SurvivorItemCategory::OrderProposal, SurvivorChangeKind::Added,
                "order-proposal", id, "new unapplied order proposal"});
        } else if (inCut && !inSurv) {
            recordChange(report, maxChanges, {SurvivorItemCategory::OrderProposal, SurvivorChangeKind::MissingFromSurvivor,
                "order-proposal", id, "protected order proposal absent from survivor"});
        } else if (inCut && inSurv) {
            constexpr auto sql = R"(SELECT seq,record_kind,body FROM proposal
                WHERE side=?1 AND playlist=?2 AND digest=?3 ORDER BY seq)";
            Query c(scratch.db, sql, RowId(0), playlist, digest);
            Query s(scratch.db, sql, RowId(1), playlist, digest);
            bool differs = false;
            while (c.next()) {
                if (!s.next() || c.integer(0) != s.integer(0) || c.text(1) != s.text(1)
                    || !std::ranges::equal(c.bytes(2), s.bytes(2))) {
                    differs = true;
                    break;
                }
            }
            if (differs || s.next()) {
                recordChange(report, maxChanges, {SurvivorItemCategory::OrderProposal, SurvivorChangeKind::Changed,
                    "order-proposal", id, "order proposal header or rows changed"});
            }
        }
    }
}

void diffHistoryExtras(const ScratchCompare &scratch, SurvivorInspectionReport &report,
    std::size_t maxChanges, const std::function<bool()> &cancelled)
{
    // Recovery occurrence witnesses beyond what the cut already carries (directly or as fallback).
    Query survWitness(scratch.db, "SELECT listen_id,occurrence FROM listen_fallback WHERE side=1 ORDER BY listen_id");
    while (survWitness.next()) {
        checkStop(cancelled);
        const auto listenId = survWitness.text(0);
        const auto occ = survWitness.text(1);
        Query cutFallback(scratch.db, "SELECT occurrence FROM listen_fallback WHERE side=0 AND listen_id=?1", listenId);
        if (cutFallback.next()) {
            if (cutFallback.text(0) != occ) {
                recordChange(report, maxChanges, {SurvivorItemCategory::ListenOccurrenceWitness,
                    SurvivorChangeKind::Changed, "recovery-listen-occurrence", std::string(listenId),
                    "occurrence changed to " + std::string(occ)});
            }
            continue;
        }
        Query cutListen(scratch.db, "SELECT body FROM fact WHERE side=0 AND kind=?1 AND key=?2",
            static_cast<RowId>(Listen), listenId);
        if (cutListen.next()) {
            const auto cutListenBody = decodeRecord(cutListen.bytes(0));
            if (textMember(cutListenBody, "occurrence") == occ) continue;
        }
        recordChange(report, maxChanges, {SurvivorItemCategory::ListenOccurrenceWitness,
            SurvivorChangeKind::Added, "recovery-listen-occurrence", std::string(listenId),
            "occurrence=" + std::string(occ)});
    }
    Query cutWitness(scratch.db, "SELECT listen_id,occurrence FROM listen_fallback WHERE side=0 ORDER BY listen_id");
    while (cutWitness.next()) {
        checkStop(cancelled);
        const auto listenId = cutWitness.text(0);
        const auto occ = cutWitness.text(1);
        if (Query(scratch.db, "SELECT 1 FROM listen_fallback WHERE side=1 AND listen_id=?1", listenId).next())
            continue;
        Query survListen(scratch.db, "SELECT body FROM fact WHERE side=1 AND kind=?1 AND key=?2",
            static_cast<RowId>(Listen), listenId);
        const bool hasListen = survListen.next();
        if (hasListen) {
            const auto survListenBody = decodeRecord(survListen.bytes(0));
            if (textMember(survListenBody, "occurrence") == occ) continue;
        }
        // Missing listen itself is already reported by diffSharedFacts; report witness loss only if listen exists.
        if (hasListen) {
            recordChange(report, maxChanges, {SurvivorItemCategory::ListenOccurrenceWitness,
                SurvivorChangeKind::MissingFromSurvivor, "recovery-listen-occurrence", std::string(listenId),
                "protected occurrence witness absent from survivor"});
        }
    }

    // Checkpointed runtime observation events.
    Query addedEvents(scratch.db, R"(SELECT s.event_id,s.kind,s.seq FROM runtime_event s
        WHERE s.side=1 AND NOT EXISTS(SELECT 1 FROM runtime_event c WHERE c.side=0 AND c.event_id=s.event_id)
        ORDER BY s.seq,s.event_id)");
    while (addedEvents.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::RuntimeEvent, SurvivorChangeKind::Added,
            std::string(addedEvents.text(1)), std::string(addedEvents.text(0)),
            "sequence=" + std::to_string(addedEvents.integer(2))});
    }
    Query changedEvents(scratch.db, R"(SELECT s.event_id,s.kind,s.seq FROM runtime_event s
        JOIN runtime_event c ON c.side=0 AND c.event_id=s.event_id
        WHERE s.side=1 AND (s.seq<>c.seq OR s.kind<>c.kind OR s.body<>c.body)
        ORDER BY s.seq,s.event_id)");
    while (changedEvents.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::RuntimeEvent, SurvivorChangeKind::Changed,
            std::string(changedEvents.text(1)), std::string(changedEvents.text(0)),
            "runtime observation changed at sequence=" + std::to_string(changedEvents.integer(2))});
    }
    Query missingEvents(scratch.db, R"(SELECT c.event_id,c.kind,c.seq FROM runtime_event c
        WHERE c.side=0 AND NOT EXISTS(SELECT 1 FROM runtime_event s WHERE s.side=1 AND s.event_id=c.event_id)
        ORDER BY c.seq,c.event_id)");
    while (missingEvents.next()) {
        checkStop(cancelled);
        recordChange(report, maxChanges, {SurvivorItemCategory::RuntimeEvent, SurvivorChangeKind::MissingFromSurvivor,
            std::string(missingEvents.text(1)), std::string(missingEvents.text(0)),
            "protected runtime observation absent from survivor"});
    }
}

void addUncertainty(SurvivorInspectionReport &report, SurvivorUncertaintyKind kind, std::string detail)
{
    report.uncertainties.push_back({kind, std::move(detail)});
}

void populateUncertainties(SurvivorInspectionReport &report, bool lineageMatched)
{
    const bool isCore = report.survivor.store == SurvivorStoreKind::Core;
    if (report.peerFilePresent) {
        addUncertainty(report, SurvivorUncertaintyKind::PeerFilePresentUninspected,
            isCore ? "A companion history.sqlite file is present alongside Core but was not opened or spliced"
                   : "A companion core.sqlite file is present alongside History but was not opened or spliced");
    } else {
        addUncertainty(report, SurvivorUncertaintyKind::PeerStoreUnavailable,
            isCore ? "Companion History store is absent; post-cut listens and runtime events cannot be observed from Core alone"
                   : "Companion Core store is absent; post-cut playlists, ratings, catalogue edits and trust changes cannot be observed from History alone");
    }
    if (report.witness.peerPin) {
        addUncertainty(report, SurvivorUncertaintyKind::PeerWitnessUnverifiable,
            "Accepted-write witness pins companion origin " + report.witness.peerPin->origin
            + " at stamp serial " + std::to_string(report.witness.peerPin->serial)
            + ", which cannot be verified without the companion store");
    }
    if (!report.survivor.historyOrigin) {
        addUncertainty(report, SurvivorUncertaintyKind::PeerOriginUnbound,
            "Surviving Core has no ops_pair_progress binding to a companion History origin");
    }
    if (report.witness.status == SurvivorWitnessStatus::UnacknowledgedCommits) {
        addUncertainty(report, SurvivorUncertaintyKind::UnacknowledgedLocalCommits, report.witness.detail);
    } else if (report.witness.status != SurvivorWitnessStatus::Matched
        && report.witness.status != SurvivorWitnessStatus::BaselineAbsent) {
        addUncertainty(report, SurvivorUncertaintyKind::WitnessInconsistent, report.witness.detail);
    }
    if (report.wal.uncommittedWalTail) {
        addUncertainty(report, SurvivorUncertaintyKind::UncommittedWalTail,
            "Retained WAL contained uncommitted trailing frames discarded during closed working-copy recovery");
    }
    if (report.wal.hotJournalRolledBack) {
        addUncertainty(report, SurvivorUncertaintyKind::HotJournalRolledBack,
            "Retained rollback journal was rolled back inside the closed working copy; uncommitted work was lost");
    }
    if (report.inFlight.pendingPairEventCount > 0) {
        addUncertainty(report, SurvivorUncertaintyKind::InFlightPairWork,
            "Surviving Core holds " + std::to_string(report.inFlight.pendingPairEventCount)
            + " unsettled cross-store pair event(s); whether the missing History store applied them cannot be established");
    }
    if (isCore && report.pair.quarantined.value_or(0) > 0) {
        addUncertainty(report, SurvivorUncertaintyKind::QuarantinedPairWork,
            "Surviving Core records " + std::to_string(*report.pair.quarantined) + " quarantined paired operation(s)");
    }
    if (!isCore && lineageMatched && report.pair.applied.value_or(0) > report.cut.manifest.cut.applied) {
        addUncertainty(report, SurvivorUncertaintyKind::InFlightPairWork,
            "Surviving History applied pair receipt sequence " + std::to_string(*report.pair.applied)
            + " beyond cut sequence " + std::to_string(report.cut.manifest.cut.applied)
            + "; Core settlement and any further Core events cannot be established without Core");
    }
    if (!isCore && report.pair.receiptQuarantined.value_or(0) > 0) {
        addUncertainty(report, SurvivorUncertaintyKind::QuarantinedPairWork,
            "Surviving History records " + std::to_string(*report.pair.receiptQuarantined)
            + " quarantined paired receipt(s)");
    }
    if (report.inFlight.unsettledRatingPublications > 0) {
        addUncertainty(report, SurvivorUncertaintyKind::UnsettledRatingPublication,
            "Surviving Core has " + std::to_string(report.inFlight.unsettledRatingPublications)
            + " unsettled rating file publication manifest(s)");
    }
    if (report.inFlight.pendingDeliveryAssociations > 0) {
        addUncertainty(report, SurvivorUncertaintyKind::PendingDeliveryAssociation,
            "Surviving History retains " + std::to_string(report.inFlight.pendingDeliveryAssociations)
            + " private pending delivery association(s); restore grants no external delivery authority");
    }
    if (report.pair.countsDirty) {
        addUncertainty(report, SurvivorUncertaintyKind::DerivedCountsNotCurrent,
            "Surviving History derived listen-count projection is dirty or behind its committed frontier");
    }
    if (report.cut.kind == CheckpointPointKind::Prefix || !report.cut.unrecoveredSuffix.empty()) {
        addUncertainty(report, SurvivorUncertaintyKind::CheckpointPrefixSelected,
            "Selected verified cut is a prefix with " + std::to_string(report.cut.unrecoveredSuffix.size())
            + " unrecovered later segment(s); newer survivor changes may overlap those unverified segments");
    }
    if (report.cut.manifest.localListener.empty()) {
        addUncertainty(report, SurvivorUncertaintyKind::CheckpointListenerUnknown,
            "Selected checkpoint omits org.muzaiten.recovery-listener.v1; local listener match could not be verified from the cut header");
    }
    if (lineageMatched) {
        addUncertainty(report, SurvivorUncertaintyKind::NonPortableChangesPossible,
            isCore ? "Private Core operational state (file placements, captures, bindings, rating intents, delivery obligations) is outside checkpoint cuts"
                   : "Private History operational state (display snapshots, command receipts, pending delivery associations) is outside checkpoint cuts");
    }
}

SurvivorInspectionReport runInspection(const InspectSurvivor &request, CheckpointLimits limits,
    const std::function<bool()> &cancelled)
{
    checkLimits(limits, request);
    checkStop(cancelled);
    if (request.survivorFile.empty() || !request.survivorFile.is_absolute() || !request.survivorFile.has_filename())
        fail(CoreErrorCode::UnsafePath, "Survivor database path must be absolute and name a regular file");
    const auto survivorDir = requirePrivateDirectory(request.survivorFile.parent_path(), "Survivor directory");
    const auto survivorPath = survivorDir / request.survivorFile.filename();
    if (survivorPath != request.survivorFile)
        fail(CoreErrorCode::UnsafePath, "Survivor database path must be canonical");
    const auto checkpointDir = requirePrivateDirectory(request.checkpointDirectory, "Checkpoint directory");
    if (overlaps(survivorDir, checkpointDir))
        fail(CoreErrorCode::UnsafePath, "Survivor directory overlaps the checkpoint directory");
    checkNotOrdinaryProfile(survivorDir);
    if (!inspectPrivateRegular(survivorPath, "Survivor database"))
        fail(CoreErrorCode::Unopened, "Surviving store database file does not exist");

    fs::path scratchBase;
    if (request.scratchDirectory) {
        scratchBase = requirePrivateDirectory(*request.scratchDirectory, "Scratch directory");
        if (overlaps(scratchBase, survivorDir) || overlaps(scratchBase, checkpointDir))
            fail(CoreErrorCode::UnsafePath, "Scratch directory overlaps the survivor or checkpoint directory");
    } else {
        scratchBase = defaultDiskBackedScratchBase(survivorDir, checkpointDir);
    }

    std::vector<fs::path> leaseCandidates;
    if (request.leaseFile) {
        if (!request.leaseFile->is_absolute() || !request.leaseFile->has_filename())
            fail(CoreErrorCode::UnsafePath, "Explicit survivor lease path must be absolute");
        leaseCandidates.push_back(*request.leaseFile);
    } else if (GenerationId::parse(survivorDir.filename().string())) {
        leaseCandidates.push_back(survivorDir.parent_path() / (survivorDir.filename().string() + ".lock"));
    }
    leaseCandidates.push_back(survivorPath.native() + ".lock");

    // Fast non-holding probe so active Muzaiten writers fail immediately without
    // reading checkpoint chains or holding leases across chain verification.
    {
        auto probedLeases = acquireExistingLeases(leaseCandidates);
        (void)probedLeases;
    }

    // Verify the checkpoint cut with no writer lease held.
    auto cut = checkedResult(inspectCheckpoint(checkpointDir, request.lineage, request.point, limits, cancelled));
    if ((cut.kind == CheckpointPointKind::Prefix || !cut.unrecoveredSuffix.empty()) && !request.acceptPrefix)
        fail(CoreErrorCode::Rejected,
            "Survivor inspection cut omits a checkpoint suffix. Acknowledge the prefix explicitly");

    checkStop(cancelled);
    const fs::path workDir = scratchBase / (".muzaiten-survivor-" + randomHexSuffix());
    WorkDirGuard workGuard(workDir);

    CaptureResult captured;
    {
        auto heldLeases = acquireExistingLeases(leaseCandidates);
        captured = captureClosedWorkingCopy(survivorPath, workDir, request.expectedStore,
            limits.scratchBytes, cancelled);
        heldLeases.clear();
    }

    const auto &beforeFootprint = captured.footprint;
    const CheckedHeader checkedHeader{captured.store, captured.headerVersion};
    const std::uint64_t dbBytes = static_cast<std::uint64_t>(std::max<off_t>(0, beforeFootprint.db.size));
    const std::uint64_t walBytes = static_cast<std::uint64_t>(std::max<off_t>(0, beforeFootprint.wal.size));
    const std::uint64_t journalBytes = static_cast<std::uint64_t>(std::max<off_t>(0, beforeFootprint.journal.size));
    const auto workDbPath = workDir / "store.sqlite";
    const auto rawWitness = readCopiedWitness(workDbPath.native() + ".accepted",
        captured.witnessPresent, captured.witnessOversized);

    SurvivorInspectionReport report;
    report.cut = std::move(cut);
    report.splicePermitted = false;
    report.closedWorkingCopyUsed = true;
    report.summary.maxReportedChanges = request.maxReportedChanges;
    report.inFlight.maxPendingPairEvents = request.maxPendingPairEvents;
    report.inFlight.maxPendingListensPerEvent = request.maxPendingListensPerEvent;
    const auto peerPath = survivorDir / (checkedHeader.store == SurvivorStoreKind::Core
        ? "history.sqlite" : "core.sqlite");
    struct stat peerStat {};
    report.peerFilePresent = (::lstat(peerPath.c_str(), &peerStat) == 0);

    report.wal.walPresent = beforeFootprint.wal.present;
    report.wal.walBytes = walBytes;
    report.wal.shmPresent = beforeFootprint.shm.present;
    report.wal.journalPresent = beforeFootprint.journal.present;
    report.wal.journalBytes = journalBytes;
    const auto workingJournal = workDbPath.native() + "-journal";
    const auto initialJournal = statStamp(workingJournal);
    if (beforeFootprint.wal.present)
        scanWorkingWal(workDbPath.native() + "-wal", report.wal, cancelled);

    checkStop(cancelled);
    // Open the closed private working copy writable so SQLite recovers committed WAL
    // frames and rolls back any hot journal without touching the original store.
    const Database workingDb(workDbPath, true);
    workingDb.exec("BEGIN");
    {
        Query quick(workingDb, "PRAGMA quick_check");
        if (!quick.next() || quick.text(0) != "ok" || quick.next()
            || Query(workingDb, "PRAGMA foreign_key_check").next())
            fail(CoreErrorCode::RecoveryRequired, "Surviving store failed its SQLite integrity check");
    }
    // A clean PERSIST journal can remain nonempty. SQLite resolves a hot journal
    // on its first read of the private copy.
    report.wal.hotJournalRolledBack = initialJournal.present && initialJournal.size > 0
        && !(initialJournal == statStamp(workingJournal));
    if (checkedHeader.store == SurvivorStoreKind::Core)
        verifyCoreSchemaAndMeta(workingDb, checkedHeader.version, report.survivor);
    else
        verifyHistorySchemaAndMeta(workingDb, checkedHeader.version, report.survivor);

    report.witness = inspectWitness(workingDb, report.survivor, rawWitness);

    if (checkedHeader.store == SurvivorStoreKind::Core)
        inspectCorePairAndInFlight(workingDb, report.survivor.schemaVersion,
            request.maxPendingPairEvents, request.maxPendingListensPerEvent,
            report.pair, report.inFlight, report.divergenceReasons, cancelled);
    else
        inspectHistoryPairAndInFlight(workingDb, report.survivor.schemaVersion, report.survivor.frontier,
            report.pair, report.inFlight, report.divergenceReasons);

    // Check full lineage compatibility against the verified checkpoint cut.
    const auto &cutLineage = report.cut.manifest.lineage;
    if (report.survivor.installation != cutLineage.installation) {
        report.lineageMismatches.push_back("installation differs: survivor=" + report.survivor.installation
            + " cut=" + cutLineage.installation);
    }
    if (report.survivor.coreOrigin != cutLineage.coreOrigin) {
        report.lineageMismatches.push_back("core_origin differs: survivor=" + report.survivor.coreOrigin
            + " cut=" + cutLineage.coreOrigin);
    }
    if (report.survivor.historyOrigin && *report.survivor.historyOrigin != cutLineage.historyOrigin) {
        report.lineageMismatches.push_back("history_origin differs: survivor=" + *report.survivor.historyOrigin
            + " cut=" + cutLineage.historyOrigin);
    }
    if (!report.cut.manifest.localListener.empty()
        && report.survivor.localListener != report.cut.manifest.localListener) {
        report.lineageMismatches.push_back("local_listener differs: survivor=" + report.survivor.localListener
            + " cut=" + report.cut.manifest.localListener);
    }
    if (report.witness.peerPin) {
        const auto &expectedPeerOrigin = checkedHeader.store == SurvivorStoreKind::Core
            ? cutLineage.historyOrigin : cutLineage.coreOrigin;
        const auto &metaPeerOrigin = checkedHeader.store == SurvivorStoreKind::Core
            ? report.survivor.historyOrigin : std::optional<std::string>(report.survivor.coreOrigin);
        if (metaPeerOrigin) {
            if (report.witness.peerPin->origin != *metaPeerOrigin) {
                report.witness.status = SurvivorWitnessStatus::OriginMismatch;
                report.witness.detail = "Accepted-write witness companion pin (" + report.witness.peerPin->origin
                    + ") disagrees with store pair metadata (" + *metaPeerOrigin + ")";
                report.divergenceReasons.push_back(report.witness.detail);
            }
        } else if (report.witness.peerPin->origin != expectedPeerOrigin) {
            report.lineageMismatches.push_back("witness peer pin origin differs: witness="
                + report.witness.peerPin->origin + " cut=" + expectedPeerOrigin);
        }
    }

    if (!report.lineageMismatches.empty()) {
        report.relation = SurvivorCutRelation::ConflictingLineage;
        populateUncertainties(report, false);
        return report;
    }

    // Lineage matches: replay the verified cut and compare against the survivor.
    const auto compareBudget = limits.scratchBytes - dbBytes - walBytes - journalBytes;
    if (compareBudget < 64 * 1024)
        fail(CoreErrorCode::ResourceRefused, "Remaining scratch budget is too small to compare survivor contents");
    ScratchCompare scratch(workDir / "compare.sqlite", compareBudget);
    {
        Transaction tx(scratch.db);
        CutCollector collector(scratch, cancelled);
        if (auto read = readCheckpointSelection(checkpointDir, report.cut.manifest, collector, limits, cancelled); !read)
            throw Failure{std::move(read.error())};
        tx.commit();
    }
    std::optional<GenreSettings> cutGenreSettings;
    projectCutForStore(scratch, report.survivor.store, cutLineage.coreOrigin, cutGenreSettings, cancelled);

    if (checkedHeader.store == SurvivorStoreKind::Core) {
        std::optional<GenreSettings> survGenreSettings;
        collectCoreSurvivor(workingDb, report.survivor.schemaVersion, scratch,
            report.survivor.frontier, report.cut.manifest.cut.coreFrontier, report.survivor.coreOrigin,
            survGenreSettings, cancelled);
        diffSharedFacts(scratch, SurvivorStoreKind::Core, report, request.maxReportedChanges, cancelled);
        diffCoreSections(scratch, report, request.maxReportedChanges, cancelled);
        diffCoreTrust(scratch, report, request.maxReportedChanges, cancelled);
        diffCoreGenreSettings(cutGenreSettings, survGenreSettings, report, request.maxReportedChanges, cancelled);
        diffCorePortable(scratch, report, request.maxReportedChanges, cancelled);
    } else {
        collectHistorySurvivor(workingDb, report.survivor.schemaVersion, scratch, cancelled);
        diffSharedFacts(scratch, SurvivorStoreKind::History, report, request.maxReportedChanges, cancelled);
        diffHistoryExtras(scratch, report, request.maxReportedChanges, cancelled);
    }

    // Classify witness, frontier, pair-sequence, and content consistency.
    if (report.witness.status == SurvivorWitnessStatus::WitnessAheadOfStore
        || report.witness.status == SurvivorWitnessStatus::TokenMismatch
        || report.witness.status == SurvivorWitnessStatus::OriginMismatch
        || report.witness.status == SurvivorWitnessStatus::Malformed
        || report.witness.status == SurvivorWitnessStatus::Missing) {
        report.divergenceReasons.push_back(report.witness.detail);
    }

    const bool hasForwardChange = (report.summary.added + report.summary.disclosed
        + report.summary.changed + report.summary.removed) > 0;
    const bool hasMissingOrOlder = (report.summary.missingFromSurvivor + report.summary.olderInSurvivor) > 0;
    const auto cutStoreFrontier = checkedHeader.store == SurvivorStoreKind::Core
        ? report.cut.manifest.cut.coreFrontier : report.cut.manifest.cut.historyFrontier;
    const auto cutPairSeq = report.cut.manifest.cut.applied;
    const bool isBehindFrontier = report.survivor.frontier < cutStoreFrontier;
    const bool isBehindPair = (checkedHeader.store == SurvivorStoreKind::Core
            && report.pair.admitted && *report.pair.admitted < cutPairSeq)
        || (checkedHeader.store == SurvivorStoreKind::History
            && report.pair.applied && *report.pair.applied < cutPairSeq);

    if (report.survivor.frontier >= cutStoreFrontier && !isBehindPair && hasMissingOrOlder)
        report.divergenceReasons.push_back("Surviving store is missing records or disclosures protected by the verified cut");
    if (report.survivor.frontier == cutStoreFrontier && !isBehindPair && hasForwardChange)
        report.divergenceReasons.push_back("Surviving store holdings differ from cut without advancing its frontier");
    if ((isBehindFrontier || isBehindPair) && report.summary.hasForwardOnlyEvidence)
        report.divergenceReasons.push_back("Surviving store predates the cut yet holds newer or conflicting records");

    if (checkedHeader.store == SurvivorStoreKind::Core) {
        if (!report.survivor.historyOrigin || !report.pair.admitted || !report.pair.settled) {
            report.divergenceReasons.push_back("Surviving Core lacks paired progress required by a paired checkpoint");
        } else {
            const auto admitted = *report.pair.admitted;
            const auto settled = *report.pair.settled;
            if (settled > admitted)
                report.divergenceReasons.push_back("Surviving Core settled sequence exceeds admitted sequence");
            if (report.survivor.frontier > cutStoreFrontier && admitted < cutPairSeq)
                report.divergenceReasons.push_back("Surviving Core frontier advanced while pair sequence trails the cut");
            if (report.survivor.frontier < cutStoreFrontier && settled > cutPairSeq)
                report.divergenceReasons.push_back("Surviving Core settled pair sequence exceeds the cut at an earlier frontier");
        }
    } else {
        if (!report.pair.applied) {
            report.divergenceReasons.push_back("Surviving History lacks pair receipts required by a paired checkpoint");
        } else {
            const auto applied = *report.pair.applied;
            if (report.survivor.frontier > cutStoreFrontier && applied < cutPairSeq)
                report.divergenceReasons.push_back("Surviving History frontier advanced while applied sequence trails the cut");
            if (report.survivor.frontier < cutStoreFrontier && applied > cutPairSeq)
                report.divergenceReasons.push_back("Surviving History applied sequence exceeds the cut at an earlier frontier");
            if (applied <= cutPairSeq && report.pair.maxReceiptCoreFrontier
                && *report.pair.maxReceiptCoreFrontier > report.cut.manifest.cut.coreFrontier)
                report.divergenceReasons.push_back("Surviving History pair receipt core frontier exceeds the cut at an earlier sequence");
        }
    }

    if (!report.divergenceReasons.empty()) {
        report.relation = SurvivorCutRelation::Divergent;
    } else if (isBehindFrontier || isBehindPair) {
        report.relation = SurvivorCutRelation::BehindCut;
    } else if (report.survivor.frontier > cutStoreFrontier
        || (checkedHeader.store == SurvivorStoreKind::Core && report.pair.admitted.value_or(0) > cutPairSeq)
        || (checkedHeader.store == SurvivorStoreKind::History && report.pair.applied.value_or(0) > cutPairSeq)
        || hasForwardChange
        || report.inFlight.pendingPairEventCount > 0
        || report.inFlight.unsettledRatingPublications > 0
        || report.inFlight.pendingDeliveryAssociations > 0
        || report.witness.status == SurvivorWitnessStatus::UnacknowledgedCommits) {
        report.relation = SurvivorCutRelation::AheadOfCut;
    } else {
        report.relation = SurvivorCutRelation::AtCut;
    }

    populateUncertainties(report, true);
    return report;
}

} // namespace

CoreResult<SurvivorInspectionReport> inspectSurvivor(const InspectSurvivor &request,
    CheckpointLimits limits, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        try {
            return runInspection(request, limits, cancelled);
        } catch (const BundleChainError &error) {
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain refused (" + error.cause + ")");
        } catch (const CodecError &error) {
            const std::string_view rule(error.what());
            if (rule == "RESOURCE-REFUSED") fail(CoreErrorCode::ResourceRefused, "Survivor inspection resource limit exceeded");
            if (rule == "CANCELLED") fail(CoreErrorCode::Cancelled, "Survivor inspection cancelled");
            if (rule == "TRANSFORM-IO" || rule == "OUTPUT-EXISTS" || rule == "FRAME-IO")
                fail(CoreErrorCode::Storage, "Survivor inspection I/O failed");
            fail(CoreErrorCode::Rejected, std::string(rule));
        } catch (const std::bad_alloc &) {
            fail(CoreErrorCode::ResourceRefused, "Survivor inspection memory limit exceeded");
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access surviving store or checkpoint directory");
        }
    });
}

}
