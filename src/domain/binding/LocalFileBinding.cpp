#include "domain/binding/LocalFileBinding.h"

#include "domain/CoreSql.h"
#include "core/ScanReadWitness.h"
#include "core/StereoWave.h"
#include "musicdata/Cbor.h"
#include "scanner/TagReader.h"

#include <QCryptographicHash>
#include <QFile>
#include <QUrl>
#include <QScopeGuard>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <ranges>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::domain::binding {
namespace {

using Status = LocalBindingStatus;
using detail::fail;
using detail::storeResult;

using detail::checkedResult;

class Fd {
public:
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(Fd &&other) noexcept : value(std::exchange(other.value, -1)) {}
    Fd &operator=(Fd &&other) noexcept
    {
        std::swap(value, other.value);
        return *this;
    }
    int get() const { return value; }
    explicit operator bool() const { return value >= 0; }

private:
    int value;
};

constexpr int rootFlags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

Fd openWithin(Fd parent, std::string_view path, int leafFlags, int *error = nullptr)
{
    for (;;) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..") {
            if (error) *error = EINVAL;
            return Fd();
        }
        const auto name = std::string(part);
        const auto flags = slash == path.npos ? leafFlags : rootFlags;
        Fd child(openat(parent.get(), name.c_str(), flags));
        if (!child && error) *error = errno;
        if (!child || slash == path.npos) return child;
        parent = std::move(child);
        path.remove_prefix(slash + 1);
    }
}

Fd openRoot(std::string_view path)
{
    Fd root(open("/", rootFlags));
    if (root && path != "/") root = openWithin(std::move(root), path.substr(1), rootFlags);
    return root;
}

Fd openRoot(const PlacementWalk &walk)
{
    auto root = openRoot(walk.root());
    struct stat observed {};
    if (!root || fstat(root.get(), &observed) != 0
        || walk.identity() != RootIdentity{observed.st_dev, observed.st_ino}) return Fd();
    return root;
}

bool precise(const ScanFileSignature &expected, const struct stat &observed)
{
    return S_ISREG(observed.st_mode) && expected.mtimeNanoseconds
        && expected.size == observed.st_size && expected.mtimeSeconds == observed.st_mtim.tv_sec
        && *expected.mtimeNanoseconds == observed.st_mtim.tv_nsec;
}

bool sameVersion(const struct stat &before, const struct stat &after)
{
    return before.st_dev == after.st_dev && before.st_ino == after.st_ino
        && before.st_ctim.tv_sec == after.st_ctim.tv_sec && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
}

class ReadBudget {
public:
    ReadBudget(std::uint64_t &readBytes, const std::function<bool()> &cancelled,
        std::uint64_t limit = maxLocalBindingBytes)
        : count(readBytes), maxBytes(limit), stopped(cancelled) {}
    ReadBudget(std::uint64_t &, const std::function<bool()> &&, std::uint64_t = maxLocalBindingBytes) = delete;

    void checkpoint() const
    {
        if (stopped && stopped()) fail(CoreErrorCode::Cancelled, "Local binding read cancelled");
    }

    void require(std::uint64_t bytes) const
    {
        checkpoint();
        if (bytes > maxBytes - count)
            fail(CoreErrorCode::ResourceRefused, "Local binding byte budget exceeded");
    }

    bool read(int fd, std::uint64_t offset, std::span<char> bytes)
    {
        while (!bytes.empty()) {
            require(bytes.size());
            const auto size = pread(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
            if (size < 0 && errno == EINTR) continue;
            if (size <= 0) return false;
            const auto consumed = static_cast<std::size_t>(size);
            offset += consumed;
            count += consumed;
            bytes = bytes.subspan(consumed);
        }
        return true;
    }

private:
    std::uint64_t &count;
    std::uint64_t maxBytes;
    const std::function<bool()> &stopped;
};

std::optional<std::uint64_t> flacHeaderOffset(std::span<const char, 10> prefix, std::uint64_t size)
{
    if (size < 42) return {};
    if (prefix[0] == 'I' && prefix[1] == 'D' && prefix[2] == '3') {
        const auto *u = reinterpret_cast<const std::uint8_t *>(prefix.data());
        if ((u[6] & 0x80u) || (u[7] & 0x80u) || (u[8] & 0x80u) || (u[9] & 0x80u)) return {};
        const std::uint64_t tagSize = (std::uint64_t(u[6]) << 21) | (std::uint64_t(u[7]) << 14)
            | (std::uint64_t(u[8]) << 7) | std::uint64_t(u[9]);
        const std::uint64_t offset = 10 + tagSize + ((u[5] & 0x10u) ? 10u : 0u);
        if (offset > size || size - offset < 42) return {};
        return offset;
    }
    if (prefix[0] == 'f' && prefix[1] == 'L' && prefix[2] == 'a' && prefix[3] == 'C') return std::uint64_t{0};
    return {};
}

class FlacHeaderCapture {
public:
    explicit FlacHeaderCapture(std::uint64_t totalSize) : size(totalSize) {}

    void observe(std::uint64_t chunkOffset, std::span<const char> chunk)
    {
        if (chunkOffset == 0 && !decided) {
            decided = true;
            if (chunk.size() >= 10) target = flacHeaderOffset(chunk.first<10>(), size);
        }
        if (!target) return;
        const std::uint64_t start = *target;
        const std::uint64_t end = start + headerBytes.size();
        const std::uint64_t chunkEnd = chunkOffset + chunk.size();
        if (chunkEnd <= start || chunkOffset >= end) return;
        const std::uint64_t overlapStart = std::max(chunkOffset, start);
        const std::uint64_t overlapEnd = std::min(chunkEnd, end);
        const auto count = static_cast<std::size_t>(overlapEnd - overlapStart);
        std::copy_n(chunk.data() + static_cast<std::size_t>(overlapStart - chunkOffset),
            count, headerBytes.data() + static_cast<std::size_t>(overlapStart - start));
        captured += count;
    }

    std::optional<std::span<const char, 42>> header() const
    {
        if (!target || captured != headerBytes.size()) return {};
        return std::span<const char, 42>(headerBytes);
    }

private:
    std::uint64_t size = 0;
    bool decided = false;
    std::optional<std::uint64_t> target;
    std::array<char, 42> headerBytes{};
    std::size_t captured = 0;
};

std::optional<std::string> sha256(int fd, std::uint64_t offset, std::uint64_t size, ReadBudget &budget,
    FlacHeaderCapture *flacCapture = nullptr)
{
    budget.require(size);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::array<char, 64 * 1024> buffer;
    while (size > 0) {
        const auto length = std::min<std::uint64_t>(buffer.size(), size);
        const auto chunk = std::span(buffer).first(static_cast<std::size_t>(length));
        if (!budget.read(fd, offset, chunk)) return {};
        if (flacCapture) flacCapture->observe(offset, chunk);
        hash.addData(QByteArrayView(chunk.data(), static_cast<qsizetype>(chunk.size())));
        offset += length;
        size -= length;
    }
    return hash.result().toHex().toStdString();
}

std::optional<ContentMatch> wavePcm(int fd, std::uint64_t size, ReadBudget &budget)
{
    const auto payload = StereoWave::payload(size, [&](std::uint64_t offset, std::span<char> bytes) {
        return budget.read(fd, offset, bytes);
    });
    if (!payload) return {};
    auto hash = sha256(fd, payload->offset, payload->bytes, budget);
    if (!hash) return {};
    return ContentMatch{ContentBasis::WaveStereoPcm16Sha256, std::move(*hash), payload->rate, payload->bytes / 4, 2, 16};
}

std::optional<ContentMatch> parseFlacStreamInfoHeader(std::span<const char, 42> header)
{
    if (header[0] != 'f' || header[1] != 'L' || header[2] != 'a' || header[3] != 'C') return {};
    const auto *u = reinterpret_cast<const std::uint8_t *>(header.data());
    if ((u[4] & 0x7fu) != 0) return {};
    const std::uint32_t blockLength = (std::uint32_t(u[5]) << 16) | (std::uint32_t(u[6]) << 8) | std::uint32_t(u[7]);
    if (blockLength != 34) return {};
    const std::uint8_t *p = u + 8;
    const std::uint32_t sampleRate = (std::uint32_t(p[10]) << 12) | (std::uint32_t(p[11]) << 4)
        | (std::uint32_t(p[12]) >> 4);
    const std::uint16_t channels = static_cast<std::uint16_t>(((p[12] >> 1) & 0x07u) + 1u);
    const std::uint16_t bitDepth = static_cast<std::uint16_t>((((p[12] & 0x01u) << 4) | (p[13] >> 4)) + 1u);
    const std::uint64_t totalSamples = (std::uint64_t(p[13] & 0x0fu) << 32)
        | (std::uint64_t(p[14]) << 24) | (std::uint64_t(p[15]) << 16)
        | (std::uint64_t(p[16]) << 8) | std::uint64_t(p[17]);
    if (sampleRate == 0 || totalSamples == 0) return {};
    bool nonZero = false;
    for (std::size_t i = 18; i < 34; ++i) nonZero |= p[i] != 0;
    if (!nonZero) return {};
    static constexpr char hexDigits[] = "0123456789abcdef";
    std::string digest;
    digest.reserve(32);
    for (std::size_t i = 18; i < 34; ++i) {
        digest.push_back(hexDigits[p[i] >> 4]);
        digest.push_back(hexDigits[p[i] & 0x0fu]);
    }
    return ContentMatch{ContentBasis::FlacStreamInfoMd5, std::move(digest), sampleRate, totalSamples, channels, bitDepth};
}

std::optional<ContentMatch> flacStreamInfoMd5(int fd, std::uint64_t size, ReadBudget &budget)
{
    if (size < 42) return {};
    std::array<char, 10> prefix{};
    if (!budget.read(fd, 0, prefix)) return {};
    const auto offset = flacHeaderOffset(prefix, size);
    if (!offset) return {};
    std::array<char, 42> header{};
    if (*offset == 0) {
        std::copy_n(prefix.data(), prefix.size(), header.data());
        if (!budget.read(fd, prefix.size(), std::span(header).subspan(prefix.size()))) return {};
    } else {
        if (!budget.read(fd, *offset, header)) return {};
    }
    return parseFlacStreamInfoHeader(header);
}

constexpr std::array<std::string_view, 9> descriptorNames{
    "title", "performer", "album", "date", "track", "disc", "recording-mbid", "release-mbid", "track-mbid"
};

struct ReadMedia {
    std::optional<ContentMatch> whole;
    std::optional<ContentMatch> pcm;
    std::optional<ContentMatch> audio;
    std::array<std::string, descriptorNames.size()> fields;
    std::int64_t duration;
};

std::array<std::string, descriptorNames.size()> describe(const Track &track)
{
    return {track.title.toStdString(), track.artistName.toStdString(), track.albumTitle.toStdString(),
        track.date.toStdString(), track.trackNumber > 0 ? std::to_string(track.trackNumber) : "",
        track.discNumber > 0 ? std::to_string(track.discNumber) : "",
        track.musicBrainz.recordingId.toStdString(), track.musicBrainz.releaseId.toStdString(),
        track.musicBrainz.trackId.toStdString()};
}

std::optional<ReadMedia> readMedia(const PlacementWalk &walk, const FilePlacement &file, ReadBudget &budget,
    bool needPcm = true, std::string_view knownWhole = {})
{
    auto root = openRoot(walk);
    if (!root) return {};
    auto media = openWithin(std::move(root), file.relativePath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat before {}, after {}, located {};
    if (!media || fstat(media.get(), &before) != 0 || !precise(file.signature, before) || before.st_size == 0)
        return {};
    const auto size = static_cast<std::uint64_t>(before.st_size);
    auto flac = std::optional<ContentMatch>{};
    std::optional<ContentMatch> whole;
    std::optional<ContentMatch> pcm;
    if (size <= maxLocalBindingBytes) {
        FlacHeaderCapture flacCapture(size);
        auto digest = sha256(media.get(), 0, size, budget, &flacCapture);
        if (!digest) return {};
        if (const auto header = flacCapture.header()) flac = parseFlacStreamInfoHeader(*header);
        const bool sameKnown = !knownWhole.empty() && *digest == knownWhole;
        if (needPcm && !sameKnown && !flac) pcm = wavePcm(media.get(), size, budget);
        whole = ContentMatch{ContentBasis::WholeFileSha256, std::move(*digest)};
    } else {
        flac = flacStreamInfoMd5(media.get(), size, budget);
        if (!flac) {
            auto digest = sha256(media.get(), 0, size, budget);
            if (!digest) return {};
            const bool sameKnown = !knownWhole.empty() && *digest == knownWhole;
            if (needPcm && !sameKnown) pcm = wavePcm(media.get(), size, budget);
            whole = ContentMatch{ContentBasis::WholeFileSha256, std::move(*digest)};
        }
    }
    auto audio = flac ? flac : pcm;
    budget.checkpoint();
    const auto track = TagReader().read(QStringLiteral("/proc/self/fd/%1").arg(media.get()));
    budget.checkpoint();
    auto verifyRoot = openRoot(walk);
    if (!verifyRoot) return {};
    // Reopen the locator with O_PATH so checking it cannot open another stream.
    auto locator = openWithin(std::move(verifyRoot), file.relativePath, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fstat(media.get(), &after) != 0 || !precise(file.signature, after) || !sameVersion(before, after)
        || !locator || fstat(locator.get(), &located) != 0 || !precise(file.signature, located)
        || !sameVersion(after, located)) return {};
    return ReadMedia{std::move(whole), std::move(pcm), std::move(audio),
        describe(track),
        track.scanError.isEmpty() ? track.durationMs : 0};
}

bool absent(const PlacementWalk &walk, const std::string &path)
{
    auto root = openRoot(walk);
    if (!root) return false;
    int error = 0;
    return !openWithin(std::move(root), path, O_PATH | O_NOFOLLOW | O_CLOEXEC, &error) && error == ENOENT;
}

bool different(std::int64_t a, std::int64_t b)
{
    return a > 0 && b > 0 && std::max(a, b) - std::min(a, b) > std::max(std::int64_t(3000), std::min(a, b) / 50);
}

bool targetsSubject(const LinkKey &key, const std::string &subject)
{
    const auto *target = std::get_if<EntityTarget>(&key.to);
    return target && target->id == subject;
}

std::vector<std::string> sourceHeads(const CoreStore &core, const std::string &file,
    const LocalBindingTarget &target)
{
    auto held = checkedResult(core.find(file));
    auto recording = checkedResult(core.find(target.recording));
    if (!held || held->kind != "file" || !recording || recording->kind != "recording") return {};
    if (target.subject != target.recording) {
        auto track = checkedResult(core.find(target.subject));
        if (!track || track->kind != "track" || !target.edition || track->release != target.edition) return {};
        const auto plays = checkedResult(core.linkHeads({target.subject, "plays-recording", EntityTarget{target.recording}}));
        if (plays.state != LinkState::Accepted || plays.negative) return {};
    } else if (target.edition) {
        return {};
    }

    std::vector<std::string> found;
    for (auto &[key, heads] : checkedResult(core.fileBindingHeads(file))) {
        if (heads.state == LinkState::Conflicted || heads.negative) return {};
        if (heads.state != LinkState::Accepted) continue;
        if (!targetsSubject(key, target.subject)) return {};
        for (auto &id : heads.heads.ids) {
            const auto revision = checkedResult(core.find(id));
            if (!revision) continue;
            const auto body = musicdata::decodeRecord(revision->body);
            const auto rule = musicdata::textMember(body, "rule");
            if (musicdata::textMember(body, "state") == "accepted"
                && rule != localMoveRule && rule != restoredBindingRule) found.push_back(std::move(id));
        }
    }
    return found;
}

void propose(const CoreStore &core, LocalBindingPreview &result, const LocalBindingCoordinate &candidate)
{
    const auto &target = result.target->subject;
    bool supported = false;
    for (const auto &[key, heads] : checkedResult(core.fileBindingHeads(candidate.placement.handle.file))) {
        if (heads.state == LinkState::Conflicted || heads.negative
            || (heads.state == LinkState::Accepted && !targetsSubject(key, target))) {
            result.status = Status::ConflictingEvidence;
            return;
        }
        supported |= heads.state == LinkState::Accepted;
    }
    if (supported) {
        result.status = Status::AlreadyBound;
        return;
    }
    result.status = Status::Qualified;
    result.addition = LinkKey{candidate.placement.handle.file, "file-of", EntityTarget{target}};
}

const PlacementWalk *rootIn(std::span<const PlacementWalk> walks, std::string_view root)
{
    const auto item = std::ranges::find(walks, root, &PlacementWalk::root);
    return item == walks.end() ? nullptr : &*item;
}

std::optional<Status> unusable(const CoreStore &core, const CoreInstallation &current,
    std::string_view generation, std::uint64_t frontier, std::string_view stamp,
    std::span<const PlacementWalk> walks, LocalBindingPolicy policy,
    const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) return Status::Cancelled;
    if (!policy.enabled) return Status::Disabled;
    if (!policy.changeLimit) return Status::ChangeLimit;
    if (current.localGeneration != generation || current.frontier != frontier
        || checkedResult(core.committedWriteStamp()) != stamp) return Status::Stale;
    if (walks.empty()) return Status::Incomplete;
    if (std::ranges::any_of(walks, &PlacementWalk::overLimit)) return Status::ReadLimit;
    if (std::ranges::any_of(walks, [](const auto &walk) { return !openRoot(walk); })) return Status::Incomplete;
    return {};
}

}

std::shared_ptr<const FileContentProof> FileContentProof::read(const PendingFileRead &file,
    const ScanReadWitness &witness, const Track &track, std::atomic_uint64_t &bytesRead,
    const std::function<bool()> &cancelled)
{
    const auto &path = file.absolutePath;
    const auto &relative = file.target.relativePath;
    if (!path.ends_with(relative) || path.size() <= relative.size() || track.durationMs <= 0
        || witness.signature.size <= 0) return {};
    const auto prefix = std::string_view(path).substr(0, path.size() - relative.size());
    if (!prefix.ends_with('/')) return {};
    const auto rootPath = prefix.size() == 1 ? prefix : prefix.substr(0, prefix.size() - 1);
    const auto size = static_cast<std::uint64_t>(witness.signature.size);
    auto charged = bytesRead.load();
    std::uint64_t reserved = 0;
    bool readWhole = false;
    bool needPcm = false;
    do {
        if (size + 64 <= maxLocalBindingBytes - charged) {
            readWhole = true;
            needPcm = size * 2 + 1024 <= maxLocalBindingBytes - charged;
            reserved = needPcm ? size * 2 + 1024 : size + 64;
        } else {
            readWhole = false;
            needPcm = false;
            reserved = 0;
            break;
        }
    } while (!bytesRead.compare_exchange_weak(charged, charged + reserved));
    std::uint64_t consumed = 0;
    const auto release = qScopeGuard([&] {
        if (reserved > 0) bytesRead.fetch_sub(reserved > consumed ? reserved - consumed : 0);
    });

    auto root = openRoot(rootPath);
    struct stat rootStat {}, beforeRoot {}, info {};
    if (!root || fstat(root.get(), &rootStat) != 0) return {};
    auto fd = openWithin(std::move(root), relative, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (!fd || fstat(fd.get(), &info) != 0 || scanReadWitness(info) != witness) return {};
    auto confirmRoot = openRoot(rootPath);
    if (!confirmRoot || fstat(confirmRoot.get(), &beforeRoot) != 0
        || beforeRoot.st_dev != rootStat.st_dev || beforeRoot.st_ino != rootStat.st_ino)
        return {};
    std::uint64_t headerConsumed = 0;
    ReadBudget headerBudget(headerConsumed, cancelled, 4096);
    ReadBudget budget(consumed, cancelled, readWhole ? reserved : 4096);
    try {
        auto flac = flacStreamInfoMd5(fd.get(), size, headerBudget);
        std::optional<ContentMatch> whole;
        std::optional<ContentMatch> pcm;
        if (readWhole) {
            auto digest = sha256(fd.get(), 0, size, budget);
            if (!digest) return {};
            whole = ContentMatch{ContentBasis::WholeFileSha256, std::move(*digest)};
            if (needPcm && !flac) pcm = wavePcm(fd.get(), size, budget);
        }
        auto audio = flac ? flac : pcm;
        if (!whole && !audio) return {};
        budget.checkpoint();
        if (fstat(fd.get(), &info) != 0 || scanReadWitness(info) != witness) return {};
        auto result = std::shared_ptr<const FileContentProof>(new FileContentProof(
            std::move(whole), std::move(pcm), std::move(audio), describe(track),
            track.durationMs, witness, {rootStat.st_dev, rootStat.st_ino}));
        if (!result->verifyLocation(rootPath, relative)) return {};
        return result;
    } catch (const detail::Failure &error) {
        if (error.error.code == CoreErrorCode::ResourceRefused || error.error.code == CoreErrorCode::Cancelled) return {};
        throw;
    }
}

std::shared_ptr<const FileContentProof> FileContentProof::readVerified(std::string_view rootPath,
    std::string_view relativePath, const ScanReadWitness &witness, const Track &track,
    std::string_view expectedWhole)
{
    if (rootPath.empty() || rootPath.front() != '/' || relativePath.empty() || relativePath.front() == '/'
        || track.durationMs <= 0 || witness.signature.size <= 0 || expectedWhole.size() != 64)
        return {};
    auto root = openRoot(rootPath);
    struct stat rootStat {}, beforeRoot {}, info {};
    if (!root || fstat(root.get(), &rootStat) != 0) return {};
    auto fd = openWithin(std::move(root), relativePath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (!fd || fstat(fd.get(), &info) != 0 || scanReadWitness(info) != witness) return {};
    auto confirmRoot = openRoot(rootPath);
    if (!confirmRoot || fstat(confirmRoot.get(), &beforeRoot) != 0
        || beforeRoot.st_dev != rootStat.st_dev || beforeRoot.st_ino != rootStat.st_ino)
        return {};
    const auto size = static_cast<std::uint64_t>(witness.signature.size);
    std::uint64_t consumed = 0;
    const auto limit = size <= std::numeric_limits<std::uint64_t>::max() - maxLocalBindingBytes
        ? size + maxLocalBindingBytes : std::numeric_limits<std::uint64_t>::max();
    const std::function<bool()> noCancel;
    ReadBudget budget(consumed, noCancel, limit);
    try {
        auto whole = sha256(fd.get(), 0, size, budget);
        if (!whole || *whole != expectedWhole) return {};
        auto flac = flacStreamInfoMd5(fd.get(), size, budget);
        std::optional<ContentMatch> pcm;
        if (!flac && size <= maxLocalBindingBytes / 2) pcm = wavePcm(fd.get(), size, budget);
        auto audio = flac ? flac : pcm;
        if (fstat(fd.get(), &info) != 0 || scanReadWitness(info) != witness) return {};
        auto result = std::shared_ptr<const FileContentProof>(new FileContentProof(
            ContentMatch{ContentBasis::WholeFileSha256, std::move(*whole)}, std::move(pcm), std::move(audio),
            describe(track), track.durationMs, witness, {rootStat.st_dev, rootStat.st_ino}));
        if (!result->verifyLocation(rootPath, relativePath)) return {};
        return result;
    } catch (const detail::Failure &error) {
        if (error.error.code == CoreErrorCode::ResourceRefused || error.error.code == CoreErrorCode::Cancelled) return {};
        throw;
    }
}

struct HeldLocalSource::RootDirectory {
    explicit RootDirectory(Fd fd) : descriptor(std::move(fd)) {}
    Fd descriptor;
};

CoreResult<LocalBindingCut> LocalBindingCut::seal(const CoreStore &core, std::uint64_t acceptedFrontier,
    std::vector<PlacementWalk> walks)
{
    return storeResult([&] {
        LocalBindingCut result;
        const auto installation = checkedResult(core.installation());
        if (installation.frontier != acceptedFrontier)
            fail(CoreErrorCode::StaleRevision, "Local binding cut does not match the last placement acknowledgement");
        result.cut = installation.frontier;
        result.generation = installation.localGeneration;
        result.stamp = checkedResult(core.committedWriteStamp());
        if (walks.size() > maxLocalBindingChanges)
            fail(CoreErrorCode::ResourceRefused, "Too many local binding roots");
        std::ranges::sort(walks, {}, &PlacementWalk::root);
        std::size_t total = 0;
        for (const auto &walk : walks) {
            if (!result.walks.empty() && result.walks.back().root() == walk.root())
                fail(CoreErrorCode::Rejected, "Duplicate local binding root");
            if (checkedResult(core.fileRoot(walk.root())) != walk.scan())
                fail(CoreErrorCode::StaleRevision, "Local binding root scan is obsolete");
            total += walk.changes().size();
            if (total > maxLocalBindingChanges)
                fail(CoreErrorCode::ResourceRefused, "Too many local binding changes");
            for (const auto &change : walk.changes()) {
                const auto row = checkedResult(core.filePlacement(walk.scan().root, change.relativePath));
                const auto prior = change.expectedVersion.value_or(0);
                if (!row || prior == std::numeric_limits<std::int64_t>::max()
                    || row->handle.version != prior + 1 || row->present != change.signature.has_value()
                    || (change.signature && row->signature != *change.signature))
                    fail(CoreErrorCode::StaleRevision, "Local binding walk does not match committed placements");
            }
            result.walks.push_back(walk);
        }
        return result;
    });
}

CoreResult<HeldLocalSource> LocalBindingReader::hold(const CoreStore &core, const LocalBindingCut &cut,
    std::string_view root, std::string_view path, const LocalBindingTarget &target,
    const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        const auto *walk = rootIn(cut.walks, root);
        if (!walk || checkedResult(core.committedWriteStamp()) != cut.stamp)
            fail(CoreErrorCode::StaleRevision, "No current completed walk contains the source root");
        auto directory = openRoot(*walk);
        if (!directory) fail(CoreErrorCode::Unheld, "The placed source root is unavailable");
        const auto file = checkedResult(core.filePlacement(walk->scan().root, path));
        if (!file || !file->present) fail(CoreErrorCode::Unheld, "No placed local source");
        auto heads = sourceHeads(core, file->handle.file, target);
        if (heads.empty()) fail(CoreErrorCode::Unheld, "No independent accepted source binding");
        std::uint64_t bytes = 0;
        ReadBudget budget(bytes, cancelled);
        auto observed = readMedia(*walk, *file, budget);
        const auto recording = checkedResult(core.find(target.recording));
        const auto body = musicdata::decodeRecord(recording->body);
        const auto title = musicdata::textMember(body, "title");
        const auto *duration = musicdata::member(body, "duration_ms");
        const auto *milliseconds = duration ? std::get_if<std::uint64_t>(&duration->data) : nullptr;
        if (!observed || observed->duration <= 0 || !milliseconds || !*milliseconds
            || *milliseconds > std::uint64_t(std::numeric_limits<std::int64_t>::max())
            || different(observed->duration, static_cast<std::int64_t>(*milliseconds))
            || (!title.empty() && !observed->fields[0].empty() && title != observed->fields[0]))
            fail(CoreErrorCode::Unheld, "Cannot read the placed source version");
        HeldLocalSource source({walk->scan(), walk->root(), *file}, walk->identity(), target);
        // Keep the observed inode allocated for this in-process source proof.
        source.rootDirectory = std::make_shared<HeldLocalSource::RootDirectory>(std::move(directory));
        source.sourceHeads = std::move(heads);
        source.wholeFile = std::move(observed->whole);
        source.pcm = std::move(observed->pcm);
        source.audio = std::move(observed->audio);
        source.fields = std::move(observed->fields);
        source.duration = observed->duration;
        return source;
    });
}

CoreResult<LocalBindingPreview> LocalBindingReader::move(const CorePath &path, const LocalBindingCut &cut,
    const HeldLocalSource &source, LocalBindingPolicy policy, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        auto core = checkedResult(CoreStore::open(path));
        const auto current = checkedResult(core.installation());
        LocalBindingPreview result;
        result.frontier = current.frontier;
        result.rule = localMoveRule;
        result.formerFile = source.former.placement.handle.file;
        result.former = source.former;
        result.target = source.target;

        if (const auto error = unusable(core, current, cut.generation, cut.cut, cut.stamp, cut.walks, policy, cancelled)) {
            result.status = *error;
            return result;
        }
        const auto &old = source.former;
        const auto *walk = rootIn(cut.walks, old.root);
        if (!walk || walk->identity() != source.originalRoot || walk->scan().generation != old.scan.generation
            || walk->scan().root != old.scan.root || walk->scan().epoch <= old.scan.epoch) return result;
        const auto held = checkedResult(core.filePlacement(old.scan.root, old.placement.relativePath));
        if (!held || held->handle.file != old.placement.handle.file
            || held->signature != old.placement.signature) {
            result.status = Status::Stale;
            return result;
        }
        if (held->present || !absent(*walk, old.placement.relativePath)) {
            result.status = Status::SourceStillPresent;
            return result;
        }
        const auto gone = std::ranges::find(walk->changes(), old.placement.relativePath, &ScanFileChange::relativePath);
        if (gone == walk->changes().end() || gone->signature || gone->expectedVersion != old.placement.handle.version)
            return result;
        result.sourceHeads = sourceHeads(core, old.placement.handle.file, source.target);
        if (result.sourceHeads.empty() || result.sourceHeads != source.sourceHeads) {
            result.status = Status::SourceUnverified;
            return result;
        }

        ReadBudget budget(result.bytesRead, cancelled);
        std::optional<std::size_t> winner;
        bool disagree = false;
        try {
            for (const auto &candidateRoot : cut.walks) {
                auto changes = candidateRoot.changes() | std::views::filter([](const auto &change) {
                    return change.signature.has_value();
                });
                for (const auto &change : changes) {
                    budget.checkpoint();
                    auto file = checkedResult(core.filePlacement(candidateRoot.scan().root, change.relativePath));
                    if (!file) fail(CoreErrorCode::StaleRevision, "Local binding candidate changed");
                    const auto media = readMedia(candidateRoot, *file, budget,
                        source.pcm.has_value(), source.wholeFile ? std::string_view(source.wholeFile->sha256) : std::string_view{});
                    if (!media) {
                        result.witness.reset();
                        result.corroboratedFields.clear();
                        result.status = Status::Incomplete;
                        return result;
                    }
                    std::optional<ContentMatch> witness;
                    if (source.wholeFile && media->whole && *source.wholeFile == *media->whole) witness = media->whole;
                    else if (source.pcm && media->pcm && *source.pcm == *media->pcm) witness = media->pcm;
                    else if (source.audio && media->audio && *source.audio == *media->audio) witness = media->audio;

                    const bool sameDescription = std::ranges::all_of(std::views::iota(0u, 5u), [&](auto i) {
                        return !source.fields[i].empty() && source.fields[i] == media->fields[i];
                    });
                    const bool conflict = different(source.duration, media->duration)
                        || std::ranges::any_of(std::views::iota(std::size_t(0), source.fields.size()), [&](auto i) {
                            return !source.fields[i].empty() && !media->fields[i].empty() && source.fields[i] != media->fields[i];
                        });
                    const bool comparable = (source.pcm && media->pcm) || (source.audio && media->audio);
                    const bool possible = witness || (!comparable
                        && (file->signature == old.placement.signature || (sameDescription && !conflict)));
                    if (!possible) {
                        disagree |= comparable && (file->signature == old.placement.signature || sameDescription);
                        continue;
                    }
                    result.candidates.push_back({candidateRoot.scan(), candidateRoot.root(), std::move(*file)});
                    if (witness && !conflict && media->duration > 0 && !change.expectedVersion) {
                        winner = result.candidates.size() - 1;
                        result.witness = std::move(witness);
                        result.corroboratedFields.clear();
                        for (std::size_t i = 0; i < descriptorNames.size(); ++i) {
                            if (!source.fields[i].empty() && source.fields[i] == media->fields[i])
                                result.corroboratedFields.push_back(descriptorNames[i]);
                        }
                    } else {
                        disagree |= conflict;
                    }
                }
            }
            budget.checkpoint();
        } catch (const detail::Failure &error) {
            if (error.error.code == CoreErrorCode::ResourceRefused) result.status = Status::ReadLimit;
            else if (error.error.code == CoreErrorCode::Cancelled) result.status = Status::Cancelled;
            else throw;
            result.witness.reset();
            result.corroboratedFields.clear();
            return result;
        }

        if (result.candidates.size() > 1) result.status = Status::Ambiguous;
        else if (disagree) result.status = Status::ConflictingEvidence;
        else if (winner && absent(*walk, old.placement.relativePath))
            propose(core, result, result.candidates[*winner]);
        else if (winner) result.status = Status::SourceStillPresent;
        else result.status = result.candidates.empty() ? Status::NoCandidate : Status::InsufficientContent;
        if (!result.addition && result.status != Status::AlreadyBound) {
            result.witness.reset();
            result.corroboratedFields.clear();
        }
        return result;
    });
}

CoreResult<LocalBindingPreview> LocalBindingReader::restore(const CorePath &path, const LocalBindingCut &cut,
    const LinkKey &former, const LocalBindingTarget &target, const HeldLocalSource *local,
    LocalBindingPolicy policy, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        auto core = checkedResult(CoreStore::open(path));
        const auto current = checkedResult(core.installation());
        LocalBindingPreview result;
        result.frontier = current.frontier;
        result.rule = restoredBindingRule;
        result.formerFile = former.from;
        result.target = target;
        if (const auto error = unusable(core, current, cut.generation, cut.cut, cut.stamp, cut.walks, policy, cancelled)) {
            result.status = *error;
            return result;
        }
        const auto record = checkedResult(core.find(former.from));
        if (!record || record->kind != "file" || former.relation != "file-of"
            || !targetsSubject(former, target.subject)) {
            result.status = Status::SourceUnverified;
            return result;
        }
        const auto body = musicdata::decodeRecord(record->body);
        const auto locator = musicdata::textMember(body, "locator");
        const auto url = QUrl::fromEncoded(QByteArrayView(locator.data(), static_cast<qsizetype>(locator.size())).toByteArray(), QUrl::StrictMode);
        if (!url.isLocalFile() || !url.host().isEmpty() || url.hasQuery() || url.hasFragment()) {
            result.status = Status::SourceUnverified;
            return result;
        }
        const auto carried = checkedResult(core.linkHeads(former, {AssertionTrust::Scope::All, {}}));
        if (carried.state != LinkState::Accepted || carried.negative) {
            result.status = Status::SourceUnverified;
            return result;
        }
        result.sourceHeads = carried.heads.ids;
        const auto localPath = url.toLocalFile();
        if (QUrl::fromLocalFile(localPath).toEncoded() != QByteArrayView(locator.data(), static_cast<qsizetype>(locator.size()))) {
            result.status = Status::SourceUnverified;
            return result;
        }
        const auto absolute = QFile::encodeName(localPath).toStdString();
        for (const auto &walk : cut.walks) {
            const auto prefix = walk.root() == "/" ? walk.root() : walk.root() + '/';
            if (!absolute.starts_with(prefix) || absolute.size() <= prefix.size()) continue;
            const auto file = core.filePlacement(walk.scan().root, std::string_view(absolute).substr(prefix.size()));
            if (file && *file && (*file)->present)
                result.candidates.push_back({walk.scan(), walk.root(), **file});
            else if (!file && file.error().code != CoreErrorCode::Rejected)
                throw detail::Failure{file.error()};
        }
        if (!local || local->former.scan.generation != current.localGeneration
            || local->former.placement.handle.file != former.from) {
            result.status = result.candidates.size() > 1 ? Status::Ambiguous : Status::RestoreProvenanceUnknown;
            return result;
        }
        result.former = local->former;
        const auto *walk = rootIn(cut.walks, local->former.root);
        if (!walk) return result;
        result.sourceHeads = sourceHeads(core, former.from, target);
        if (result.sourceHeads.empty() || result.sourceHeads != local->sourceHeads
            || target.recording != local->target.recording || target.subject != local->target.subject
            || target.edition != local->target.edition) {
            result.status = Status::SourceUnverified;
            return result;
        }
        if (result.candidates.size() != 1) {
            result.status = result.candidates.empty() ? Status::NoCandidate : Status::Ambiguous;
            return result;
        }
        const auto &candidate = result.candidates.front();
        if (walk->identity() != local->originalRoot || candidate.scan.root != local->former.scan.root
            || candidate.placement.handle != local->former.placement.handle
            || candidate.placement.signature != local->former.placement.signature) {
            result.status = Status::Stale;
            return result;
        }
        ReadBudget budget(result.bytesRead, cancelled);
        try {
            auto media = readMedia(*walk, candidate.placement, budget, false);
            if (media && ((media->whole && local->wholeFile && *media->whole == *local->wholeFile)
                    || (media->audio && local->audio && *media->audio == *local->audio))) {
                result.status = Status::AlreadyBound;
                result.witness = media->whole ? std::move(*media->whole) : std::move(*media->audio);
            } else {
                result.status = Status::ConflictingEvidence;
            }
        } catch (const detail::Failure &error) {
            if (error.error.code == CoreErrorCode::ResourceRefused) result.status = Status::ReadLimit;
            else if (error.error.code == CoreErrorCode::Cancelled) result.status = Status::Cancelled;
            else throw;
        }
        return result;
    });
}

}
