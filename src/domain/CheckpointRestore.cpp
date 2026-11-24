#include "domain/CheckpointRestore.h"

#include "domain/CoreGraph.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <QFile>
#include <QTemporaryDir>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
namespace fs = std::filesystem;

constexpr auto receiptName = "checkpoint-restore.cbor";

struct Descriptor {
    explicit Descriptor(int descriptor) : fd(descriptor) {}
    ~Descriptor() { if (fd >= 0) ::close(fd); }
    Descriptor(const Descriptor &) = delete;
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

void privateDirectory(int fd)
{
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Restore requires a private directory owned by the caller");
}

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
    const auto leaf = command.destination.filename();
    struct stat existing{};
    if (::fstatat(directory.fd, leaf.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        auto outcome = replay(command);
        sync(directory.fd);
        return outcome;
    }
    if (errno != ENOENT) ioFailure("Cannot inspect restore destination");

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
    });
    checkCancelled(stop);
    QTemporaryDir staging(QFile::decodeName((parent / ".muzaiten-restore-XXXXXX").c_str()));
    if (!staging.isValid()) ioFailure("Cannot create private restore staging directory");
    const fs::path root = QFile::encodeName(staging.path()).toStdString();
    const auto generation = GenerationId::mint();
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
    staging.setAutoRemove(false);
    sync(directory.fd);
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
