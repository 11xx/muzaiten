#include "scanner/RatingFilePublication.h"

#include "core/ScanReadWitness.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/ScopeGuard.h"

#include <sodium/crypto_hash_sha256.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <map>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <vector>

namespace muzaiten::scanner {
namespace {

using State = RatingFilePublication::State;
constexpr std::size_t maxAttributes = 128 * 1024;
constexpr std::size_t maxAttributeNames = 64 * 1024;
constexpr auto sourceFlags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
// Inode flags that a new file can be given again after its data is written.
constexpr int preservedFlags = FS_NOCOMP_FL | FS_COMPR_FL;

class Descriptor {
public:
    explicit Descriptor(int descriptor = -1) : fd(descriptor) {}
    ~Descriptor() { if (fd >= 0) close(fd); }
    Descriptor(const Descriptor &) = delete;

    explicit operator bool() const { return fd >= 0; }
    operator int() const { return fd; }

    std::optional<struct stat> info() const
    {
        struct stat result {};
        if (fstat(fd, &result) != 0) return {};
        return result;
    }
    std::optional<ScanReadWitness> witness() const
    {
        const auto value = info();
        return value ? scanReadWitness(*value) : std::nullopt;
    }

private:
    int fd;
};

struct Target {
    explicit Target(const std::string &path)
        : folder(path.substr(0, std::max<std::size_t>(1, path.rfind('/')))),
          name(path.substr(path.rfind('/') + 1)), parent(openFolder(folder))
    {}

    bool present() const { return parent && !name.empty(); }

    bool anchored(std::uint64_t device, std::uint64_t inode) const
    {
        const Descriptor fresh(openFolder(folder));
        const auto info = parent.info(), again = fresh.info();
        return info && again
            && muzaiten::fs_identity::devicesMatchPersisted(device, static_cast<std::uint64_t>(info->st_dev))
            && info->st_ino == inode
            && again->st_dev == info->st_dev && again->st_ino == info->st_ino;
    }

    static int openFolder(const std::string &path)
    {
        const open_how how{.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
            .mode = 0, .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS};
        return static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how)));
    }

    const std::string folder, name;
    const Descriptor parent;
};

bool sameObject(const std::optional<ScanReadWitness> &actual, const ScanReadWitness &expected)
{
    return scanWitnessSameObjectPersisted(actual, expected);
}

std::optional<ScanReadWitness> named(int parent, const char *name)
{
    struct stat info {};
    if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) != 0) return {};
    return scanReadWitness(info);
}

bool absent(int parent, const char *name)
{
    struct stat info {};
    return fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT;
}

bool transfer(int from, const char *name, int to, const char *destination)
{
    return renameat2(from, name, to, destination, RENAME_NOREPLACE) == 0;
}

int syncDescriptor(int fd)
{
    for (;;) {
        if (::fsync(fd) == 0) return 0;
        if (errno != EINTR) return -1;
    }
}

bool safeSide(const Descriptor &side, std::uint64_t device, std::uint64_t inode)
{
    const auto info = side.info();
    return info && S_ISDIR(info->st_mode)
        && muzaiten::fs_identity::devicesMatchPersisted(device, static_cast<std::uint64_t>(info->st_dev))
        && info->st_ino == inode
        && info->st_uid == geteuid() && (info->st_mode & 0777) == 0700;
}

struct Attributes {
    std::uint32_t owner, group, mode;
    int flags;
    std::map<std::string, std::string> extended;

    std::string fingerprint() const
    {
        muzaiten::native::BinaryWriter stream;
        stream.writeBe32(owner);
        stream.writeBe32(group);
        stream.writeBe32(mode);
        for (const auto &[key, value] : extended) {
            stream.writeBe32(static_cast<std::uint32_t>(key.size()));
            stream.writeBytes(key.data(), key.size());
            stream.writeBe32(static_cast<std::uint32_t>(value.size()));
            stream.writeBytes(value.data(), value.size());
        }
        // A clear flag adds nothing, so a journal stays valid for a file that
        // has neither.
        for (const int flag : {FS_NOCOMP_FL, FS_COMPR_FL})
            if (flags & flag) stream.writeBe32(static_cast<std::uint32_t>(flag));
        const auto hash = muzaiten::native::sha256Bytes(stream.bytes());
        return std::string(reinterpret_cast<const char *>(hash.data()), hash.size());
    }
};

std::optional<Attributes> metadata(const Descriptor &file)
{
    const auto info = file.info();
    if (!info || !S_ISREG(info->st_mode) || info->st_nlink != 1 || info->st_uid != geteuid()
        || (info->st_mode & (S_ISUID | S_ISGID | S_ISVTX))) return {};
    int flags = 0;
    if (ioctl(file, FS_IOC_GETFLAGS, &flags) < 0) {
        // exFAT, most network mounts and FUSE have no inode flags to lose.
        if (errno != ENOTTY && errno != EOPNOTSUPP) return {};
        flags = 0;
    }
    if (flags & ~(FS_EXTENT_FL | preservedFlags)) return {};
    Attributes result{info->st_uid, info->st_gid, info->st_mode & 0777, flags, {}};
    std::string list(maxAttributeNames, '\0');
    auto length = flistxattr(file, list.data(), list.size());
    if (length < 0 && errno == EOPNOTSUPP) length = 0;
    if (length < 0) return {};
    list.resize(static_cast<std::size_t>(length));
    std::size_t total = list.size();
    std::size_t pos = 0;
    while (pos < list.size()) {
        const std::size_t nul = list.find('\0', pos);
        const std::size_t end = nul == std::string::npos ? list.size() : nul;
        if (end > pos) {
            std::string key = list.substr(pos, end - pos);
            // Btrfs keeps the compression method of a file in an attribute.
            if (!key.starts_with("user.") && key != "system.posix_acl_access" && key != "btrfs.compression")
                return {};
            const auto size = fgetxattr(file, key.c_str(), nullptr, 0);
            if (size < 0 || static_cast<std::size_t>(size) > maxAttributes - total) return {};
            std::string value(static_cast<std::size_t>(size), '\0');
            if (fgetxattr(file, key.c_str(), value.data(), value.size()) != size) return {};
            result.extended.emplace(std::move(key), std::move(value));
            total += static_cast<std::size_t>(size);
        }
        if (nul == std::string::npos) break;
        pos = nul + 1;
    }
    return result;
}

bool setMetadata(const Descriptor &file, const Attributes &source)
{
    if (fchown(file, source.owner, source.group) != 0 || fchmod(file, source.mode) != 0) return false;
    const auto existing = metadata(file);
    if (!existing) return false;
    for (const auto &[key, value] : existing->extended)
        if (!source.extended.contains(key) && fremovexattr(file, key.c_str()) != 0) return false;
    for (const auto &[key, value] : source.extended)
        if (fsetxattr(file, key.c_str(), value.data(), value.size(), 0) != 0) return false;
    // An attribute above may already have changed the flags.
    const auto current = metadata(file);
    if (!current) return false;
    auto flags = (current->flags & ~preservedFlags) | (source.flags & preservedFlags);
    if (flags != current->flags && ioctl(file, FS_IOC_SETFLAGS, &flags) != 0) return false;
    const auto applied = metadata(file);
    return applied && applied->fingerprint() == source.fingerprint();
}

std::string digest(const Descriptor &source, int destination = -1)
{
    crypto_hash_sha256_state state{};
    ::crypto_hash_sha256_init(&state);
    std::vector<char> buffer(256 * 1024);
    for (;;) {
        const auto read = ::read(source, buffer.data(), buffer.size());
        if (read < 0 && errno == EINTR) continue;
        if (read < 0) return {};
        if (read == 0) {
            std::string out(crypto_hash_sha256_BYTES, '\0');
            ::crypto_hash_sha256_final(&state, reinterpret_cast<unsigned char *>(out.data()));
            return out;
        }
        ::crypto_hash_sha256_update(&state, reinterpret_cast<const unsigned char *>(buffer.data()),
                                    static_cast<unsigned long long>(read));
        if (destination < 0) continue;
        for (ssize_t offset = 0; offset < read;) {
            const auto written = ::write(destination, buffer.data() + offset, static_cast<std::size_t>(read - offset));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return {};
            offset += written;
        }
    }
}

bool verified(const Descriptor &file, const ScanReadWitness &identity, std::string_view hash,
    std::string_view fingerprint)
{
    const auto observed = file.witness();
    const auto attrs = metadata(file);
    const std::string attrFp = attrs ? attrs->fingerprint() : std::string{};
    const std::string fileDigest = digest(file);
    return sameObject(observed, identity) && attrs
        && attrFp == fingerprint
        && fileDigest == hash
        && file.witness() == observed;
}

// A conflicting open breaks the lease by notifying this thread. Deliver the
// notification locally and keep it blocked until both leases are released.
class LeaseSignal {
public:
    LeaseSignal()
    {
        sigemptyset(&signal);
        sigaddset(&signal, SIGIO);
        blocked = pthread_sigmask(SIG_BLOCK, &signal, &previous) == 0;
    }
    ~LeaseSignal()
    {
        if (!blocked) return;
        const timespec immediately{};
        while (sigtimedwait(&signal, nullptr, &immediately) == SIGIO) {}
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    }
    bool watch(int fd) const
    {
        const f_owner_ex owner{F_OWNER_TID, static_cast<pid_t>(syscall(SYS_gettid))};
        return blocked && fcntl(fd, F_SETOWN_EX, &owner) == 0 && fcntl(fd, F_SETLEASE, F_WRLCK) == 0;
    }

private:
    sigset_t signal{}, previous{};
    bool blocked = false;
};

}

std::expected<RatingFilePublication, std::string> RatingFilePublication::prepare(const CoreRatingStage &stage,
    domain::RatingPublicationProof::DirectoryMountStatFn statNode)
{
    RatingFilePublication pending;
    pending.sourcePath = stage.claim().path;
    pending.before = stage.before().witness;
    pending.beforeHash = stage.before().bytes.whole;
    pending.preservedHeader = stage.before().bytes.nonRatingHeader;
    pending.preservedTail = stage.before().bytes.tail;
    pending.previousFields = stage.before().fields;
    pending.intendedFields = stage.prepared().intended;
    const Target target(pending.sourcePath);
    const auto parent = target.parent.info();
    if (!target.present() || !parent || parent->st_dev != pending.before.device)
        return std::unexpected("The file parent is unavailable, linked or on another device");
    pending.parentDevice = parent->st_dev;
    pending.parentInode = parent->st_ino;
    if (!stage.rootPath().empty()) {
        if (auto mounts = observeNestedMounts(stage.rootPath(), pending.sourcePath,
                pending.parentDevice, pending.parentInode, statNode)) {
            pending.nestedMountsObserved = true;
            pending.nestedMounts = std::move(*mounts);
        } else if (!verifyAnchoredParent(stage.rootPath(), pending.sourcePath,
                pending.parentDevice, pending.parentInode)) {
            return std::unexpected("The file scan root or parent changed during preparation");
        }
    }
    const bool matching = stage.prepared().status == PreparedRatingMirror::Status::AlreadyMatching;
    const Descriptor source(openat(target.parent, target.name.c_str(),
        (matching ? O_RDONLY : O_RDWR) | sourceFlags));
    if (!source || source.witness() != pending.before)
        return std::unexpected("The selected source changed or is read-only");
    const auto sourceInfo = source.info();
    if (!sourceInfo || (!matching && (!(sourceInfo->st_mode & S_IWUSR) || faccessat(target.parent,
        target.name.c_str(), W_OK, AT_EACCESS | AT_SYMLINK_NOFOLLOW) != 0)))
        return std::unexpected("The selected source is read-only");
    // Btrfs can set the no-compression flag while flushing file data.
    if (!matching && fsync(source) != 0)
        return std::unexpected("Cannot sync the selected source");
    const auto existing = metadata(source);
    if (!existing || source.witness() != pending.before)
        return std::unexpected("The source links or attributes cannot be preserved");
    pending.attributes = existing->fingerprint();
    pending.outputHash = stage.prepared().file.bytes.whole;
    if (matching) {
        pending.output = pending.before;
        return pending;
    }

    pending.sideName = ".muzaiten-rating-" + stage.claim().attempt;
    if (!validName(pending.sideName) || mkdirat(target.parent, pending.sideName.c_str(), 0700) != 0)
        return std::unexpected("The file parent cannot create private rating work");
    const Descriptor side(openat(target.parent, pending.sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
    const auto sideInfo = side.info();
    if (!sideInfo) return std::unexpected("Cannot open private rating work");
    pending.sideInode = sideInfo->st_ino;
    if (!safeSide(side, pending.parentDevice, pending.sideInode))
        return std::unexpected("Cannot secure private rating work");
    auto remove = muzaiten::native::makeScopeGuard([&] {
        unlinkat(side, "output", 0);
        unlinkat(target.parent, pending.sideName.c_str(), AT_REMOVEDIR);
    });

    const auto &staged = stage.prepared().file;
    const Descriptor input(open(staged.nativePath.c_str(), O_RDONLY | sourceFlags));
    const Descriptor output(openat(side, "output", O_WRONLY | O_CREAT | O_EXCL | sourceFlags, 0600));
    const std::string copiedDigest = digest(input, output);
    if (!input || !output || input.witness() != staged.witness
        || copiedDigest != pending.outputHash
        || input.witness() != staged.witness || fsync(output) != 0
        || !setMetadata(output, *existing) || fsync(output) != 0)
        return std::unexpected("Cannot copy and verify the prepared rating on the source filesystem");
    const auto outputWitness = output.witness();
    if (!outputWitness || source.witness() != pending.before || fsync(side) != 0 || fsync(target.parent) != 0)
        return std::unexpected("The source changed or its filesystem could not sync the rating stage");
    pending.output = *outputWitness;
    remove.dismiss();
    return pending;
}

std::expected<RatingFilePublication, std::string> RatingFilePublication::restore(std::string_view manifest)
{
    auto restored = domain::RatingPublicationProof::restore(manifest);
    if (!restored) return std::unexpected(std::move(restored.error()));
    RatingFilePublication result;
    static_cast<domain::RatingPublicationProof &>(result) = std::move(*restored);
    return result;
}

State RatingFilePublication::publish() const
{
    const Target target(sourcePath);
    const char *name = target.name.c_str();
    if (!target.anchored(parentDevice, parentInode) || named(target.parent, name) != before)
        return State::Conflict;
    if (sideName.empty()) return State::Matching;

    const LeaseSignal signal;
    const Descriptor side(openat(target.parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
    const Descriptor ready(openat(side, "output", O_RDWR | sourceFlags));
    const Descriptor source(openat(target.parent, name, O_RDWR | sourceFlags));
    if (!safeSide(side, parentDevice, sideInode) || !ready || ready.witness() != output || !source)
        return State::Blocked;
    if (!signal.watch(source) || !signal.watch(ready)) return State::Retry;
    const auto attrs = metadata(source), stageAttrs = metadata(ready);
    const auto fpMatches = [&](const auto &m) {
        return m && m->fingerprint() == attributes;
    };
    if (!fpMatches(attrs) || !fpMatches(stageAttrs)
        || source.witness() != before || named(target.parent, name) != before
        || named(side, "output") != output || !target.anchored(parentDevice, parentInode))
        return State::Conflict;

    if (!transfer(target.parent, name, side, "original")) return State::Retry;
    if (!sameObject(named(side, "original"), before) || !target.anchored(parentDevice, parentInode)
        || fcntl(source, F_GETLEASE) != F_WRLCK || fcntl(ready, F_GETLEASE) != F_WRLCK
        || !transfer(side, "output", target.parent, name)) {
        // If somebody claimed the vacant name, both versions remain intact.
        transfer(side, "original", target.parent, name);
        return State::Conflict;
    }
    return State::Published;
}

State RatingFilePublication::settle(std::optional<ScanReadWitness> *published,
    bool *untouched, std::string *preservedOriginal, SyncFn syncDir, std::string *deferReason) const
{
    const auto sync = syncDir ? syncDir : &syncDescriptor;
    if (untouched) *untouched = false;
    if (preservedOriginal) preservedOriginal->clear();
    if (deferReason) deferReason->clear();
    const auto syncFailure = [&] {
        if (deferReason) *deferReason = "Could not sync rating directory; deferring rating settlement";
        return State::Retry;
    };
    if (sideName.empty()) {
        if (untouched) *untouched = true;
        return verifyAnchoredWitness(before) ? State::Matching : State::Conflict;
    }
    const Target target(sourcePath);
    const char *name = target.name.c_str();
    if (!target.anchored(parentDevice, parentInode)) return State::Conflict;
    const Descriptor side(openat(target.parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
    if (!safeSide(side, parentDevice, sideInode)) return State::Conflict;
    const Descriptor original(openat(side, "original", O_RDONLY | sourceFlags));
    const Descriptor visible(openat(target.parent, name, O_RDONLY | sourceFlags));
    const bool stagedOutput = scanWitnessMatchesPersisted(output, named(side, "output"));
    if (absent(side, "original")) {
        if (scanWitnessMatchesPersisted(before, named(target.parent, name))) {
            if (sync(side) != 0 || sync(target.parent) != 0)
                return syncFailure();
            if (untouched) *untouched = stagedOutput;
            return State::Unchanged;
        }
        if (stagedOutput) {
            const auto current = visible.witness();
            if (verified(visible, before, beforeHash, attributes) && named(target.parent, name) == current) {
                if (sync(side) != 0 || sync(target.parent) != 0)
                    return syncFailure();
                if (untouched) *untouched = true;
                return State::Unchanged;
            }
            if (untouched) *untouched = true;
        }
        return State::Conflict;
    }

    const bool expectedOriginal = verified(original, before, beforeHash, attributes);
    if (expectedOriginal && !stagedOutput) {
        const auto after = visible.witness();
        if (verified(visible, output, outputHash, attributes) && named(target.parent, name) == after) {
            if (sync(side) != 0 || sync(target.parent) != 0)
                return syncFailure();
            if (published) *published = after;
            return State::Published;
        }
    }
    if (stagedOutput && absent(target.parent, name) && target.anchored(parentDevice, parentInode)
        && transfer(side, "original", target.parent, name)) {
        if (sync(side) != 0 || sync(target.parent) != 0)
            return syncFailure();
        if (untouched) *untouched = true;
        return expectedOriginal ? State::Unchanged : State::Conflict;
    }
    if (preservedOriginal) *preservedOriginal = preservedOriginalPath();
    return State::Conflict;
}

bool RatingFilePublication::cleanup(State state) const
{
    if (sideName.empty()) return true;
    if (state != State::Unchanged && state != State::Published && state != State::Conflict) return false;
    const Target target(sourcePath);
    if (!target.anchored(parentDevice, parentInode)) return false;
    const Descriptor side(openat(target.parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
    if (!side) return absent(target.parent, sideName.c_str()) && fsync(target.parent) == 0;
    if (!safeSide(side, parentDevice, sideInode)) return false;
    // An unused output is disposable only while it is still the prepared inode
    // and no preserved original occupies the staging directory.
    if ((state == State::Unchanged || state == State::Conflict) && absent(side, "original")) {
        if (!absent(side, "output")) {
            if (!scanWitnessMatchesPersisted(output, named(side, "output")) || unlinkat(side, "output", 0) != 0)
                return false;
        }
        if (fsync(side) != 0 || !target.anchored(parentDevice, parentInode)) return false;
        const Descriptor current(openat(target.parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
        if (!safeSide(current, parentDevice, sideInode)
            || unlinkat(target.parent, sideName.c_str(), AT_REMOVEDIR) != 0)
            return false;
        return fsync(target.parent) == 0;
    }
    return false;
}

bool RatingFilePublication::retireOriginal() const
{
    if (sideName.empty()) return false;
    const Target target(sourcePath);
    if (!target.anchored(parentDevice, parentInode)) return false;
    const Descriptor side(openat(target.parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
    if (!side) return absent(target.parent, sideName.c_str()) && fsync(target.parent) == 0;
    if (!safeSide(side, parentDevice, sideInode) || !absent(side, "output")) return false;

    // The private name is also a restart point between moving and unlinking
    // the original. A collision or a moved object with the wrong proof stays.
    if (!absent(side, "original") || !absent(side, "retiring")) {
        const bool moving = absent(side, "retiring");
        if (!moving && !absent(side, "original")) return false;
        const char *name = moving ? "original" : "retiring";
        const LeaseSignal signal;
        const Descriptor original(openat(side, name, O_RDWR | sourceFlags));
        if (!original || !signal.watch(original) || !verified(original, before, beforeHash, attributes)
            || named(side, name) != original.witness()
            || fcntl(original, F_GETLEASE) != F_WRLCK)
            return false;
        if (moving && !transfer(side, "original", side, "retiring")) return false;
        if (named(side, "retiring") != original.witness()
            || !sameObject(original.witness(), before) || fcntl(original, F_GETLEASE) != F_WRLCK
            || unlinkat(side, "retiring", 0) != 0)
            return false;
    }
    if (fsync(side) != 0 || !target.anchored(parentDevice, parentInode)) return false;
    const Descriptor current(openat(target.parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | sourceFlags));
    if (!safeSide(current, parentDevice, sideInode)
        || unlinkat(target.parent, sideName.c_str(), AT_REMOVEDIR) != 0)
        return false;
    return fsync(target.parent) == 0;
}

}
