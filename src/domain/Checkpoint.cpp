#include "domain/Checkpoint.h"

#include "core/AllocatorTuning.h"
#include "core/ScanReadWitness.h"
#include "domain/CheckpointInventory.h"
#include "domain/PairProtocol.h"
#include "native/Crypto.h"
#include "musicdata/DocumentReadInternal.h"
#include "musicdata/TransformIO.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <fcntl.h>
#include <set>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
using enum RecordKind;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr auto maxSegments = 16u;
constexpr auto manifestLimit = 32u * 1024;
constexpr auto maxDiscoveryEntries = 32768u;
constexpr auto maxDiscoveryLineages = 256u;
constexpr auto maxDiscoveryManifests = 4096u;
constexpr auto manifestName = "current.cbor";
constexpr auto pendingBaseName = ".base";

class Descriptor {
public:
    explicit Descriptor(int descriptor) : fd(descriptor) {}
    ~Descriptor() { if (fd >= 0) ::close(fd); }
    Descriptor(const Descriptor &) = delete;
    int fd;
};

struct InventoryReleaseGuard {
    std::unique_ptr<CheckpointInventory> &inventory;
    ~InventoryReleaseGuard()
    {
        inventory.reset();
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    }
};

[[noreturn]] void ioFailure(std::string_view operation)
{
    const int code = errno;
    fail(code == ENOSPC || code == EDQUOT || code == EFBIG ? CoreErrorCode::ResourceRefused : CoreErrorCode::Storage,
        std::string(operation));
}

void cancel(const std::function<bool()> &stop)
{
    if (stop && stop()) fail(CoreErrorCode::Cancelled, "Checkpoint cancelled");
}

template<class Call>
auto result(Call call) -> CoreResult<decltype(call())>
{
    return storeResult([&]() -> decltype(call()) {
        try {
            return call();
        } catch (const BundleChainError &error) {
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain refused (" + error.cause + ")");
        } catch (const CodecError &error) {
            const std::string_view rule(error.what());
            if (rule == "RESOURCE-REFUSED") fail(CoreErrorCode::ResourceRefused, "Checkpoint resource limit exceeded");
            if (rule == "CANCELLED") fail(CoreErrorCode::Cancelled, "Checkpoint cancelled");
            if (rule == "STAGE-REPLACED")
                fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment was replaced before publication");
            if (rule == "TRANSFORM-IO" || rule == "OUTPUT-EXISTS" || rule == "FRAME-IO")
                fail(CoreErrorCode::Storage, "Checkpoint file I/O failed");
            fail(CoreErrorCode::Rejected, std::string(rule));
        } catch (const std::bad_alloc &) {
            fail(CoreErrorCode::ResourceRefused, "Checkpoint memory limit exceeded");
        } catch (const std::ios_base::failure &) {
            fail(CoreErrorCode::Storage, "Checkpoint stream I/O failed");
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access checkpoint directory");
        }
    });
}

void checkLimits(const CheckpointLimits &limits)
{
    const CheckpointLimits maximum;
    if (limits.pinnedTime < std::chrono::milliseconds::zero() || limits.pinnedTime > maximum.pinnedTime
        || limits.walGrowthBytes > maximum.walGrowthBytes || limits.scratchBytes > maximum.scratchBytes
        || limits.decodedBytes > maximum.decodedBytes || limits.serializedBytes > maximum.serializedBytes
        || limits.verifierBytes > maximum.verifierBytes)
        fail(CoreErrorCode::ResourceRefused, "Checkpoint limit exceeds the isolated caller budget");
}

fs::path privateDirectory(const fs::path &path)
{
    struct stat info{};
    if (!path.is_absolute() || ::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)
        || info.st_uid != geteuid() || (info.st_mode & 077) || fs::canonical(path) != path)
        fail(CoreErrorCode::UnsafePath, "Checkpoint directory must be absolute, canonical and private");
    return path;
}

// A copy of a recovery folder rarely keeps its private modes. Its content is
// verified by digest, so reading needs only that no other user can change it.
constexpr mode_t changeableByOthers = 022;

fs::path readableDirectory(const fs::path &path)
{
    struct stat info{};
    if (!path.is_absolute() || ::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)
        || info.st_uid != geteuid() || fs::canonical(path) != path)
        fail(CoreErrorCode::UnsafePath, "Checkpoint directory must be an absolute, canonical path to a directory you own");
    if (info.st_mode & changeableByOthers)
        fail(CoreErrorCode::UnsafePath, "Other users can change the checkpoint directory " + path.string()
            + ". Remove their write permission from it and everything in it, then try again");
    return path;
}

CheckpointDirectoryIdentity directoryIdentity(const fs::path &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Checkpoint directory identity is unavailable");
    return {info.st_dev, info.st_ino};
}

void requireDirectory(const fs::path &path, const CheckpointDirectoryIdentity &expected)
{
    if (directoryIdentity(privateDirectory(path)) != expected)
        fail(CoreErrorCode::UnsafePath, "The selected checkpoint directory was replaced");
}

void checkIdentity(std::string_view id, std::string_view expected)
{
    if (!isCanonicalTypeId(id, expected))
        fail(CoreErrorCode::Rejected, "Invalid checkpoint identity");
}

fs::path namespaceFor(const fs::path &root, const CheckpointLineage &lineage)
{
    (void)checkedResult(GenerationId::parse(lineage.installation));
    checkIdentity(lineage.coreOrigin, "origin");
    checkIdentity(lineage.historyOrigin, "origin");
    return root / (lineage.installation + "_" + lineage.coreOrigin + "_" + lineage.historyOrigin);
}

bool syncDirectory(const fs::path &path)
{
    const Descriptor directory(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
    return directory.fd >= 0 && ::fsync(directory.fd) == 0;
}

void makeNamespace(const fs::path &root, const fs::path &path)
{
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
        ioFailure("Cannot create checkpoint namespace");
    privateDirectory(path);
    if (!syncDirectory(root)) ioFailure("Cannot sync checkpoint directory");
}

struct stat statPrivateRegular(const fs::path &path, std::string_view detail)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & 077))
        fail(CoreErrorCode::RecoveryRequired, std::string(detail));
    return info;
}

struct VerifiedStage {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint64_t bytes = 0;
    Digest sha256{};
};

class HashingInput final : public std::streambuf {
public:
    explicit HashingInput(std::streambuf &source) : input(source) {}

    std::uint64_t bytes() const { return total; }

    Digest finish()
    {
        if (gptr() < egptr() || !traits_type::eq_int_type(input.sgetc(), traits_type::eof()))
            fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment has unexpected trailing bytes");
        return sha.finish();
    }

private:
    int_type underflow() override
    {
        const auto count = input.sgetn(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        if (count <= 0) return traits_type::eof();
        sha.add({reinterpret_cast<const std::uint8_t *>(buffer.data()), static_cast<std::size_t>(count)});
        total += static_cast<std::uint64_t>(count);
        setg(buffer.data(), buffer.data(), buffer.data() + count);
        return traits_type::to_int_type(*gptr());
    }

    std::streambuf &input;
    Sha256 sha;
    std::uint64_t total = 0;
    std::array<char, 16384> buffer;
};

ScanReadWitness verifyPublishedSegment(const fs::path &path, dev_t expectedDev, ino_t expectedIno,
    std::uint64_t expectedBytes, const Digest &expectedSha256, const std::function<bool()> &stop)
{
    const Descriptor input(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (input.fd < 0) {
        if (errno == ENOENT || errno == ELOOP)
            fail(CoreErrorCode::RecoveryRequired, "Published checkpoint segment is missing or unsafe");
        ioFailure("Cannot open published checkpoint segment");
    }
    struct stat info{};
    if (::fstat(input.fd, &info) != 0) ioFailure("Cannot inspect published checkpoint segment");
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077)
        || info.st_dev != expectedDev || info.st_ino != expectedIno
        || info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) != expectedBytes)
        fail(CoreErrorCode::RecoveryRequired, "Published checkpoint segment changed during publication");
    Sha256 sha;
    std::array<std::uint8_t, 16384> buffer;
    std::uint64_t total = 0;
    while (true) {
        cancel(stop);
        const auto count = ::read(input.fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) ioFailure("Cannot read published checkpoint segment");
        if (count == 0) break;
        sha.add({buffer.data(), static_cast<std::size_t>(count)});
        total += static_cast<std::uint64_t>(count);
        if (total > expectedBytes)
            fail(CoreErrorCode::RecoveryRequired, "Published checkpoint segment changed during publication");
    }
    if (total != expectedBytes || sha.finish() != expectedSha256)
        fail(CoreErrorCode::RecoveryRequired, "Published checkpoint segment changed during publication");
    struct stat afterFd{};
    if (::fstat(input.fd, &afterFd) != 0) ioFailure("Cannot recheck published checkpoint segment");
    const auto openedWitness = scanReadWitness(info);
    const auto afterWitness = scanReadWitness(afterFd);
    const auto pathWitness = scanPathWitness(path.native());
    if (!openedWitness || !afterWitness || !pathWitness
        || *openedWitness != *afterWitness || *pathWitness != *openedWitness)
        fail(CoreErrorCode::RecoveryRequired, "Published checkpoint segment changed during publication");
    return *openedWitness;
}

ScanReadWitness verifyManifestFile(const fs::path &path, dev_t expectedDev, ino_t expectedIno, ByteView expectedRaw)
{
    const Descriptor input(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (input.fd < 0) {
        if (errno == ENOENT || errno == ELOOP)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest is missing or unsafe");
        ioFailure("Cannot open checkpoint manifest");
    }
    struct stat info{};
    if (::fstat(input.fd, &info) != 0) ioFailure("Cannot inspect checkpoint manifest");
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077)
        || info.st_dev != expectedDev || info.st_ino != expectedIno
        || info.st_size < 0 || static_cast<std::size_t>(info.st_size) != expectedRaw.size())
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest changed during publication");
    Bytes actual(expectedRaw.size());
    std::size_t offset = 0;
    while (offset != actual.size()) {
        const auto count = ::read(input.fd, actual.data() + offset, actual.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) ioFailure("Cannot read checkpoint manifest");
        if (count == 0)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest changed during publication");
        offset += static_cast<std::size_t>(count);
    }
    std::uint8_t extra = 0;
    ssize_t trailing = 0;
    do {
        trailing = ::read(input.fd, &extra, 1);
    } while (trailing < 0 && errno == EINTR);
    if (trailing != 0 || !std::ranges::equal(actual, expectedRaw))
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest changed during publication");
    struct stat afterFd{};
    if (::fstat(input.fd, &afterFd) != 0) ioFailure("Cannot recheck checkpoint manifest");
    const auto openedWitness = scanReadWitness(info);
    const auto afterWitness = scanReadWitness(afterFd);
    const auto pathWitness = scanPathWitness(path.native());
    if (!openedWitness || !afterWitness || !pathWitness
        || *openedWitness != *afterWitness || *pathWitness != *openedWitness)
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest changed during publication");
    return *openedWitness;
}

std::uint64_t now()
{
    return static_cast<std::uint64_t>(std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));
}

void setNumber(Value &body, std::string_view key, std::uint64_t value)
{
    setMember(body, key, Value{value});
}

std::uint64_t number(const Value &body, std::string_view key)
{
    const auto *value = get<std::uint64_t>(member(body, key));
    if (!value) fail(CoreErrorCode::RecoveryRequired, "Invalid checkpoint manifest number");
    return *value;
}

Value manifestValue(const CheckpointManifest &manifest)
{
    auto body = object();
    setNumber(body, "version", 1);
    setMember(body, "installation", stringValue(manifest.lineage.installation));
    setMember(body, "core_origin", stringValue(manifest.lineage.coreOrigin));
    setMember(body, "history_origin", stringValue(manifest.lineage.historyOrigin));
    setNumber(body, "core_frontier", manifest.cut.coreFrontier);
    setNumber(body, "history_frontier", manifest.cut.historyFrontier);
    setNumber(body, "admitted", manifest.cut.admitted);
    setNumber(body, "settled", manifest.cut.settled);
    setNumber(body, "applied", manifest.cut.applied);
    setNumber(body, "quarantined", manifest.cut.quarantined);
    setNumber(body, "captured_at_ms", manifest.capturedAtMs);
    setNumber(body, "completed_at_ms", manifest.completedAtMs);
    Value::Array segments;
    for (const auto &point : manifest.segments) {
        auto segment = object();
        setMember(segment, "generation", stringValue(point.generation));
        setMember(segment, "sha256", Value{Bytes(point.digest.begin(), point.digest.end())});
        segments.push_back(std::move(segment));
    }
    setMember(body, "segments", Value{std::move(segments)});
    return body;
}

std::optional<CheckpointManifest> readManifest(const fs::path &path, const CheckpointLineage &lineage)
{
    const Descriptor input(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (input.fd < 0 && errno == ENOENT) return std::nullopt;
    if (input.fd < 0 && errno == ELOOP) fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest is a symlink");
    if (input.fd < 0) ioFailure("Cannot open checkpoint manifest");
    struct stat info{};
    if (::fstat(input.fd, &info) != 0) ioFailure("Cannot inspect checkpoint manifest");
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_size <= 0 || info.st_size > manifestLimit)
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest is unsafe or oversized");
    if (info.st_mode & changeableByOthers)
        fail(CoreErrorCode::RecoveryRequired, "Other users can change the checkpoint manifest. Remove their write permission");
    Bytes raw(info.st_size);
    std::size_t n = 0;
    while (n != raw.size()) {
        const auto count = ::read(input.fd, raw.data() + n, raw.size() - n);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) ioFailure("Cannot read checkpoint manifest");
        if (count == 0) fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest is truncated");
        n += count;
    }
    const auto body = decodeRecord(raw, manifestLimit * 8);
    CheckpointManifest manifest;
    manifest.lineage = {std::string(textMember(body, "installation")), std::string(textMember(body, "core_origin")),
        std::string(textMember(body, "history_origin"))};
    manifest.cut = {number(body, "core_frontier"), number(body, "history_frontier"), number(body, "admitted"),
        number(body, "settled"), number(body, "applied"), number(body, "quarantined"), {}};
    manifest.capturedAtMs = number(body, "captured_at_ms");
    manifest.completedAtMs = number(body, "completed_at_ms");
    const auto &segments = items(member(body, "segments"));
    if (segments.empty() || segments.size() > maxSegments || manifest.lineage != lineage || !manifest.cut.complete())
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest has the wrong lineage or an incomplete cut");
    for (const auto &segment : segments) {
        const auto id = textMember(segment, "generation");
        checkIdentity(id, "generation");
        BundleRecoveryPoint point{std::string(id), {}};
        const auto *digest = get<Bytes>(member(segment, "sha256"));
        if (!digest || digest->size() != point.digest.size())
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest has an invalid trailer digest");
        std::ranges::copy(*digest, point.digest.begin());
        manifest.segments.push_back(std::move(point));
    }
    if (encodeRecord(manifestValue(manifest)) != raw)
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest has unknown or noncanonical fields");
    return manifest;
}

fs::path segmentPath(const fs::path &directory, const BundleRecoveryPoint &point)
{
    return directory / (point.generation + ".mlb");
}

bool inspect(const fs::path &path, struct stat &info)
{
    if (::lstat(path.c_str(), &info) == 0) return true;
    if (errno == ENOENT) return false;
    ioFailure("Cannot inspect checkpoint publication");
}

void removeStage(const fs::path &path)
{
    if (::unlink(path.c_str()) != 0) ioFailure("Cannot reclaim checkpoint staging file");
}

std::string_view tipGeneration(const std::optional<CheckpointManifest> &manifest)
{
    return manifest ? std::string_view(manifest->segments.back().generation) : "empty";
}

std::string pointLabel(const BundleRecoveryPoint &point)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(point.digest.size() * 2);
    for (const std::uint8_t b : point.digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return point.generation + " (SHA-256 " + hex + ")";
}

class PendingPublication {
public:
    explicit PendingPublication(const fs::path &target)
        : directory(target), path(target / ".checkpoint-pending-v1")
    {
        if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
            ioFailure("Cannot create checkpoint staging directory");
        privateDirectory(path);
        const auto marker = path / ".owner";
        const auto owner = "muzaiten-checkpoint-v1-" + target.filename().string();
        struct stat info{};
        if (!inspect(marker, info)) {
            if (!fs::is_empty(path))
                fail(CoreErrorCode::UnsafePath, "Unowned checkpoint staging directory");
            if (::symlink(owner.c_str(), marker.c_str()) != 0)
                ioFailure("Cannot mark checkpoint staging directory");
        } else if (!S_ISLNK(info.st_mode) || info.st_uid != geteuid() || fs::read_symlink(marker) != owner) {
            fail(CoreErrorCode::UnsafePath, "Invalid checkpoint staging owner");
        }
        if (!syncDirectory(path) || !syncDirectory(directory))
            ioFailure("Cannot sync checkpoint staging ownership");
    }

    const fs::path &folder() const { return path; }

    void linkSegment(const BundleRecoveryPoint &point, const std::optional<CheckpointManifest> &base) const
    {
        const auto candidate = segmentPath(path, point);
        const auto published = segmentPath(directory, point);
        // Keep a durable hard-link witness until the manifest selects this
        // segment. It identifies exactly which file an interrupted writer owns.
        if (::symlink(tipGeneration(base).data(), (path / pendingBaseName).c_str()) != 0)
            ioFailure("Cannot mark the pending checkpoint base");
        if (!syncDirectory(path) || !syncDirectory(directory))
            ioFailure("Cannot sync the pending checkpoint segment");
        if (::link(candidate.c_str(), published.c_str()) != 0)
            ioFailure("Cannot publish immutable checkpoint segment");
        if (!syncDirectory(directory)) ioFailure("Cannot sync immutable checkpoint segment");
    }

    std::set<std::pair<std::uint64_t, std::uint64_t>> reclaim(const std::optional<CheckpointManifest> &current) const
    {
        fs::path candidate;
        std::optional<std::string> base;
        std::vector<fs::path> owned;
        std::set<std::pair<std::uint64_t, std::uint64_t>> unlinkedRegularInodes;
        for (const auto &entry : fs::directory_iterator(path)) {
            const auto file = entry.path();
            const auto name = file.filename().string();
            if (name == ".owner") continue;
            if (owned.size() == 5)
                fail(CoreErrorCode::UnsafePath, "Unexpected number of checkpoint staging files");
            if (name == pendingBaseName) {
                struct stat info{};
                if (!inspect(file, info) || !S_ISLNK(info.st_mode) || info.st_uid != geteuid())
                    fail(CoreErrorCode::UnsafePath, "Invalid pending checkpoint base");
                base = fs::read_symlink(file).string();
                if (*base != "empty") checkIdentity(*base, "generation");
                owned.push_back(file);
                continue;
            }
            const auto info = statPrivateRegular(file, "Checkpoint segment is missing or unsafe");
            unlinkedRegularInodes.emplace(info.st_dev, info.st_ino);
            if (file.extension() == ".mlb" && candidate.empty()) {
                checkIdentity(file.stem().string(), "generation");
                candidate = file;
            } else if (name != "manifest" && name != "previous.cbor" && !name.starts_with(".mdm-stage-")) {
                fail(CoreErrorCode::UnsafePath, "Unexpected file in checkpoint staging directory");
            }
            owned.push_back(file);
        }
        if (!candidate.empty()) {
            const auto generation = candidate.stem();
            const auto published = directory / candidate.filename();
            const bool selected = current && std::ranges::any_of(current->segments, [&](const auto &point) {
                return generation == point.generation;
            });
            struct stat archive{}, linked{}, staged{};
            if (base && *base == tipGeneration(current) && !selected
                && !inspect(directory / (generation.string() + ".cbor"), archive)
                && inspect(published, linked) && inspect(candidate, staged)
                && linked.st_dev == staged.st_dev && linked.st_ino == staged.st_ino) {
                removeStage(published);
                if (!syncDirectory(directory)) ioFailure("Cannot sync discarded checkpoint segment");
            }
        }
        for (const auto &file : owned) removeStage(file);
        if (!owned.empty() && !syncDirectory(path)) ioFailure("Cannot sync reclaimed checkpoint staging");
        return unlinkedRegularInodes;
    }

private:
    fs::path directory, path;
};

struct InstalledManifest {
    dev_t device = 0;
    ino_t inode = 0;
    Bytes raw;
};

InstalledManifest writeManifest(const fs::path &directory, const fs::path &pending, const CheckpointManifest &manifest,
    const std::function<bool()> &cancelled, const CheckpointProgress &progress,
    const std::function<void()> &beforeSwitch = {})
{
    const auto path = directory / manifestName;
    const auto staged = pending / "manifest";
    const auto raw = encodeRecord(manifestValue(manifest));
    const Descriptor file(::open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (file.fd < 0) ioFailure("Cannot stage checkpoint manifest");
    std::size_t n = 0;
    while (n != raw.size()) {
        const auto count = ::write(file.fd, raw.data() + n, raw.size() - n);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ioFailure("Cannot write checkpoint manifest");
        n += count;
    }
    if (::fsync(file.fd) != 0) ioFailure("Cannot sync staged checkpoint manifest");
    struct stat stagedInfo{};
    if (::fstat(file.fd, &stagedInfo) != 0 || !S_ISREG(stagedInfo.st_mode) || stagedInfo.st_uid != geteuid()
        || (stagedInfo.st_mode & 077))
        fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint manifest is unsafe");
    if (progress) progress(CheckpointPhase::BeforeManifest);
    cancel(cancelled);
    if (beforeSwitch) beforeSwitch();
    (void)verifyManifestFile(staged, stagedInfo.st_dev, stagedInfo.st_ino, raw);
    if (::rename(staged.c_str(), path.c_str()) != 0) ioFailure("Cannot replace checkpoint manifest");
    if (progress) progress(CheckpointPhase::ManifestVisible);
    if (!syncDirectory(directory)) {
        // The rename may be visible even when its persistence is uncertain.
        // Confirm what a fresh process can find and leave both chains intact.
        const auto visible = readManifest(path, manifest.lineage);
        fail(CoreErrorCode::Storage, visible && encodeRecord(manifestValue(*visible)) == raw
            ? "Checkpoint manifest is visible but its directory sync failed"
            : "Checkpoint manifest directory sync failed and the new manifest is not visible");
    }
    return {stagedInfo.st_dev, stagedInfo.st_ino, raw};
}

void retainManifest(const fs::path &directory, const fs::path &pending, const CheckpointManifest &manifest,
    const std::function<bool()> &stop)
{
    const auto file = directory / (manifest.segments.back().generation + ".cbor");
    const auto raw = encodeRecord(manifestValue(manifest));
    if (const auto prior = readManifest(file, manifest.lineage)) {
        if (encodeRecord(manifestValue(*prior)) != raw)
            fail(CoreErrorCode::RecoveryRequired, "Retained checkpoint manifest differs from the published point");
        return;
    }
    TransformOptions settings;
    settings.cancelled = stop;
    settings.limits.stageBytes = settings.limits.outputBytes = manifestLimit;
    TransformContext context(settings);
    const auto staged = pending / "previous.cbor";
    OutputStage stage(staged, context);
    stage.output().write(reinterpret_cast<const char *>(raw.data()), static_cast<std::streamsize>(raw.size()));
    stage.publish();
    if (::link(staged.c_str(), file.c_str()) != 0) ioFailure("Cannot retain previous checkpoint manifest");
    if (!syncDirectory(directory)) ioFailure("Cannot sync retained checkpoint manifest");
}

TransformOptions readerSettings(const CheckpointLimits &limits, const std::function<bool()> &cancelled)
{
    TransformOptions options;
    options.reader.structure.profile = ValueProfile::Muzaiten;
    options.reader.structure.decodedBudget = limits.decodedBytes;
    options.reader.retainedBudget = limits.verifierBytes;
    options.limits.stageBytes = options.limits.outputBytes = options.limits.serializedBytes = limits.serializedBytes;
    options.cancelled = cancelled;
    return options;
}

struct VerifiedHeader {
    PairedCut cut{};
    std::uint64_t capturedAtMs = 0;
    std::string listener;
};

auto frontiers(const PairedCut &cut)
{
    return std::array{cut.coreFrontier, cut.historyFrontier, cut.applied};
}

bool precedes(const PairedCut &left, const PairedCut &right)
{
    return left.coreFrontier <= right.coreFrontier && left.historyFrontier <= right.historyFrontier
        && left.applied <= right.applied;
}

bool matchesHeader(const CheckpointManifest &manifest, const VerifiedHeader &header)
{
    return frontiers(manifest.cut) == frontiers(header.cut) && manifest.capturedAtMs == header.capturedAtMs;
}

std::string_view frontierMark(const Value &entry, std::string_view store)
{
    const auto *fields = get<Value::Map>(&entry);
    if (!fields || fields->size() != 2 || textMember(entry, "store") != store)
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong source frontier");
    return textMember(entry, "watermark");
}

std::uint64_t frontierNumber(const Value &entry, std::string_view store)
{
    const auto mark = frontierMark(entry, store);
    if (mark.empty()) fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong source frontier");
    std::uint64_t value{};
    const auto [end, error] = std::from_chars(mark.data(), mark.data() + mark.size(), value);
    if (error != std::errc{} || end != mark.data() + mark.size() || std::to_string(value) != mark)
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong source frontier");
    return value;
}

class CheckChain final : public RecordVisitor {
public:
    CheckChain(const CheckpointManifest &expected, RecordVisitor *observer, const std::function<bool()> &cancelled)
        : manifest(expected), capture(observer), stop(cancelled) {}

    void begin(Carrier carrier) override
    {
        if (carrier != Carrier::Mlb) fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment is not MLB");
        if (capture) capture->begin(carrier);
    }

    void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) override
    {
        cancel(stop);
        const auto &point = manifest.segments.at(headers.size());
        if (kind == Header) {
            pending.listener = headers.empty() ? std::string{} : headers.back().listener;
            const auto *extensions = member(body, "extensions");
            if (member(extensions, checkpointListenerMember)) {
                const auto id = textMember(*extensions, checkpointListenerMember);
                checkIdentity(id, "listener");
                if ((!pending.listener.empty() && pending.listener != id)
                    || (!manifest.localListener.empty() && manifest.localListener != id))
                    fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain has conflicting local listener identities");
                pending.listener = id;
            }
            if (textMember(body, "generation") != point.generation || textMember(body, "profile") != "private"
                || textMember(body, "origin") != manifest.lineage.coreOrigin)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong generation or origin");
            const auto &frontier = items(member(body, "frontier"));
            if (frontier.size() != 6 || frontierMark(frontier[3], "installation") != manifest.lineage.installation
                || frontierMark(frontier[4], "core-origin") != manifest.lineage.coreOrigin
                || frontierMark(frontier[5], "history-origin") != manifest.lineage.historyOrigin)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong source frontier");
            const auto pair = frontierNumber(frontier[2], "pair");
            pending.cut = {frontierNumber(frontier[0], "core"), frontierNumber(frontier[1], "history"), pair, pair, pair, 0, {}};
            pending.capturedAtMs = number(body, "created_at");
            if ((!headers.empty() && !precedes(headers.back().cut, pending.cut))
                || (headers.size() + 1 == manifest.segments.size() && !matchesHeader(manifest, pending)))
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong source frontier");
        } else if (kind == Section) {
            const auto playlist = std::string(textMember(body, "playlist"));
            const auto secKind = std::string(textMember(body, "kind"));
            if (playlist.empty() || secKind.empty())
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint section is missing its playlist identity or kind");
            const auto [it, inserted] = sectionKinds.try_emplace(playlist, secKind);
            if (!inserted && it->second != secKind)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain changes playlist document kind");
        }
        if (capture) capture->record(carrier, kind, body, raw);
    }

    void finish(const Digest &digest) override
    {
        cancel(stop);
        if (manifest.segments.at(headers.size()).digest != digest)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment trailer differs from its manifest");
        headers.push_back(pending);
        if (capture) capture->finish(digest);
    }

    void historyMeaning(std::string_view id, const Digest &meaning) override
    {
        if (capture) capture->historyMeaning(id, meaning);
    }

    std::vector<VerifiedHeader> headers;

private:
    const CheckpointManifest &manifest;
    RecordVisitor *capture;
    const std::function<bool()> &stop;
    VerifiedHeader pending;
    std::map<std::string, std::string> sectionKinds;
};

class SegmentInput final : public std::streambuf {
public:
    explicit SegmentInput(const fs::path &file) : input(::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK))
    {
        if (input.fd < 0) {
            if (errno == ENOENT || errno == ELOOP)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment is missing or unsafe");
            ioFailure("Cannot open checkpoint segment");
        }
        struct stat info{};
        if (::fstat(input.fd, &info) != 0) ioFailure("Cannot inspect checkpoint segment");
        if (!S_ISREG(info.st_mode) || info.st_uid != geteuid())
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment is missing or unsafe");
        if (info.st_mode & changeableByOthers)
            fail(CoreErrorCode::RecoveryRequired, "Other users can change a checkpoint segment. Remove their write permission");
    }

private:
    int_type underflow() override
    {
        ssize_t count;
        do {
            count = ::read(input.fd, bytes.data(), bytes.size());
        } while (count < 0 && errno == EINTR);
        if (count < 0) throw CodecError("FRAME-IO");
        if (count == 0) return traits_type::eof();
        setg(bytes.data(), bytes.data(), bytes.data() + count);
        return traits_type::to_int_type(*gptr());
    }

    Descriptor input;
    std::array<char, 16384> bytes;
};

void readChain(const fs::path &directory, const CheckpointManifest &manifest, std::size_t length,
    TransformContext &context, CheckChain &verify, OutputStage *staged = nullptr,
    std::optional<std::uint64_t> *remainingDecoded = nullptr, VerifiedStage *verifiedStage = nullptr)
{
    std::optional<SegmentInput> input;
    std::optional<HashingInput> hashing;
    std::optional<CountedInput> counted;
    std::optional<OutputStage::DescriptorIdentity> stageIdentityBefore;
    std::istream stream(nullptr);
    const auto open = [&](std::size_t i, std::uint64_t &count) -> std::istream & {
        context.checkpoint();
        stream.exceptions(std::ios::goodbit);
        stream.rdbuf(nullptr);
        counted.reset();
        hashing.reset();
        std::streambuf *source;
        if (staged && i + 1 == length) {
            auto &rewound = staged->rewind();
            stageIdentityBefore = staged->descriptorIdentity();
            if (verifiedStage) {
                hashing.emplace(*rewound.rdbuf());
                source = &*hashing;
            } else {
                source = rewound.rdbuf();
            }
        } else {
            input.emplace(segmentPath(directory, manifest.segments[i]));
            source = &*input;
        }
        counted.emplace(*source, count, context.options.limits.serializedBytes, context.options.cancelled);
        stream.rdbuf(&*counted);
        stream.exceptions(std::ios::badbit);
        return stream;
    };
    // The preview has a limit of its own, so that each segment counts once.
    std::uint64_t previewed = 0;
    auto reader = context.options.reader;
    reader.preview = [&](std::size_t i) -> std::istream & {
        try {
            return open(i, previewed);
        } catch (const Failure &failure) {
            // The strict read names a segment that is missing or unsafe.
            if (failure.error.code != CoreErrorCode::RecoveryRequired && failure.error.code != CoreErrorCode::Storage) throw;
            throw CodecError("FRAME-IO");
        }
    };
    (void)readObserved(length - 1, reader, [&](std::size_t i) -> std::istream & {
        return open(i, context.report.serializedBytes);
    }, &verify, true, remainingDecoded);
    if (staged && verifiedStage) {
        if (!hashing || !stageIdentityBefore
            || stream.peek() != std::char_traits<char>::eof()
            || staged->descriptorIdentity() != *stageIdentityBefore
            || hashing->bytes() != stageIdentityBefore->size)
            fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment changed during verification");
        *verifiedStage = {
            stageIdentityBefore->device,
            stageIdentityBefore->inode,
            hashing->bytes(),
            hashing->finish(),
        };
    }
}

struct CandidateClosure {};

std::string verifyChain(const fs::path &directory, const CheckpointManifest &manifest, TransformContext &context,
    OutputStage *staged = nullptr, RecordVisitor *capture = nullptr, const CheckpointManifest *compacting = nullptr,
    bool tryClosure = false, std::optional<std::uint64_t> *remainingDecoded = nullptr,
    VerifiedStage *verifiedStage = nullptr)
{
    CheckChain verify(manifest, capture, context.options.cancelled);
    const auto lastVerified = [&] {
        if (verify.headers.empty()) return std::string();
        return ". Last verified segment is " + pointLabel(manifest.segments[verify.headers.size() - 1]);
    };
    try {
        readChain(directory, manifest, manifest.segments.size(), context, verify, staged, remainingDecoded, verifiedStage);
    } catch (const BundleChainError &error) {
        if (tryClosure && error.cause == "MLB-CLOSURE") throw CandidateClosure{};
        if (compacting && error.cause == "MLB-CLOSURE")
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot compact checkpoint losslessly (MLB-CLOSURE). Verified chain retained at "
                + pointLabel(compacting->segments.back()));
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain refused (" + error.cause + ")" + lastVerified());
    } catch (const Failure &failure) {
        if (failure.error.code != CoreErrorCode::RecoveryRequired) throw;
        fail(CoreErrorCode::RecoveryRequired, failure.error.detail + lastVerified());
    }
    return verify.headers.back().listener;
}

class DirectoryView {
public:
    explicit DirectoryView(const fs::path &path) : directory(readableDirectory(path))
    {
        if (::lstat(directory.c_str(), &initial) != 0) ioFailure("Cannot inspect checkpoint directory");
    }

    void confirm() const
    {
        struct stat current{};
        if (::lstat(directory.c_str(), &current) != 0 && errno != ENOENT)
            ioFailure("Cannot recheck checkpoint directory");
        const auto stamp = [](const struct stat &info) {
            return std::tuple{info.st_dev, info.st_ino, info.st_mtim.tv_sec, info.st_mtim.tv_nsec,
                info.st_ctim.tv_sec, info.st_ctim.tv_nsec};
        };
        if (stamp(current) != stamp(initial))
            fail(CoreErrorCode::Busy, "Checkpoint directory changed during inspection. Retry discovery");
    }

    fs::path directory;

private:
    struct stat initial{};
};

bool validIdentity(std::string_view text, std::string_view type)
{
    try {
        checkIdentity(text, type);
        return true;
    } catch (const CodecError &) {
        return false;
    } catch (const Failure &) {
        return false;
    }
}

std::optional<CheckpointLineage> lineageNamed(std::string_view name)
{
    const auto first = name.find("_origin_");
    if (first == name.npos) return std::nullopt;
    const auto second = name.find("_origin_", first + 1);
    if (second == name.npos) return std::nullopt;
    const auto installation = name.substr(0, first);
    const auto core = name.substr(first + 1, second - first - 1);
    const auto history = name.substr(second + 1);
    if (!GenerationId::parse(installation) || !validIdentity(core, "origin") || !validIdentity(history, "origin"))
        return std::nullopt;
    return CheckpointLineage{std::string(installation), std::string(core), std::string(history)};
}

bool samePoint(const BundleRecoveryPoint &left, const BundleRecoveryPoint &right)
{
    return left.generation == right.generation && left.digest == right.digest;
}

bool beginsWith(std::span<const BundleRecoveryPoint> series, std::span<const BundleRecoveryPoint> prefix)
{
    return series.size() >= prefix.size() && std::ranges::equal(series.first(prefix.size()), prefix, samePoint);
}

CheckpointRecoveryPoint recoveryPoint(const CheckpointManifest &manifest, std::size_t length,
    const VerifiedHeader &header, CheckpointPointKind kind, const std::optional<CheckpointManifest> &current)
{
    CheckpointManifest selected = manifest;
    selected.segments.resize(length);
    selected.cut = header.cut;
    selected.localListener = header.listener;
    selected.capturedAtMs = header.capturedAtMs;
    if (kind == CheckpointPointKind::Prefix) selected.completedAtMs = 0;
    const auto *through = current && beginsWith(current->segments, selected.segments) ? &*current
        : kind == CheckpointPointKind::Prefix ? &manifest : nullptr;
    if (!through) return {std::move(selected), kind, std::nullopt, {}};
    return {std::move(selected), kind, through->segments.back(),
        {through->segments.begin() + length, through->segments.end()}};
}

bool preferredTo(const CheckpointRecoveryPoint &left, const CheckpointRecoveryPoint &right)
{
    if (samePoint(left.manifest.segments.back(), right.manifest.segments.back()))
        return left.kind != CheckpointPointKind::Prefix || right.kind == CheckpointPointKind::Prefix;
    if (beginsWith(left.manifest.segments, right.manifest.segments)) return true;
    const auto &a = left.manifest.cut;
    const auto &b = right.manifest.cut;
    return precedes(b, a) && frontiers(a) != frontiers(b);
}

void keepBest(std::vector<CheckpointRecoveryPoint> &points, CheckpointRecoveryPoint candidate)
{
    if (std::ranges::any_of(points, [&](const auto &saved) { return preferredTo(saved, candidate); })) return;
    std::erase_if(points, [&](const auto &saved) { return preferredTo(candidate, saved); });
    points.push_back(std::move(candidate));
}

struct ChainCheck {
    std::vector<VerifiedHeader> headers;
    std::string issue;
};

class Discovery {
public:
    Discovery(const CheckpointLimits &limits, const std::function<bool()> &stop)
        : settings(readerSettings(limits, stop)), context(settings), remainingDecoded(limits.decodedBytes) {}

    CheckpointRecoveryScan scan(const fs::path &directory, CheckpointDiscovery mode)
    {
        const DirectoryView root(directory);
        std::vector<CheckpointLineage> lineages;
        for (const auto &entry : fs::directory_iterator(root.directory)) {
            visit();
            if (auto lineage = lineageNamed(entry.path().filename().string());
                lineage && entry.symlink_status().type() == fs::file_type::directory) {
                if (lineages.size() == maxDiscoveryLineages)
                    fail(CoreErrorCode::ResourceRefused, "Checkpoint discovery lineage limit exceeded");
                lineages.push_back(std::move(*lineage));
            }
        }
        std::ranges::sort(lineages);
        CheckpointRecoveryScan result;
        for (const auto &lineage : lineages) {
            auto found = scanLineage(root.directory, lineage, mode);
            if (found.current != CheckpointRecoveryLineage::Current::Missing || !found.currentIssue.empty()
                || !found.points.empty())
                result.lineages.push_back(std::move(found));
        }
        root.confirm();
        context.checkpoint();
        result.serializedBytes = context.report.serializedBytes;
        result.decodedBytes = *settings.reader.structure.decodedBudget - *remainingDecoded;
        result.segmentsVerified = segmentsVerified;
        return result;
    }

    CheckpointRecoveryPoint exact(const fs::path &directory, const CheckpointLineage &lineage,
        const BundleRecoveryPoint &wanted)
    {
        const DirectoryView root(directory);
        const DirectoryView source(namespaceFor(root.directory, lineage));
        const auto current = manifestAt(source.directory / manifestName, lineage);
        const auto verify = [&](const CheckpointManifest &manifest, CheckpointPointKind kind)
            -> std::optional<CheckpointRecoveryPoint> {
            const auto match = std::ranges::find_if(manifest.segments, [&](const auto &point) { return samePoint(wanted, point); });
            if (match == manifest.segments.end()) return std::nullopt;
            const auto length = static_cast<std::size_t>(match - manifest.segments.begin() + 1);
            const auto checked = check(source.directory, manifest, length);
            if (!checked.issue.empty()) return std::nullopt;
            if (length != manifest.segments.size()) kind = CheckpointPointKind::Prefix;
            return recoveryPoint(manifest, length, checked.headers.back(), kind, current.manifest);
        };

        std::optional<CheckpointRecoveryPoint> selected;
        if (current.manifest && samePoint(current.manifest->segments.back(), wanted))
            selected = verify(*current.manifest, CheckpointPointKind::Current);
        if (!selected) {
            const auto retained = manifestAt(source.directory / (wanted.generation + ".cbor"), lineage, wanted.generation);
            if (retained.manifest) selected = verify(*retained.manifest, CheckpointPointKind::Retained);
        }
        if (!selected && current.manifest && !samePoint(current.manifest->segments.back(), wanted))
            selected = verify(*current.manifest, CheckpointPointKind::Current);
        if (!selected) {
            for (const auto &retained : archives(source.directory, lineage).manifests) {
                if (retained.segments.back().generation == wanted.generation) continue;
                selected = verify(retained, CheckpointPointKind::Retained);
                if (selected) break;
            }
        }
        source.confirm();
        root.confirm();
        context.checkpoint();
        if (!selected) fail(CoreErrorCode::RecoveryRequired, "Requested checkpoint generation and digest did not verify");
        return std::move(*selected);
    }

private:
    struct ManifestRead {
        std::optional<CheckpointManifest> manifest;
        std::string issue;
    };

    struct Archives {
        std::vector<CheckpointManifest> manifests;
        bool found = false;
    };

    void visit()
    {
        context.checkpoint();
        if (++entries > maxDiscoveryEntries)
            fail(CoreErrorCode::ResourceRefused, "Checkpoint discovery directory entry limit exceeded");
    }

    ManifestRead manifestAt(const fs::path &file, const CheckpointLineage &lineage, std::string_view expectedTip = {})
    {
        context.checkpoint();
        if (++manifestReads > maxDiscoveryManifests)
            fail(CoreErrorCode::ResourceRefused, "Checkpoint discovery manifest limit exceeded");
        const auto read = result([&] { return readManifest(file, lineage); });
        if (!read) {
            if (read.error().code != CoreErrorCode::Rejected && read.error().code != CoreErrorCode::RecoveryRequired)
                throw Failure{read.error()};
            return {std::nullopt, read.error().detail};
        }
        if (*read && !expectedTip.empty() && (*read)->segments.back().generation != expectedTip)
            return {std::nullopt, "Retained manifest filename does not match its checkpoint generation"};
        return {std::move(*read), {}};
    }

    Archives archives(const fs::path &directory, const CheckpointLineage &lineage)
    {
        Archives found;
        for (const auto &entry : fs::directory_iterator(directory)) {
            visit();
            const auto &path = entry.path();
            if (path.extension() != ".cbor") continue;
            const auto stem = path.stem().string();
            if (!validIdentity(stem, "generation")) continue;
            found.found = true;
            if (auto read = manifestAt(path, lineage, stem); read.manifest)
                found.manifests.push_back(std::move(*read.manifest));
        }
        // Read descendants first so a verified chain can prove its retained prefixes.
        std::ranges::sort(found.manifests, [](const auto &a, const auto &b) {
            return a.segments.size() > b.segments.size();
        });
        return found;
    }

    ChainCheck check(const fs::path &directory, const CheckpointManifest &manifest, std::size_t length)
    {
        CheckChain verifier(manifest, nullptr, settings.cancelled);
        std::string issue;
        try {
            readChain(directory, manifest, length, context, verifier, nullptr, &remainingDecoded);
        } catch (const BundleChainError &error) {
            if (error.cause == "FRAME-IO") fail(CoreErrorCode::Storage, "Checkpoint segment I/O failed");
            issue = "Checkpoint chain refused (" + error.cause + ")";
        } catch (const Failure &failure) {
            if (failure.error.code != CoreErrorCode::RecoveryRequired) throw;
            issue = failure.error.detail;
        }
        segmentsVerified += verifier.headers.size();
        return {std::move(verifier.headers), std::move(issue)};
    }

    ChainCheck checkWithPrefix(const fs::path &directory, const CheckpointManifest &manifest)
    {
        auto checked = check(directory, manifest, manifest.segments.size());
        if (checked.issue.empty() || checked.headers.empty()) return checked;
        // Observer records from a failed read locate the boundary. Only a
        // successful strict read through that boundary certifies the prefix.
        auto prefix = check(directory, manifest, checked.headers.size());
        if (!prefix.issue.empty())
            fail(CoreErrorCode::Busy, "Checkpoint prefix changed during inspection. Retry discovery");
        return {std::move(prefix.headers), std::move(checked.issue)};
    }

    CheckpointRecoveryLineage scanLineage(const fs::path &root, const CheckpointLineage &lineage, CheckpointDiscovery mode)
    {
        using Current = CheckpointRecoveryLineage::Current;
        const DirectoryView source(namespaceFor(root, lineage));
        CheckpointRecoveryLineage found{lineage, Current::Missing, {}, std::nullopt, {}};
        auto current = manifestAt(source.directory / manifestName, lineage);
        found.currentIssue = std::move(current.issue);
        ChainCheck verified;
        if (current.manifest) {
            verified = checkWithPrefix(source.directory, *current.manifest);
            found.unverifiedCurrentSuffix.emplace(current.manifest->segments.begin() + verified.headers.size(),
                current.manifest->segments.end());
            found.currentIssue = std::move(verified.issue);
            if (found.currentIssue.empty()) {
                found.current = Current::Verified;
                found.points.push_back(recoveryPoint(*current.manifest, verified.headers.size(), verified.headers.back(),
                    CheckpointPointKind::Current, current.manifest));
                if (mode == CheckpointDiscovery::IncludeEarlier) {
                    for (auto length = verified.headers.size() - 1; length > 0; --length)
                        found.points.push_back(recoveryPoint(*current.manifest, length, verified.headers[length - 1],
                            CheckpointPointKind::Prefix, current.manifest));
                }
                source.confirm();
                return found;
            }
            if (!verified.headers.empty())
                found.points.push_back(recoveryPoint(*current.manifest, verified.headers.size(), verified.headers.back(),
                    CheckpointPointKind::Prefix, current.manifest));
        }
        if (!found.currentIssue.empty()) found.current = Current::Damaged;

        const auto retained = archives(source.directory, lineage);
        const auto *cachedManifest = current.manifest ? &*current.manifest : nullptr;
        for (const auto &manifest : retained.manifests) {
            context.checkpoint();
            const auto length = manifest.segments.size();
            if (cachedManifest && beginsWith(std::span(cachedManifest->segments).first(verified.headers.size()), manifest.segments)) {
                const auto &header = verified.headers[length - 1];
                if (matchesHeader(manifest, header))
                    keepBest(found.points, recoveryPoint(manifest, length, header, CheckpointPointKind::Retained, current.manifest));
                continue;
            }
            auto checked = checkWithPrefix(source.directory, manifest);
            if (checked.headers.empty()) continue;
            const auto kind = checked.issue.empty() ? CheckpointPointKind::Retained : CheckpointPointKind::Prefix;
            keepBest(found.points, recoveryPoint(manifest, checked.headers.size(), checked.headers.back(), kind, current.manifest));
            cachedManifest = &manifest;
            verified = std::move(checked);
        }
        if (found.points.empty() && found.current == Current::Missing && retained.found)
            found.currentIssue = "No retained checkpoint manifest or prefix verified";
        std::ranges::sort(found.points, {}, [](const auto &point) { return point.manifest.segments.back().generation; });
        source.confirm();
        return found;
    }

    TransformOptions settings;
    TransformContext context;
    std::optional<std::uint64_t> remainingDecoded;
    std::size_t entries = 0, manifestReads = 0, segmentsVerified = 0;
};

bool advanced(const PairedCut &cut, const PairedCut &previous)
{
    if (cut.coreFrontier < previous.coreFrontier || cut.historyFrontier < previous.historyFrontier
        || cut.applied < previous.applied)
        fail(CoreErrorCode::RecoveryRequired, "Paired stores are behind the published checkpoint");
    return cut.coreFrontier != previous.coreFrontier || cut.historyFrontier != previous.historyFrontier
        || cut.applied != previous.applied;
}

struct Publication {
    fs::path root;
    CheckpointMode mode;
    CheckpointDirectoryIdentity rootIdentity{};
    CheckpointLimits limits;
    CheckpointProgress progress;
    CheckpointOutcome outcome;
    std::unique_ptr<CheckpointInventory> inventory;
    std::optional<Descriptor> lock;
    std::optional<CheckpointManifest> prior, priorDraft;
    std::optional<CheckpointKnown> known;
    Clock::duration priorVerify{};
    bool unchanged = false;
};

auto checkpointFileVersions(const fs::path &directory, const CheckpointManifest &manifest)
{
    std::map<fs::path, ScanReadWitness> files;
    const auto observe = [&](const fs::path &path) {
        const auto version = scanPathWitness(path.native());
        if (!version) fail(CoreErrorCode::RecoveryRequired, "A checkpoint file is unavailable");
        files.emplace(path, *version);
    };
    observe(directory / manifestName);
    for (const auto &segment : manifest.segments) observe(segmentPath(directory, segment));
    return files;
}

std::string pointDigest(const CheckpointManifest &manifest)
{
    const auto &digest = manifest.segments.back().digest;
    return muzaiten::native::toHex(std::span<const std::uint8_t>(digest.data(), digest.size()));
}

bool rollsOver(const Publication &work)
{
    // A chain whose queue hints are too large to restore is replaced by a new
    // root, because every later point would keep the segment that holds them.
    return work.mode == CheckpointMode::Rollover && work.prior
        && (work.prior->segments.size() == maxSegments || work.inventory->previousHintsExceedRestore());
}

void readPrior(Publication &work, const fs::path &directory, const std::function<bool()> &stop)
{
    auto &prior = work.prior;
    const auto settings = readerSettings(work.limits, stop);
    try {
        work.outcome.verifiedFiles = checkpointFileVersions(directory, *prior);
        TransformContext previous(settings);
        if (work.unchanged) {
            prior->localListener = verifyChain(directory, *prior, previous);
        } else {
            work.inventory->replay([&](auto &observer) {
                prior->localListener = verifyChain(directory, *prior, previous, nullptr, &observer);
            });
        }
        if (checkpointFileVersions(directory, *prior) != work.outcome.verifiedFiles)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint files changed during verification");
        if (!prior->localListener.empty() && prior->localListener != work.outcome.manifest.localListener)
            fail(CoreErrorCode::RecoveryRequired, "The published checkpoint belongs to a different listener");
    } catch (const Failure &failure) {
        if (failure.error.code != CoreErrorCode::RecoveryRequired
            || failure.error.detail.find("DRAFT-MISMATCH") == std::string::npos)
            throw;
        if (work.mode == CheckpointMode::Compact)
            fail(CoreErrorCode::RecoveryRequired,
                "Published recovery checkpoint uses an incompatible draft format and cannot be compacted; advance to start a fresh checkpoint.");
        work.priorDraft = std::move(prior);
        prior.reset();
        work.inventory->resetPrevious();
        work.outcome.verifiedFiles.clear();
    }
    // A point from an older root does not name its listener and is written again.
    if (work.unchanged && (!prior || prior->localListener.empty())) {
        work.unchanged = false;
        if (prior) readPrior(work, directory, stop);
    }
}

// Opens the destination and reads the published point. Everything that can
// refuse a copy without the stores is found here.
void openDestination(Publication &work, const PairedCut &cut, const std::function<bool()> &stop)
{
    requireDirectory(work.root, work.rootIdentity);
    const auto directory = namespaceFor(work.root, work.outcome.manifest.lineage);
    makeNamespace(work.root, directory);
    work.lock.emplace(::open((directory / ".writer").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (work.lock->fd < 0) ioFailure("Cannot open checkpoint writer lock");
    struct stat lockInfo{};
    if (::fstat(work.lock->fd, &lockInfo) != 0 || !S_ISREG(lockInfo.st_mode) || lockInfo.st_uid != geteuid()
        || (lockInfo.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Invalid checkpoint writer lock");
    if (::flock(work.lock->fd, LOCK_EX | LOCK_NB) != 0)
        fail(CoreErrorCode::Busy, "Another writer is publishing this checkpoint lineage");

    // A retry may encounter a verified manifest whose final sync was
    // uncertain. Establish directory durability before reusing that point.
    if (!syncDirectory(directory)) ioFailure("Cannot sync checkpoint namespace");
    work.prior = readManifest(directory / manifestName, work.outcome.manifest.lineage);
    if (!work.prior) return;
    if (rollsOver(work) && !work.inventory->keepsEveryBody()) throw CheckpointInventory::BodyNeeded{};
    const auto start = Clock::now();
    // An automatic copy of a point that is already published has nothing to add.
    // The stamps prove that. Equal counters without them need the comparison.
    const auto &source = work.outcome.source;
    work.unchanged = work.mode == CheckpointMode::Rollover && !advanced(cut, work.prior->cut) && work.known
        && !source.coreStamp.empty() && !source.historyStamp.empty()
        && work.known->source == CheckpointSource{pointDigest(*work.prior), source.coreStamp, source.historyStamp};
    if (work.unchanged && !work.known->files.empty()) {
        auto files = checkpointFileVersions(directory, *work.prior);
        if (std::ranges::equal(files, work.known->files, [](const auto &now, const auto &then) {
                return now.first == then.first && scanWitnessMatchesPersisted(then.second, now.second);
            })) {
            work.prior->localListener = work.outcome.manifest.localListener;
            work.outcome.verifiedFiles = std::move(files);
            return;
        }
    }
    work.outcome.filesRead = true;
    readPrior(work, directory, stop);
    // The graph of a verified chain is large and the copy needs another one later.
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
    work.priorVerify = Clock::now() - start;
}

std::string lastStamp(const auto &store)
{
    Query row(PairProtocol::sql(store), "SELECT token FROM ops_stamp ORDER BY serial DESC LIMIT 1");
    return row.next() ? std::string(row.text(0)) : std::string();
}

void captureCheckpoint(Publication &work, const PairedRead &read, const std::function<bool()> &stop)
{
    auto &manifest = work.outcome.manifest;
    manifest.capturedAtMs = now();
    CheckpointInventory::identify(read, manifest);
    work.outcome.source.coreStamp = lastStamp(read.core);
    work.outcome.source.historyStamp = lastStamp(read.history);
    // The snapshots stay pinned while the published chain is read, which can take
    // long on a slow drive.
    const std::function<void()> check = work.mode == CheckpointMode::Compact ? [] {}
        : CheckpointInventory::pinnedCheck(read, work.limits, work.outcome.metrics, stop);
    const std::function<bool()> limited = [&, calls = 0U]() mutable {
        if (calls++ % 1024 == 0) check();
        return stop && stop();
    };
    if (work.mode != CheckpointMode::Compact && work.progress) work.progress(CheckpointPhase::Pinned);
    const auto attempt = [&](bool everyBody) {
        work.lock.reset();
        work.prior.reset();
        work.priorDraft.reset();
        work.inventory = std::make_unique<CheckpointInventory>(work.limits.scratchBytes, everyBody);
        // Compaction reads the published chain only, after the stores are released.
        if (work.mode == CheckpointMode::Compact) return;
        openDestination(work, read.cut, limited);
        check();
        if (work.unchanged) return;
        work.outcome.compared = true;
        if (!everyBody && rollsOver(work)) throw CheckpointInventory::BodyNeeded{};
        work.inventory->capture(read, work.limits, work.outcome.metrics, stop);
    };
    try {
        try {
            attempt(work.mode == CheckpointMode::Compact);
        } catch (const CheckpointInventory::BodyNeeded &) {
            attempt(true);
        }
    } catch (...) {
        InventoryReleaseGuard release{work.inventory};
        work.lock.reset();
        throw;
    }
}

void writeCheckpoint(Publication &work, const PairedCut &cut, const std::function<bool()> &stop)
{
    auto &next = work.outcome.manifest;
    auto &metrics = work.outcome.metrics;
    const bool compact = work.mode == CheckpointMode::Compact;
    if (compact) openDestination(work, cut, stop);
    requireDirectory(work.root, work.rootIdentity);
    const auto directory = namespaceFor(work.root, next.lineage);
    auto &prior = work.prior;
    auto &inventory = *work.inventory;
    const auto settings = readerSettings(work.limits, stop);
    PendingPublication pending(directory);
    const auto &manifestOnDisk = prior ? prior : work.priorDraft;
    const auto reclaimedInodes = pending.reclaim(manifestOnDisk);
    if (prior && !reclaimedInodes.empty()) {
        // Reclaiming leftover staging hard links after an interrupted publish
        // updates st_ctime on the already-verified segment inode without altering its content.
        for (auto &[path, version] : work.outcome.verifiedFiles) {
            const auto updated = scanPathWitness(path.native());
            if (!updated) fail(CoreErrorCode::RecoveryRequired, "A checkpoint file is unavailable");
            if (*updated == version) continue;
            if (!reclaimedInodes.contains({version.device, version.inode})
                || updated->device != version.device || updated->inode != version.inode
                || updated->signature != version.signature)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint files changed during verification");
            version = *updated;
        }
    }
    if (work.unchanged) {
        next = *prior;
        return;
    }
    const bool rollover = rollsOver(work);
    if (compact && !prior) fail(CoreErrorCode::Unopened, "There is no published checkpoint to compact");
    if (compact) {
        // Compaction preserves the published cut and takes its installation's
        // listener from the matching pair when an older root omitted it.
        next.cut = prior->cut;
        next.capturedAtMs = prior->capturedAtMs;
    } else {
        next.cut = cut;
        inventory.pruneExtensions(stop);
        inventory.placeListenWitnesses(stop);
        if (prior) {
            const bool changed = advanced(cut, prior->cut);
            const bool different = inventory.compareAdvance(stop);
            if (!changed && different)
                fail(CoreErrorCode::RecoveryRequired, checkpointDiverged);
            inventory.validatePassages(stop);
            if (!changed && !prior->localListener.empty()) {
                work.outcome.manifest = *prior;
                return;
            }
            if (!rollover && prior->segments.size() == maxSegments)
                fail(CoreErrorCode::ResourceRefused, "Checkpoint chain reached 16 segments. Verified chain retained at "
                    + pointLabel(prior->segments.back()) + ". Advancing requires a lossless standalone root");
            next.segments = prior->segments;
        } else {
            inventory.validatePassages(stop);
        }
    }

    const auto generation = TypeId::mint("generation").format();
    auto stagingSettings = settings;
    std::optional<TransformContext> stageContext;
    std::optional<std::uint64_t> remainingDecoded(work.limits.decodedBytes);
    std::uint64_t rejectedBytes = 0;
    const auto stageAndVerify = [&](bool tryClosure) -> std::pair<std::unique_ptr<OutputStage>, VerifiedStage> {
        next.segments.push_back({generation, {}});
        const auto &tip = next.segments.back();
        const auto candidate = segmentPath(pending.folder(), tip);
        stagingSettings.limits.stageBytes = settings.limits.stageBytes - rejectedBytes;
        stageContext.emplace(stagingSettings);
        auto stage = std::make_unique<OutputStage>(candidate, *stageContext);
        next.segments.back().digest = inventory.writeDocument(stage->output(),
            compact ? CheckpointInventory::Previous : CheckpointInventory::Held, next,
            next.segments.size() > 1 ? &next.segments[next.segments.size() - 2] : nullptr, metrics, stop);
        TransformContext verification(settings);
        VerifiedStage verifiedStage;
        verifyChain(directory, next, verification, stage.get(), nullptr, compact ? &*prior : nullptr,
            tryClosure, rollover ? &remainingDecoded : nullptr, &verifiedStage);
        return {std::move(stage), verifiedStage};
    };
    const auto candidateVerify = Clock::now();
    std::unique_ptr<OutputStage> stage;
    VerifiedStage verifiedStage;
    if (rollover) {
        // Reserve room for the next dirty cut. Every candidate is verified
        // against the exact retained ancestor prefix it names, including
        // private passage closure.
        inventory.snapshotPriorAncestors();
        const auto longest = prior->segments.size() == maxSegments ? maxSegments - 2 : prior->segments.size();
        for (std::size_t prefix = 0; prefix <= longest; ++prefix) {
            cancel(stop);
            next.segments.assign(prior->segments.begin(), prior->segments.begin() + prefix);
            inventory.resetPrevious();
            if (prefix) {
                TransformContext previous(settings);
                inventory.replay([&](auto &observer) {
                    CheckChain check(*prior, &observer, stop);
                    readChain(directory, *prior, prefix, previous, check, nullptr, &remainingDecoded);
                });
                (void)inventory.compareAdvance(stop);
            }
            if (!inventory.prepareRolloverCandidate(stop))
                continue;
            try {
                std::tie(stage, verifiedStage) = stageAndVerify(true);
                break;
            } catch (const CandidateClosure &) {
                rejectedBytes += stageContext->report.stagedBytes;
            }
        }
        if (!stage)
            fail(CoreErrorCode::RecoveryRequired, "Cannot roll over checkpoint losslessly. Verified chain retained at "
                + pointLabel(prior->segments.back()));
    } else {
        std::tie(stage, verifiedStage) = stageAndVerify(false);
    }
    metrics.verify = std::chrono::duration_cast<std::chrono::milliseconds>(work.priorVerify + (Clock::now() - candidateVerify));
    metrics.serializedBytes = stageContext->report.stagedBytes;
    const auto &tip = next.segments.back();
    if (verifiedStage.bytes != metrics.serializedBytes)
        fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment size disagrees with verification");
    const dev_t verifiedDev = static_cast<dev_t>(verifiedStage.device);
    const ino_t verifiedIno = static_cast<ino_t>(verifiedStage.inode);
    metrics.scratchBytes = std::max(metrics.scratchBytes, inventory.bytes());
    requireDirectory(work.root, work.rootIdentity);
    if (manifestOnDisk) retainManifest(directory, pending.folder(), *manifestOnDisk, stop);
    if (work.progress) work.progress(CheckpointPhase::BeforeSegment);
    cancel(stop);
    requireDirectory(work.root, work.rootIdentity);
    stage->publish();
    const auto candidatePath = segmentPath(pending.folder(), tip);
    const auto publishedPath = segmentPath(directory, tip);
    const auto stagedInfo = statPrivateRegular(candidatePath, "Staged checkpoint segment is missing or unsafe");
    if (stagedInfo.st_dev != verifiedDev || stagedInfo.st_ino != verifiedIno)
        fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment was replaced before publication");
    if (stagedInfo.st_size < 0 || static_cast<std::uint64_t>(stagedInfo.st_size) != verifiedStage.bytes)
        fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment changed before publication");
    if (work.progress) work.progress(CheckpointPhase::SegmentStaged);
    requireDirectory(work.root, work.rootIdentity);
    {
        const auto currentCandidate = statPrivateRegular(candidatePath, "Staged checkpoint segment is missing or unsafe");
        if (currentCandidate.st_dev != verifiedDev || currentCandidate.st_ino != verifiedIno)
            fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment was replaced before publication");
    }
    pending.linkSegment(tip, manifestOnDisk);
    if (work.progress) work.progress(CheckpointPhase::SegmentDurable);
    next.completedAtMs = now();
    const auto verifyRetainedSegments = [&](std::map<fs::path, ScanReadWitness> *out) {
        for (std::size_t i = 0; i + 1 < next.segments.size(); ++i) {
            const auto path = segmentPath(directory, next.segments[i]);
            const auto priorVersion = work.outcome.verifiedFiles.find(path);
            const auto currentVersion = scanPathWitness(path.native());
            if (priorVersion == work.outcome.verifiedFiles.end() || !currentVersion
                || priorVersion->second != *currentVersion)
                fail(CoreErrorCode::RecoveryRequired, "A retained checkpoint segment changed during publication");
            if (out) out->emplace(path, *currentVersion);
        }
    };
    const auto installedManifest = writeManifest(directory, pending.folder(), next, stop, [&](CheckpointPhase phase) {
        if (work.progress) work.progress(phase);
        requireDirectory(work.root, work.rootIdentity);
    }, [&] {
        // Bind the published segment name to the verified descriptor identity and
        // raw digest before switching current.cbor so a mutation cannot become Current.
        requireDirectory(work.root, work.rootIdentity);
        const auto currentCandidate = statPrivateRegular(candidatePath, "Staged checkpoint segment is missing or unsafe");
        if (currentCandidate.st_dev != verifiedDev || currentCandidate.st_ino != verifiedIno)
            fail(CoreErrorCode::RecoveryRequired, "Staged checkpoint segment was replaced before publication");
        verifyRetainedSegments(nullptr);
        (void)verifyPublishedSegment(publishedPath, verifiedDev, verifiedIno,
            verifiedStage.bytes, verifiedStage.sha256, stop);
    });
    work.outcome.published = true;
    stage.reset();
    pending.reclaim(next);
    requireDirectory(work.root, work.rootIdentity);
    std::map<fs::path, ScanReadWitness> published;
    published.emplace(directory / manifestName, verifyManifestFile(
        directory / manifestName, installedManifest.device, installedManifest.inode, installedManifest.raw));
    verifyRetainedSegments(&published);
    published.emplace(publishedPath, verifyPublishedSegment(
        publishedPath, verifiedDev, verifiedIno, verifiedStage.bytes, verifiedStage.sha256, stop));
    work.outcome.verifiedFiles = std::move(published);
}

}

CoreResult<DomainRequest> checkpoint(DomainCoordinator &owner, muzaiten::native::AliveToken requester, fs::path directory,
    CheckpointMode mode, std::function<void(CoreResult<CheckpointOutcome>)> reply, CheckpointLimits limits,
    CheckpointProgress progress, std::optional<CheckpointDirectoryIdentity> expectedDirectory,
    std::optional<CheckpointKnown> known)
{
    const auto initialized = result([&] {
        checkLimits(limits);
        auto work = std::make_shared<Publication>();
        work->root = privateDirectory(directory);
        work->rootIdentity = directoryIdentity(work->root);
        if (expectedDirectory && work->rootIdentity != *expectedDirectory)
            fail(CoreErrorCode::UnsafePath, "The selected checkpoint directory was replaced");
        work->mode = mode;
        work->limits = limits;
        work->progress = std::move(progress);
        work->known = std::move(known);
        return work;
    });
    if (!initialized) return std::unexpected(initialized.error());
    const auto work = *initialized;
    return owner.readPair(requester,
        [work](const PairedRead &read, const auto &stop) {
            return result([&] { captureCheckpoint(*work, read, stop); });
        },
        [work, reply = std::move(reply)](CoreResult<PairedCut> cut) {
            if (!reply) return;
            if (!cut) reply(std::unexpected(std::move(cut.error())));
            else reply(std::move(work->outcome));
        },
        [work](const PairedCut &cut, const auto &stop) {
            return result([&] {
                InventoryReleaseGuard release{work->inventory};
                writeCheckpoint(*work, cut, stop);
                work->outcome.source.point = pointDigest(work->outcome.manifest);
                work->lock.reset();
            });
        }, mode == CheckpointMode::Compact ? PairReadAccounting::Timing : PairReadAccounting::WalGrowth);
}

CoreResult<DomainRequest> exportCheckpointFile(DomainCoordinator &owner, muzaiten::native::AliveToken requester, fs::path outputFile,
    std::function<void(CoreResult<CheckpointFileExportOutcome>)> reply, CheckpointLimits limits)
{
    struct Export {
        CheckpointFileExportOutcome outcome;
        std::unique_ptr<CheckpointInventory> inventory;
    };
    auto work = std::make_shared<Export>();
    const auto valid = result([&] {
        checkLimits(limits);
        if (!outputFile.is_absolute() || outputFile.filename().empty()
            || fs::canonical(outputFile.parent_path()) != outputFile.parent_path())
            fail(CoreErrorCode::UnsafePath, "The export directory must be absolute and canonical");
        struct stat occupied{};
        if (::lstat(outputFile.c_str(), &occupied) == 0)
            fail(CoreErrorCode::Storage, "The export path is already occupied");
        if (errno != ENOENT) ioFailure("Cannot inspect the export path");
        work->outcome.file = std::move(outputFile);
    });
    if (!valid) return std::unexpected(valid.error());
    return owner.readPair(requester,
        [work, limits](const PairedRead &read, const auto &stop) {
            return result([&] {
                work->outcome.manifest.capturedAtMs = now();
                CheckpointInventory::identify(read, work->outcome.manifest);
                work->inventory = std::make_unique<CheckpointInventory>(limits.scratchBytes);
                try {
                    work->inventory->capture(read, limits, work->outcome.metrics, stop);
                } catch (...) {
                    InventoryReleaseGuard release{work->inventory};
                    throw;
                }
            });
        },
        [work, reply = std::move(reply)](CoreResult<PairedCut> cut) {
            if (cut) reply(std::move(work->outcome));
            else reply(std::unexpected(std::move(cut.error())));
        },
        [work, limits](const PairedCut &cut, const auto &stop) {
            return result([&] {
                InventoryReleaseGuard release{work->inventory};
                auto &out = work->outcome;
                out.manifest.cut = cut;
                out.manifest.segments.push_back({TypeId::mint("generation").format(), {}});
                const auto settings = readerSettings(limits, stop);
                TransformContext writing(settings);
                OutputStage stage(out.file, writing);
                auto &inventory = *work->inventory;
                // Export may not translate a held occurrence into the legacy
                // fallback when its definition needs a recovery ancestor.
                if (inventory.requiresOccurrenceAncestor())
                    fail(CoreErrorCode::RecoveryRequired, "Cannot export one file losslessly. A listen needs an earlier occurrence definition");
                inventory.pruneExtensions(stop);
                inventory.validatePassages(stop);
                inventory.placeListenWitnesses(stop);
                out.manifest.segments.back().digest = inventory.writeDocument(
                    stage.output(), CheckpointInventory::Held, out.manifest, nullptr, out.metrics, stop);
                TransformContext verification(settings);
                try {
                    verifyChain({}, out.manifest, verification, &stage, nullptr, nullptr, true);
                } catch (const CandidateClosure &) {
                    fail(CoreErrorCode::RecoveryRequired, "Cannot export one file losslessly. The checkpoint needs an ancestor");
                }
                stage.publish();
                if (!syncDirectory(out.file.parent_path())) ioFailure("Cannot sync the export directory");
                out.metrics.serializedBytes = writing.report.stagedBytes;
                out.manifest.completedAtMs = now();
            });
        }, PairReadAccounting::WalGrowth);
}

CoreResult<CheckpointManifest> verifyCheckpoint(const fs::path &directory, const CheckpointLineage &lineage,
    CheckpointLimits limits)
{
    return result([&] {
        checkLimits(limits);
        const auto root = readableDirectory(namespaceFor(readableDirectory(directory), lineage));
        auto manifest = readManifest(root / manifestName, lineage);
        if (!manifest) fail(CoreErrorCode::Unopened, "There is no published checkpoint for this lineage");
        const auto settings = readerSettings(limits, {});
        TransformContext context(settings);
        manifest->localListener = verifyChain(root, *manifest, context);
        return std::move(*manifest);
    });
}

CoreResult<void> readCheckpointSelection(const std::filesystem::path &directory,
    const CheckpointManifest &manifest, RecordVisitor &visitor, CheckpointLimits limits,
    const std::function<bool()> &cancelled)
{
    return result([&] {
        checkLimits(limits);
        const DirectoryView root(directory);
        const DirectoryView source(namespaceFor(root.directory, manifest.lineage));
        const auto settings = readerSettings(limits, cancelled);
        TransformContext context(settings);
        const auto listener = verifyChain(source.directory, manifest, context, nullptr, &visitor);
        if (listener != manifest.localListener)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint listener differs from the verified selection");
        source.confirm();
        root.confirm();
        context.checkpoint();
    });
}

CoreResult<CheckpointRecoveryScan> discoverCheckpoints(const fs::path &directory,
    CheckpointLimits limits, const std::function<bool()> &cancelled, CheckpointDiscovery mode)
{
    return result([&] {
        checkLimits(limits);
        return Discovery(limits, cancelled).scan(directory, mode);
    });
}

CoreResult<CheckpointRecoveryPoint> inspectCheckpoint(const fs::path &directory,
    const CheckpointLineage &lineage, const BundleRecoveryPoint &point, CheckpointLimits limits,
    const std::function<bool()> &cancelled)
{
    return result([&] {
        checkLimits(limits);
        checkIdentity(point.generation, "generation");
        return Discovery(limits, cancelled).exact(directory, lineage, point);
    });
}

}
