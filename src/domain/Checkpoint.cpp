#include "domain/Checkpoint.h"

#include "domain/CheckpointInventory.h"
#include "musicdata/DocumentReadInternal.h"
#include "musicdata/TransformIO.h"
#include "musicdata/TypeId.h"

#include <QDateTime>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
using enum RecordKind;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr auto maxSegments = 16u;
constexpr auto manifestLimit = 32u * 1024;
constexpr auto manifestName = "current.cbor";
constexpr auto pendingBaseName = ".base";

class Descriptor {
public:
    explicit Descriptor(int descriptor) : fd(descriptor) {}
    ~Descriptor() { if (fd >= 0) ::close(fd); }
    Descriptor(const Descriptor &) = delete;
    int fd;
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

void checkIdentity(std::string_view id, std::string_view expected)
{
    const auto parsed = TypeId::parse(id);
    if (parsed.prefix != expected || parsed.format() != id)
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
    if (!syncDirectory(root)) ioFailure("Cannot sync checkpoint folder");
}

void checkPrivateFile(const fs::path &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & 077))
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment is missing or unsafe");
}

std::uint64_t now()
{
    return QDateTime::currentMSecsSinceEpoch();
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
    if (input.fd < 0) ioFailure("Cannot open checkpoint manifest");
    struct stat info{};
    if (::fstat(input.fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & 077) || info.st_size <= 0 || info.st_size > manifestLimit)
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint manifest is unsafe or oversized");
    Bytes raw(info.st_size);
    std::size_t n = 0;
    while (n != raw.size()) {
        const auto count = ::read(input.fd, raw.data() + n, raw.size() - n);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ioFailure("Cannot read checkpoint manifest");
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
    const QByteArray digest(reinterpret_cast<const char *>(point.digest.data()), point.digest.size());
    return point.generation + " (SHA-256 " + digest.toHex().toStdString() + ")";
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

    void reclaim(const std::optional<CheckpointManifest> &current) const
    {
        fs::path candidate;
        std::optional<std::string> base;
        std::vector<fs::path> owned;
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
            checkPrivateFile(file);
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
    }

private:
    fs::path directory, path;
};

void writeManifest(const fs::path &directory, const fs::path &pending, const CheckpointManifest &manifest,
    const std::function<bool()> &cancelled, const CheckpointProgress &progress)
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
    if (progress) progress(CheckpointPhase::BeforeManifest);
    cancel(cancelled);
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

class CheckChain final : public RecordVisitor {
public:
    CheckChain(const CheckpointManifest &expected, RecordVisitor *observer) : manifest(expected), capture(observer) {}

    void begin(Carrier carrier) override
    {
        if (carrier != Carrier::Mlb) fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment is not MLB");
        if (capture) capture->begin(carrier);
    }

    void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) override
    {
        const auto &point = manifest.segments.at(index);
        if (kind == Header) {
            const auto *extensions = member(body, "extensions");
            if (member(extensions, checkpointListenerMember)) {
                const auto id = textMember(*extensions, checkpointListenerMember);
                checkIdentity(id, "listener");
                if ((!localListener.empty() && localListener != id)
                    || (!manifest.localListener.empty() && manifest.localListener != id))
                    fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain has conflicting local listener identities");
                localListener = id;
            }
            if (textMember(body, "generation") != point.generation || textMember(body, "profile") != "private"
                || textMember(body, "origin") != manifest.lineage.coreOrigin)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong generation or origin");
            const auto &frontier = items(member(body, "frontier"));
            if (frontier.size() != 6 || textMember(frontier[3], "watermark") != manifest.lineage.installation
                || textMember(frontier[4], "watermark") != manifest.lineage.coreOrigin
                || textMember(frontier[5], "watermark") != manifest.lineage.historyOrigin
                || (index + 1 == manifest.segments.size()
                    && (encodeRecord(*member(body, "frontier")) != encodeRecord(checkpointFrontier(manifest))
                        || number(body, "created_at") != manifest.capturedAtMs)))
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment has the wrong source frontier");
        }
        if (capture) capture->record(carrier, kind, body, raw);
    }

    void finish(const Digest &digest) override
    {
        if (manifest.segments.at(index).digest != digest)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint segment trailer differs from its manifest");
        ++index;
        if (capture) capture->finish(digest);
    }

    std::size_t checked() const { return index; }
    const std::string &listener() const { return localListener; }

private:
    const CheckpointManifest &manifest;
    RecordVisitor *capture;
    std::size_t index = 0;
    std::string localListener;
};

std::string verifyChain(const fs::path &directory, const CheckpointManifest &manifest, TransformContext &context,
    OutputStage *staged = nullptr, RecordVisitor *capture = nullptr, const CheckpointManifest *compacting = nullptr)
{
    CheckChain verify(manifest, capture);
    TransformInput input(context);
    std::optional<CountedInput> stagedInput;
    std::istream stream(nullptr);
    const auto lastVerified = [&] {
        if (!verify.checked()) return std::string();
        return ". Last verified segment is " + pointLabel(manifest.segments[verify.checked() - 1]);
    };
    try {
        (void)readObserved(manifest.segments.size() - 1, context.options.reader, [&](std::size_t i) -> std::istream & {
            if (staged && i + 1 == manifest.segments.size()) {
                stagedInput.emplace(*staged->rewind().rdbuf(), context.report.serializedBytes,
                    context.options.limits.serializedBytes, context.options.cancelled);
                stream.rdbuf(&*stagedInput);
                stream.exceptions(std::ios::badbit);
                return stream;
            }
            const auto file = segmentPath(directory, manifest.segments[i]);
            checkPrivateFile(file);
            return input.open(file);
        }, &verify, true);
    } catch (const BundleChainError &error) {
        if (compacting && error.cause == "MLB-CLOSURE")
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot compact checkpoint losslessly (MLB-CLOSURE). Verified chain retained at "
                + pointLabel(compacting->segments.back()));
        fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain refused (" + error.cause + ")" + lastVerified());
    } catch (const Failure &failure) {
        if (failure.error.code != CoreErrorCode::RecoveryRequired) throw;
        fail(CoreErrorCode::RecoveryRequired, failure.error.detail + lastVerified());
    }
    return verify.listener();
}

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
    CheckpointLimits limits;
    CheckpointProgress progress;
    CheckpointOutcome outcome;
    std::unique_ptr<CheckpointInventory> inventory;
};

void writeCheckpoint(Publication &work, const PairedCut &cut, const std::function<bool()> &stop)
{
    auto &next = work.outcome.manifest;
    auto &metrics = work.outcome.metrics;
    const auto directory = namespaceFor(work.root, next.lineage);
    makeNamespace(work.root, directory);
    const Descriptor lock(::open((directory / ".writer").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (lock.fd < 0) ioFailure("Cannot open checkpoint writer lock");
    struct stat lockInfo{};
    if (::fstat(lock.fd, &lockInfo) != 0 || !S_ISREG(lockInfo.st_mode) || lockInfo.st_uid != geteuid()
        || (lockInfo.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Invalid checkpoint writer lock");
    if (::flock(lock.fd, LOCK_EX | LOCK_NB) != 0)
        fail(CoreErrorCode::Busy, "Another writer is publishing this checkpoint lineage");

    // A retry may encounter a verified manifest whose final sync was
    // uncertain. Establish directory durability before reusing that point.
    if (!syncDirectory(directory)) ioFailure("Cannot sync checkpoint namespace");
    auto prior = readManifest(directory / manifestName, next.lineage);
    const auto settings = readerSettings(work.limits, stop);
    auto &inventory = *work.inventory;
    const auto verifyStart = Clock::now();
    if (prior) {
        TransformContext previous(settings);
        inventory.replay([&](auto &observer) {
            prior->localListener = verifyChain(directory, *prior, previous, nullptr, &observer);
        });
        if (!prior->localListener.empty() && prior->localListener != next.localListener)
            fail(CoreErrorCode::RecoveryRequired, "The published checkpoint belongs to a different listener");
    }
    PendingPublication pending(directory);
    pending.reclaim(prior);
    const auto priorVerify = Clock::now() - verifyStart;
    const bool compact = work.mode == CheckpointMode::Compact;
    if (compact && !prior) fail(CoreErrorCode::Unopened, "There is no published checkpoint to compact");
    if (compact) {
        // Compaction preserves the published cut and takes its installation's
        // listener from the matching pair when an older root omitted it.
        next.cut = prior->cut;
        next.capturedAtMs = prior->capturedAtMs;
    } else {
        next.cut = cut;
        inventory.placeListenWitnesses(stop);
        if (prior) {
            const bool changed = advanced(cut, prior->cut);
            const bool different = inventory.compareAdvance(stop);
            if (!changed && different)
                fail(CoreErrorCode::RecoveryRequired, "Store data changed without an advancing source frontier");
            if (!changed && !prior->localListener.empty()) {
                work.outcome.manifest = *prior;
                return;
            }
            if (prior->segments.size() == maxSegments)
                fail(CoreErrorCode::ResourceRefused, "Checkpoint chain reached 16 segments. Verified chain retained at "
                    + pointLabel(prior->segments.back()) + ". Advancing requires a lossless standalone root");
            next.segments = prior->segments;
        }
    }

    next.segments.push_back({TypeId::mint("generation").format(), {}});
    auto &tip = next.segments.back();
    TransformContext stageContext(settings);
    OutputStage stage(segmentPath(pending.folder(), tip), stageContext);
    tip.digest = inventory.writeDocument(stage.output(), compact ? CheckpointInventory::Previous : CheckpointInventory::Held,
        next, next.segments.size() > 1 ? &next.segments[next.segments.size() - 2] : nullptr, metrics, stop);
    const auto candidateVerify = Clock::now();
    TransformContext verification(settings);
    verifyChain(directory, next, verification, &stage, nullptr, compact ? &*prior : nullptr);
    metrics.verify = std::chrono::duration_cast<std::chrono::milliseconds>(priorVerify + (Clock::now() - candidateVerify));
    metrics.serializedBytes = stageContext.report.stagedBytes;
    metrics.scratchBytes = std::max(metrics.scratchBytes, inventory.bytes());
    if (prior) retainManifest(directory, pending.folder(), *prior, stop);
    if (work.progress) work.progress(CheckpointPhase::BeforeSegment);
    cancel(stop);
    stage.publish();
    if (work.progress) work.progress(CheckpointPhase::SegmentStaged);
    pending.linkSegment(tip, prior);
    if (work.progress) work.progress(CheckpointPhase::SegmentDurable);
    next.completedAtMs = now();
    writeManifest(directory, pending.folder(), next, stop, work.progress);
    work.outcome.published = true;
    pending.reclaim(next);
}

}

CoreResult<DomainRequest> checkpoint(DomainCoordinator &owner, QObject *requester, fs::path directory,
    CheckpointMode mode, std::function<void(CoreResult<CheckpointOutcome>)> reply, CheckpointLimits limits,
    CheckpointProgress progress)
{
    const auto initialized = result([&] {
        checkLimits(limits);
        auto work = std::make_shared<Publication>();
        work->root = privateDirectory(directory);
        work->mode = mode;
        work->limits = limits;
        work->progress = std::move(progress);
        return work;
    });
    if (!initialized) return std::unexpected(initialized.error());
    const auto work = *initialized;
    return owner.readPair(requester,
        [work](const PairedRead &read, const auto &stop) {
            return result([&] {
                work->outcome.manifest.capturedAtMs = now();
                if (work->mode == CheckpointMode::Advance && work->progress)
                    work->progress(CheckpointPhase::Pinned);
                work->inventory = std::make_unique<CheckpointInventory>(work->limits.scratchBytes);
                work->inventory->capture(read, work->outcome.manifest, work->mode, work->limits, work->outcome.metrics, stop);
            });
        },
        [work, reply = std::move(reply)](CoreResult<PairedCut> cut) {
            if (!reply) return;
            if (!cut) reply(std::unexpected(std::move(cut.error())));
            else reply(std::move(work->outcome));
        },
        [work](const PairedCut &cut, const auto &stop) {
            return result([&] {
                writeCheckpoint(*work, cut, stop);
                work->inventory.reset();
            });
        }, mode == CheckpointMode::Advance ? PairReadAccounting::WalGrowth : PairReadAccounting::Timing);
}

CoreResult<CheckpointManifest> verifyCheckpoint(const fs::path &directory, const CheckpointLineage &lineage,
    CheckpointLimits limits)
{
    return result([&] {
        checkLimits(limits);
        const auto root = privateDirectory(namespaceFor(privateDirectory(directory), lineage));
        auto manifest = readManifest(root / manifestName, lineage);
        if (!manifest) fail(CoreErrorCode::Unopened, "There is no published checkpoint for this lineage");
        const auto settings = readerSettings(limits, {});
        TransformContext context(settings);
        manifest->localListener = verifyChain(root, *manifest, context);
        return std::move(*manifest);
    });
}

}
