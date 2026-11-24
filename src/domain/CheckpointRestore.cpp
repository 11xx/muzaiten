#include "domain/CheckpointRestore.h"

#include "domain/CoreGraph.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <QFile>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
namespace fs = std::filesystem;

constexpr auto receiptName = "checkpoint-restore.cbor";
constexpr auto stageOwnerName = ".muzaiten-restore.owner";
constexpr auto stageOwnerTempName = ".muzaiten-restore.owner.tmp";
constexpr std::string_view stagePrefix = ".muzaiten-restore-";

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

AppPaths::Profile profileAt(const fs::path &path)
{
    const auto root = QFile::decodeName(path.c_str());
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

struct FreshStageOwner {
    std::string stage, target, generation, operation;
    std::uint64_t dev = 0, ino = 0;
};

Value freshStageOwnerValue(const FreshStageOwner &owner)
{
    auto body = object();
    setMember(body, "version", Value{std::uint64_t(1)});
    setMember(body, "kind", stringValue("fresh-profile"));
    setMember(body, "stage", stringValue(owner.stage));
    setMember(body, "dev", Value{owner.dev});
    setMember(body, "ino", Value{owner.ino});
    setMember(body, "target", stringValue(owner.target));
    setMember(body, "generation", stringValue(owner.generation));
    setMember(body, "operation", stringValue(owner.operation));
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
        requiredUnsigned(saved, "ino", "Invalid restore staging owner inode")
    };
    if (textMember(saved, "kind") != "fresh-profile" || !validLeafName(owner.stage)
        || !owner.stage.starts_with(stagePrefix) || !validLeafName(owner.target)
        || owner.operation.empty() || !GenerationId::parse(owner.generation)
        || (owner.dev == 0) != (owner.ino == 0)
        || !std::ranges::equal(encodeRecord(freshStageOwnerValue(owner)), raw))
        fail(CoreErrorCode::UnsafePath, "Invalid restore staging ownership record");
    return owner;
}

void writeFreshStageOwner(int parentFd, const FreshStageOwner &owner)
{
    const auto raw = encodeRecord(freshStageOwnerValue(owner));
    writePrivateFileAt(parentFd, stageOwnerTempName, raw, "Cannot record restore staging ownership");
    if (::renameat(parentFd, stageOwnerTempName, parentFd, stageOwnerName) != 0)
        ioFailure("Cannot publish restore staging ownership");
    sync(parentFd);
}

void clearFreshStageOwner(int parentFd, bool syncParent)
{
    if (::unlinkat(parentFd, stageOwnerName, 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove restore staging ownership");
    if (::unlinkat(parentFd, stageOwnerTempName, 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove temporary restore staging ownership");
    if (syncParent) sync(parentFd);
}

void checkOwnedFileStat(const struct stat &info, bool strictPrivate = false)
{
    const mode_t forbidden = strictPrivate ? 077 : (S_IWGRP | S_IWOTH);
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & forbidden) || info.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore staging directory");
}

bool allowedGenerationFile(std::string_view name)
{
    for (const std::string_view base : {"core.sqlite", "history.sqlite"}) {
        if (name == base) return true;
        if (name.starts_with(base)) {
            const auto suffix = name.substr(base.size());
            if (suffix == "-wal" || suffix == "-shm" || suffix == "-journal" || suffix == ".lock"
                || suffix == ".accepted" || suffix.starts_with(".accepted."))
                return true;
        }
    }
    return name == "activation-receipt.cbor";
}

void removeOwnedDirectoryContents(int directoryFd, const std::function<void(std::string_view, bool, int)> &visitChild)
{
    const int duplicate = ::dup(directoryFd);
    if (duplicate < 0) ioFailure("Cannot enumerate restore staging directory");
    DIR *stream = ::fdopendir(duplicate);
    if (!stream) {
        ::close(duplicate);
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
            checkOwnedFileStat(info);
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
        }
    }
}

void removeOwnedGenerationDir(int generationFd)
{
    removeOwnedDirectoryContents(generationFd, [](std::string_view name, bool isDir, int) {
        if (isDir || !allowedGenerationFile(name))
            fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore generation");
    });
}

void removeOwnedFreshStage(int parentFd, const FreshStageOwner &owner)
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
    if (static_cast<std::uint64_t>(info.st_dev) != owner.dev || static_cast<std::uint64_t>(info.st_ino) != owner.ino)
        fail(CoreErrorCode::UnsafePath, "Restore staging directory does not match its ownership record");
    const auto lockName = owner.generation + ".lock";
    removeOwnedDirectoryContents(stageFd.fd, [&](std::string_view topName, bool topDir, int topFd) {
        if (!topDir) {
            if (topName != receiptName)
                fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore stage");
            return;
        }
        if (topName == "state" || topName == "cache" || topName == "config") {
            removeOwnedDirectoryContents(topFd, [](std::string_view, bool, int) {
                fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore profile");
            });
            return;
        }
        if (topName != "data")
            fail(CoreErrorCode::UnsafePath, "Unexpected directory in interrupted restore stage");
        removeOwnedDirectoryContents(topFd, [&](std::string_view dataName, bool dataDir, int dataFd) {
            if (!dataDir || dataName != "generations")
                fail(CoreErrorCode::UnsafePath, "Unexpected entry in interrupted restore data directory");
            removeOwnedDirectoryContents(dataFd, [&](std::string_view genName, bool genDir, int genFd) {
                if (genDir) {
                    if (genName != owner.generation)
                        fail(CoreErrorCode::UnsafePath, "Unexpected generation in interrupted restore stage");
                    removeOwnedGenerationDir(genFd);
                } else if (genName != lockName && genName != "selected.cbor" && genName != ".selected.cbor.tmp") {
                    fail(CoreErrorCode::UnsafePath, "Unexpected file in interrupted restore generations directory");
                }
            });
        });
    });
    if (::unlinkat(parentFd, owner.stage.c_str(), AT_REMOVEDIR) != 0)
        ioFailure("Cannot remove interrupted restore staging directory");
}

void removeTempOwnerIfPresent(int parentFd)
{
    struct stat info{};
    if (::fstatat(parentFd, stageOwnerTempName, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return;
        ioFailure("Cannot inspect temporary restore staging ownership");
    }
    checkOwnedFileStat(info, true);
    if (::unlinkat(parentFd, stageOwnerTempName, 0) != 0 && errno != ENOENT)
        ioFailure("Cannot remove temporary restore staging ownership");
}

bool reclaimFreshStage(int parentFd)
{
    bool changed = false;
    struct stat tempInfo{};
    if (::fstatat(parentFd, stageOwnerTempName, &tempInfo, AT_SYMLINK_NOFOLLOW) == 0) {
        removeTempOwnerIfPresent(parentFd);
        changed = true;
    } else if (errno != ENOENT) {
        ioFailure("Cannot inspect temporary restore staging ownership");
    }
    const auto raw = readPrivateFileAt(parentFd, stageOwnerName, 4096, CoreErrorCode::UnsafePath,
        "Invalid restore staging ownership file");
    if (!raw) return changed;
    const auto owner = decodeFreshStageOwner(*raw);
    removeOwnedFreshStage(parentFd, owner);
    clearFreshStageOwner(parentFd, false);
    return true;
}

class OwnedFreshStage {
public:
    OwnedFreshStage(int parent, const fs::path &parentPath, const std::string &target,
        const GenerationId &generation, const std::string &operation)
        : parentFd(parent),
          rootPath(parentPath / (std::string(stagePrefix) + generation.text())),
          owner{rootPath.filename().string(), target, generation.text(), operation, 0, 0}
    {
        writeFreshStageOwner(parentFd, owner);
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
            writeFreshStageOwner(parentFd, owner);
        } catch (...) {
            if (created) (void)::unlinkat(parentFd, owner.stage.c_str(), AT_REMOVEDIR);
            try {
                clearFreshStageOwner(parentFd, true);
            } catch (...) {
            }
            throw;
        }
    }

    ~OwnedFreshStage()
    {
        if (published) return;
        try {
            removeOwnedFreshStage(parentFd, owner);
            clearFreshStageOwner(parentFd, true);
        } catch (...) {
        }
    }

    OwnedFreshStage(const OwnedFreshStage &) = delete;
    OwnedFreshStage &operator=(const OwnedFreshStage &) = delete;

    const fs::path &path() const { return rootPath; }
    void markPublished() { published = true; }

private:
    int parentFd;
    fs::path rootPath;
    FreshStageOwner owner;
    bool published = false;
};

bool overlaps(const fs::path &a, const fs::path &b)
{
    return StorePaths::within(a, b) || StorePaths::within(b, a);
}

void checkDestination(const RestoreCheckpoint &command)
{
    using namespace StorePaths;
    const auto &target = command.destination;
    const auto name = QFile::decodeName(target.c_str());
    if (!target.is_absolute() || !target.has_filename() || target != isolatedRoot(profileAt(target))
        || target.native() != resolvedPath(name).native())
        fail(CoreErrorCode::UnsafePath, "Restore destination must use an absolute, canonical path");
    const auto source = resolvedPath(QFile::decodeName(command.source.c_str()));
    if (overlaps(target, source))
        fail(CoreErrorCode::UnsafePath, "Restore destination overlaps the checkpoint source");
    const auto active = AppPaths::resolveProfile();
    for (const auto &path : {active.root, active.data, active.state, active.cache, active.config}) {
        if (!path.isEmpty() && overlaps(target, resolvedPath(path)))
            fail(CoreErrorCode::UnsafePath, "Restore destination overlaps the caller's active profile");
    }
    if (command.operation.empty() || command.operation.size() > 128
        || command.operation.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") != std::string::npos)
        fail(CoreErrorCode::Rejected, "Invalid restore operation ID");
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
    const Descriptor file(::open((root / receiptName).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.fd < 0) ioFailure("Cannot create checkpoint restore outcome");
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::write(file.fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ioFailure("Cannot write checkpoint restore outcome");
        offset += count;
    }
    sync(file.fd);
}

std::pair<CoreInstallation, HistoryInstallation> reopen(const fs::path &root, const GenerationId &generation, bool checkPages)
{
    const auto path = checkedResult(HistoryPath::checked(profileAt(root), generation));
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
    CheckpointRestoreOutcome outcome{command.operation, std::string(textMember(saved, "listener")),
        command.lineage, {}, command.point, true};
    const auto &installed = items(member(saved, "installed"));
    if (installed.size() != 3) fail(CoreErrorCode::Rejected, "Invalid restored installation");
    outcome.installed = {std::string(asText(installed[0])), std::string(asText(installed[1])), std::string(asText(installed[2]))};
    checkIdentity(outcome.listener, "listener");
    const auto expected = receipt(outcome);
    if (encodeRecord(saved) != encodeRecord(expected)
        || (!command.listener.empty() && command.listener != outcome.listener))
        fail(CoreErrorCode::WrongOwner, "Restore destination belongs to another operation or selection");
    const auto [core, history] = reopen(command.destination, checkedResult(GenerationId::parse(outcome.installed.installation)), false);
    if (core.writerOrigin != outcome.installed.coreOrigin || history.writerOrigin != outcome.installed.historyOrigin
        || core.listener != outcome.listener || history.listener != outcome.listener)
        fail(CoreErrorCode::RecoveryRequired, "Restore outcome does not match the installed pair");
    return outcome;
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

CheckpointRestoreOutcome restore(const RestoreCheckpoint &command, CheckpointLimits limits, const PortableStop &stop)
{
    checkDestination(command);
    const auto parent = command.destination.parent_path();
    const Descriptor directory(::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    privateDirectory(directory.fd);
    if (::flock(directory.fd, LOCK_EX | LOCK_NB) != 0)
        fail(CoreErrorCode::Busy, "Restore destination parent is busy");
    const bool reclaimed = reclaimFreshStage(directory.fd);
    const auto leaf = command.destination.filename();
    struct stat existing{};
    if (::fstatat(directory.fd, leaf.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        auto outcome = replay(command);
        sync(directory.fd);
        return outcome;
    }
    if (errno != ENOENT) ioFailure("Cannot inspect restore destination");
    if (reclaimed) sync(directory.fd);

    const auto selection = checkedResult(inspectCheckpoint(command.source, command.lineage, command.point, limits, stop));
    if ((selection.kind == CheckpointPointKind::Prefix || !selection.unrecoveredSuffix.empty()) && !command.acceptPrefix)
        fail(CoreErrorCode::Rejected, "Restore choice omits a checkpoint suffix. Acknowledge the prefix explicitly");
    auto listener = selection.manifest.localListener;
    if (listener.empty()) listener = command.listener;
    else if (!command.listener.empty() && command.listener != listener)
        fail(CoreErrorCode::WrongOwner, "Explicit listener differs from the verified checkpoint listener");
    if (listener.empty())
        fail(CoreErrorCode::Rejected, "Checkpoint listener is unknown. Select the listener explicitly");
    checkIdentity(listener, "listener");

    const PortableStage stage([&](RecordVisitor &visitor) {
        if (auto read = readCheckpointSelection(command.source, selection.manifest, visitor, limits, stop); !read)
            throw Failure{std::move(read.error())};
    }, limits.scratchBytes);
    checkCancelled(stop);
    const auto generation = GenerationId::mint();
    OwnedFreshStage staging(directory.fd, parent, leaf.string(), generation, command.operation);
    const auto &root = staging.path();
    const auto path = checkedResult(HistoryPath::checked(profileAt(root), generation));
    PairProtocol::restoreFresh(path, stage, {listener, command.lineage.coreOrigin}, stop);

    const auto [core, history] = reopen(root, generation, true);
    if (core.listener != listener || history.listener != listener || core.writerOrigin == history.writerOrigin
        || core.writerOrigin == command.lineage.coreOrigin || core.writerOrigin == command.lineage.historyOrigin
        || history.writerOrigin == command.lineage.coreOrigin || history.writerOrigin == command.lineage.historyOrigin)
        fail(CoreErrorCode::RecoveryRequired, "Restored pair has unexpected installation identities");
    CheckpointRestoreOutcome outcome{command.operation, listener, command.lineage,
        {generation.text(), core.writerOrigin, history.writerOrigin}, command.point};
    writeReceipt(root, outcome);
    syncTree(root, stop);
    checkCancelled(stop);
    if (::renameat2(directory.fd, root.filename().c_str(), directory.fd, leaf.c_str(), RENAME_NOREPLACE) != 0)
        ioFailure("Cannot publish restored profile");
    staging.markPublished();
    sync(directory.fd);
    clearFreshStageOwner(directory.fd, true);
    return outcome;
}

}

CoreResult<CheckpointRestoreOutcome> restoreCheckpoint(const RestoreCheckpoint &command,
    CheckpointLimits limits, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        try {
            return restore(command, limits, cancelled);
        } catch (const fs::filesystem_error &) {
            fail(CoreErrorCode::Storage, "Cannot access the checkpoint restore profile");
        } catch (const std::bad_alloc &) {
            fail(CoreErrorCode::ResourceRefused, "Checkpoint restore exceeds its memory limit");
        }
    });
}

}
