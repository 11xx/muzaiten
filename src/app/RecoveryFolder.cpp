#include "app/RecoveryFolder.h"
#include "core/ScanReadWitness.h"

#include "app/StorePathChecks.h"
#include "domain/CoreStore.h"

#include <QDBusConnection>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSocketNotifier>
#include <QStorageInfo>
#include <QUuid>

#include <algorithm>
#include <array>
#include <fcntl.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;
namespace fs = std::filesystem;

namespace {

constexpr qint64 quietMs = 2000;
constexpr qint64 startupDelayMs = 15000;
constexpr qint64 maximumDelayMs = 60000;
constexpr qint64 retryDelayMs = 30000;

bool isTransientResourceRefusal(const CoreError &error)
{
    if (error.code != CoreErrorCode::ResourceRefused) return false;
    return error.detail.find("WAL growth") != std::string::npos
        || error.detail.find("time limit") != std::string::npos;
}

QString pathOf(const QJsonObject &choice) { return choice.value(u"folder"_s).toString(); }

bool sameCut(const PairedCut &a, const PairedCut &b)
{
    return a.complete() && b.complete() && a.coreFrontier == b.coreFrontier
        && a.historyFrontier == b.historyFrontier && a.applied == b.applied;
}

QString nativeName(const fs::path &path) { return QFile::decodeName(path.c_str()); }

bool overlapsProfile(const fs::path &folder, const AppPaths::Profile &profile)
{
    for (const auto &path : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        if (path.isEmpty()) continue;
        const auto storage = StorePaths::resolvedPath(path);
        if (StorePaths::within(folder, storage) || StorePaths::within(storage, folder)) return true;
    }
    return false;
}

CheckpointDirectoryIdentity directoryIdentity(const fs::path &folder, bool writable)
{
    const auto name = nativeName(folder);
    struct stat info {};
    if (::lstat(folder.c_str(), &info) != 0)
        throw StorePaths::Refusal(name, u"The recovery directory at %1 is unavailable. "
            "Reconnect its volume or choose another location."_s.arg(name));
    if (S_ISLNK(info.st_mode) || !folder.is_absolute() || StorePaths::resolvedPath(name) != folder)
        throw StorePaths::Refusal(name, u"The recovery directory path %1 uses a symbolic link. "
            "Choose another location."_s.arg(name));
    if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
        throw StorePaths::Refusal(name, u"%1 must be a private directory owned by you. "
            "Check its type, ownership and permissions or choose another location."_s.arg(name));
    if (writable && (::access(folder.c_str(), W_OK | X_OK) != 0 || QStorageInfo(name).isReadOnly()))
        throw StorePaths::Refusal(name, u"The recovery directory at %1 is read-only. "
            "Check its permissions or choose a writable location."_s.arg(name));
    return {info.st_dev, info.st_ino};
}

std::optional<struct stat> recoveryMarkerFile(const fs::path &path)
{
    try {
        return StorePaths::privateFile(path);
    } catch (const StorePaths::Refusal &) {
        const auto name = nativeName(path);
        throw StorePaths::Refusal(name, u"Cannot safely read the recovery identity file at %1. "
            "Check its type, ownership and permissions or choose another location."_s.arg(name));
    }
}

QString folderMarker(const fs::path &folder, bool create)
{
    const auto path = folder / ".muzaiten-recovery-folder";
    const auto name = nativeName(path);
    auto info = recoveryMarkerFile(path);
    if (!info && create) {
        const auto identity = QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            const bool saved = ::write(fd, identity.constData(), static_cast<std::size_t>(identity.size())) == identity.size()
                && ::fsync(fd) == 0;
            ::close(fd);
            if (!saved) {
                ::unlink(path.c_str());
                throw StorePaths::Refusal(name, u"Cannot record the recovery directory identity."_s);
            }
            const int parent = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            const bool synced = parent >= 0 && ::fsync(parent) == 0;
            if (parent >= 0) ::close(parent);
            if (!synced)
                throw StorePaths::Refusal(name, u"Cannot sync the recovery directory identity."_s);
        } else if (errno != EEXIST) {
            throw StorePaths::Refusal(name, u"Cannot record the recovery directory identity."_s);
        }
        info = recoveryMarkerFile(path);
    }
    if (info && info->st_size == 36) {
        QFile file(name);
        if (file.open(QIODevice::ReadOnly)) {
            const auto identity = QString::fromLatin1(file.read(37));
            if (!QUuid::fromString(identity).isNull()) return identity;
        }
    }
    throw StorePaths::Refusal(name, u"The recovery directory identity is missing or invalid at %1. "
        "Reconnect the original volume or choose another location."_s.arg(name));
}

bool outsideAppStorage(const fs::path &path, const AppPaths::Profile &profile)
{
    return !overlapsProfile(path, profile) && !overlapsProfile(path, AppPaths::ordinaryProfile())
        && !overlapsProfile(path, AppPaths::xdgProfile());
}

QJsonObject pointStatus(const CheckpointManifest &manifest)
{
    const auto &tip = manifest.segments.back();
    return {{u"generation"_s, QString::fromStdString(tip.generation)},
            {u"sha256"_s, QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(tip.digest.data()), tip.digest.size()).toHex())},
            {u"completed"_s, QString::number(manifest.completedAtMs)},
            {u"core"_s, QString::number(manifest.cut.coreFrontier)},
            {u"history"_s, QString::number(manifest.cut.historyFrontier)},
            {u"pair"_s, QString::number(manifest.cut.applied)},
            {u"segments"_s, static_cast<int>(manifest.segments.size())}};
}

bool meetsCut(const QJsonObject &point, const PairedCut &cut)
{
    return !point.isEmpty() && cut.complete() && point.value(u"core"_s).toString() == QString::number(cut.coreFrontier)
        && point.value(u"history"_s).toString() == QString::number(cut.historyFrontier)
        && point.value(u"pair"_s).toString() == QString::number(cut.applied);
}

void drainMountTable(int fd)
{
    char buffer[4096];
    if (::lseek(fd, 0, SEEK_SET) >= 0)
        while (::read(fd, buffer, sizeof buffer) > 0) {}
}

}

RecoveryFolder::RecoveryFolder(DomainCoordinator &owner, AppPaths::Profile profile, QObject *parent)
    : QObject(parent), m_owner(owner), m_profile(std::move(profile)),
      m_choiceFile(QDir(m_profile.state).filePath(u"recovery-%1.json"_s.arg(
          QString::fromStdString(owner.identity()->installation)))), m_live(owner.currentCut())
{
    m_clock.start();
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &RecoveryFolder::start);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &RecoveryFolder::destinationChanged);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &RecoveryFolder::destinationChanged);
    QDBusConnection::systemBus().connect(u"org.freedesktop.login1"_s, u"/org/freedesktop/login1"_s,
        u"org.freedesktop.login1.Manager"_s, u"PrepareForSleep"_s, this, SLOT(prepareForSleep(bool)));
    try {
        if (StorePaths::privateFile(StorePaths::absolute(m_choiceFile))) {
            QFile file(m_choiceFile);
            if (!file.open(QIODevice::ReadOnly) || file.size() > 16384)
                throw StorePaths::Refusal(m_choiceFile, u"Cannot read the saved recovery choice."_s);
            m_choice = QJsonDocument::fromJson(file.readAll()).object();
            if (m_choice.value(u"decision"_s) != u"declined"_s
                && (m_choice.value(u"decision"_s) != u"enabled"_s || pathOf(m_choice).isEmpty()))
                throw StorePaths::Refusal(m_choiceFile, u"The saved recovery choice is invalid."_s);
            if (m_choice.value(u"decision"_s) == u"enabled"_s
                && m_choice.value(u"stateDirectory"_s).toString() != nativeName(StorePaths::resolvedPath(m_profile.state)))
                m_choice = {};
            m_lastPoint = m_choice.value(u"last"_s).toObject();
        }
    } catch (const StorePaths::Refusal &failure) {
        m_choice = {{u"decision"_s, u"invalid"_s}};
        m_error = QString::fromUtf8(failure.what());
    }
    watchDestination();
    if (!pathOf(m_choice).isEmpty()) {
        m_owner.observeDurableFrontiers(this, [this](const Cut &cut) { observe(cut); });
        // Defer the initial launch check so startup UI and store initialization
        // do not immediately compete with a background checkpoint rollover.
        const auto now = m_clock.elapsed();
        m_firstDirty = now;
        m_latestDirty = now;
        m_retryAfter = now + startupDelayMs;
        schedule();
    }
}

RecoveryFolder::~RecoveryFolder() { stop(); }

QJsonObject RecoveryFolder::status() const
{
    return {{u"available"_s, true}, {u"decision"_s, m_choice.value(u"decision"_s)},
            {u"newer"_s, m_live && !meetsCut(m_lastPoint, *m_live)}, {u"folder"_s, pathOf(m_choice)}, {u"busy"_s, m_job.has_value()},
            {u"current"_s, current()}, {u"unavailable"_s, m_unavailable},
            {u"cancelled"_s, m_cancelled}, {u"error"_s, m_error}, {u"last"_s, m_lastPoint},
            {u"exporting"_s, m_exporting}, {u"exportMessage"_s, m_exportMessage}};
}

bool RecoveryFolder::save(const QJsonObject &choice)
{
    try {
        (void)StorePaths::privateFile(StorePaths::absolute(m_choiceFile));
    } catch (const StorePaths::Refusal &) {
        return false;
    }
    QSaveFile file(m_choiceFile);
    const auto bytes = QJsonDocument(choice).toJson(QJsonDocument::Compact);
    return file.open(QIODevice::WriteOnly) && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        && file.write(bytes) == bytes.size() && file.commit();
}

QString RecoveryFolder::choose(const QString &parent)
{
    if (m_stopped || m_job) return u"Wait for the current recovery operation to finish."_s;
    if (parent.isEmpty()) return u"Choose an existing directory for Muzaiten Recovery."_s;
    std::error_code error;
    const auto location = fs::canonical(StorePaths::absolute(parent), error);
    if (error || !fs::is_directory(location, error))
        return u"Cannot open %1 as a directory. "
            "Reconnect its volume or choose another existing directory."_s.arg(parent);
    try {
        const auto folder = location / "Muzaiten Recovery";
        if (!outsideAppStorage(folder, m_profile))
            return u"Choose a location outside application data, cache, state and configuration."_s;
        if (::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST)
            return u"Cannot create the recovery directory at %1. "
                "Check permissions and free space or choose another location."_s.arg(nativeName(folder));
        (void)directoryIdentity(folder, true);
        const auto identity = folderMarker(folder, true);
        const QJsonObject choice{{u"decision"_s, u"enabled"_s}, {u"folder"_s, nativeName(folder)},
            {u"identity"_s, identity}, {u"stateDirectory"_s, nativeName(StorePaths::resolvedPath(m_profile.state))}};
        if (!save(choice)) return u"Cannot save the recovery directory choice."_s;
        m_choice = choice;
        m_fileVersions.clear();
        m_owner.observeDurableFrontiers(this, [this](const Cut &cut) { observe(cut); });
        m_live = m_owner.currentCut();
        m_lastPoint = {};
        m_verified.reset();
        m_error.clear();
        m_cancelled = m_unavailable = false;
        resetFailureBackoff();
        watchDestination();
        markDirty(true);
        emit changed();
        return {};
    } catch (const StorePaths::Refusal &failure) {
        return QString::fromUtf8(failure.what());
    }
}

QString RecoveryFolder::decline()
{
    if (m_stopped || m_job) return u"Wait for the current recovery operation to finish."_s;
    const QJsonObject choice{{u"decision"_s, u"declined"_s}};
    if (!save(choice)) return u"Cannot save the recovery directory choice."_s;
    m_choice = choice;
    m_fileVersions.clear();
    m_owner.observeDurableFrontiers(nullptr, {});
    m_lastPoint = {};
    m_verified.reset();
    m_firstDirty.reset();
    m_error.clear();
    m_cancelled = m_unavailable = false;
    resetFailureBackoff();
    m_timer.stop();
    watchDestination();
    emit changed();
    return {};
}

void RecoveryFolder::watchDestination()
{
    QStringList files;
    for (const auto &[file, version] : m_fileVersions)
        if (version) files.append(nativeName(file));
    const auto watchedFiles = m_watcher.files();
    for (const auto &entry : watchedFiles)
        if (!files.contains(entry)) m_watcher.removePath(entry);
    for (const auto &file : files)
        if (!watchedFiles.contains(file)) m_watcher.addPath(file);

    const auto path = pathOf(m_choice);
    if (path.isEmpty()) {
        if (!m_watcher.directories().isEmpty()) m_watcher.removePaths(m_watcher.directories());
        if (m_mountWatch) m_mountWatch->setEnabled(false);
        return;
    }
    if (m_mounts < 0) {
        m_mounts = ::open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
        if (m_mounts >= 0) {
            m_mountWatch = new QSocketNotifier(m_mounts, QSocketNotifier::Exception, this);
            connect(m_mountWatch, &QSocketNotifier::activated, this, [this] {
                drainMountTable(m_mounts);
                destinationChanged();
            });
            drainMountTable(m_mounts);
        }
    }
    if (m_mountWatch) m_mountWatch->setEnabled(true);
    auto directory = QFileInfo(path).absolutePath();
    while (!QFileInfo(directory).isDir() && directory != u"/"_s)
        directory = QFileInfo(directory).absolutePath();
    QStringList wanted{directory};
    if (QFileInfo(path).isDir()) wanted.append(path);
    if (!m_fileVersions.empty()) {
        const auto lineage = nativeName(m_fileVersions.begin()->first.parent_path());
        if (QFileInfo(lineage).isDir()) wanted.append(lineage);
    }
    const auto watched = m_watcher.directories();
    for (const auto &entry : watched)
        if (!wanted.contains(entry)) m_watcher.removePath(entry);
    for (const auto &entry : wanted)
        if (!watched.contains(entry)) m_watcher.addPath(entry);
}

CoreResult<CheckpointDirectoryIdentity> RecoveryFolder::destination() const
{
    const auto folder = StorePaths::absolute(pathOf(m_choice));
    try {
        const auto identity = directoryIdentity(folder, true);
        if (!outsideAppStorage(folder, m_profile))
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
                "The recovery directory overlaps application storage. Choose another location."});
        if (folderMarker(folder, false) == m_choice.value(u"identity"_s).toString()) return identity;
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
            "The selected recovery directory was replaced. Reconnect its volume or choose another location."});
    } catch (const StorePaths::Refusal &failure) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, failure.what()});
    }
}

bool RecoveryFolder::refreshFileVersions()
{
    bool changed = false;
    for (auto &[file, version] : m_fileVersions) {
        const auto observed = scanPathWitness(file.native());
        if (observed != version) {
            version = observed;
            changed = true;
        }
    }
    return changed;
}

void RecoveryFolder::destinationChanged()
{
    if (m_stopped || pathOf(m_choice).isEmpty()) return;
    const auto selected = destination();
    if (selected) {
        const bool changedFiles = refreshFileVersions();
        // A rename can retire a file watch after the directory event has
        // already reported its replacement.
        watchDestination();
        if (!changedFiles && !m_unavailable) return;
        m_verified.reset();
        m_unavailable = false;
        m_error.clear();
        resetFailureBackoff();
        markDirty(true);
        emit changed();
    } else {
        m_timer.stop();
        const auto error = QString::fromStdString(selected.error().detail);
        const bool changedStatus = !m_unavailable || m_error != error;
        m_unavailable = true;
        m_error = error;
        watchDestination();
        if (m_job && !m_exporting) m_job->cancel();
        if (changedStatus) emit changed();
    }
}

void RecoveryFolder::prepareForSleep(bool sleeping)
{
    if (sleeping || m_stopped || pathOf(m_choice).isEmpty()) return;
    destinationChanged();
    if (!m_unavailable && !current() && !m_cancelled && !m_pausedOnFailure) markDirty(true);
}

bool RecoveryFolder::current() const
{
    return !m_unavailable && m_verified && m_live && sameCut(*m_verified, *m_live);
}

void RecoveryFolder::observe(const Cut &cut)
{
    const auto wasCurrent = current();
    const auto hadNewer = m_live && !meetsCut(m_lastPoint, *m_live);
    m_live = cut;
    if (pathOf(m_choice).isEmpty() || m_stopped) return;
    if (!current() && !m_pausedOnFailure) markDirty();
    if (wasCurrent != current() || hadNewer != !meetsCut(m_lastPoint, cut)) emit changed();
}

void RecoveryFolder::resetFailureBackoff()
{
    m_consecutiveFailures = 0;
    m_pausedOnFailure = false;
    m_retryAfter = 0;
}

void RecoveryFolder::markDirty(bool immediate)
{
    const auto now = m_clock.elapsed();
    if (!m_firstDirty || immediate) m_firstDirty = now;
    m_latestDirty = now;
    if (immediate) {
        m_latestDirty -= quietMs;
        m_retryAfter = 0;
    }
    schedule();
}

void RecoveryFolder::schedule()
{
    if (m_stopped || m_job || m_unavailable || m_pausedOnFailure || m_bulkActive || !m_firstDirty) return;
    const auto deadline = std::max(m_retryAfter, std::min(m_latestDirty + quietMs, *m_firstDirty + maximumDelayMs));
    m_timer.start(static_cast<int>(std::max<qint64>(0, deadline - m_clock.elapsed())));
}

void RecoveryFolder::start()
{
    if (m_stopped || m_job || m_bulkActive || pathOf(m_choice).isEmpty() || !m_firstDirty) return;
    m_firstDirty.reset();
    if (current()) return;
    const auto selected = destination();
    if (!selected) {
        m_unavailable = true;
        m_error = QString::fromStdString(selected.error().detail);
        emit changed();
        return;
    }
    m_cancelled = false;
    m_error.clear();
    const auto folder = StorePaths::absolute(pathOf(m_choice));
    auto sent = checkpoint(m_owner, this, folder, CheckpointMode::Rollover,
        [this](auto result) { finish(std::move(result)); }, {}, {}, *selected);
    if (sent) m_job = std::move(*sent);
    else {
        finish(std::unexpected(std::move(sent.error())));
        return;
    }
    emit changed();
}

void RecoveryFolder::finish(CoreResult<CheckpointOutcome> result)
{
    m_job.reset();
    if (m_stopped) return;
    bool modifiedAfterVerify = false;
    if (result) {
        m_fileVersions.clear();
        for (const auto &[file, version] : result->verifiedFiles) m_fileVersions.emplace(file, version);
        watchDestination();
        if (refreshFileVersions()) {
            modifiedAfterVerify = true;
            result = std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Checkpoint files changed after verification"});
            m_verified.reset();
            watchDestination();
        }
    }
    if (result) {
        resetFailureBackoff();
        m_verified = result->manifest.cut;
        m_lastPoint = pointStatus(result->manifest);
        m_choice.insert(u"last"_s, m_lastPoint);
        if (!save(m_choice)) m_error = u"The checkpoint was verified, but its status could not be saved."_s;
        if (current()) m_firstDirty.reset();
        else if (!m_firstDirty) markDirty();
    } else {
        const auto code = result.error().code;
        if (code == CoreErrorCode::RecoveryRequired) m_verified.reset();
        m_cancelled = code == CoreErrorCode::Cancelled && !m_unavailable;
        if (!m_cancelled && !m_unavailable) m_error = QString::fromStdString(result.error().detail);
        if (m_cancelled) {
            m_firstDirty.reset();
        } else if (code == CoreErrorCode::Busy) {
            // Another paired reader can briefly occupy the only read lane.
            ++m_consecutiveFailures;
            const int shift = std::min(m_consecutiveFailures - 1, 3);
            m_retryAfter = m_clock.elapsed() + (retryDelayMs << shift);
            if (!m_firstDirty) markDirty();
        } else if (modifiedAfterVerify || isTransientResourceRefusal(result.error())
            || code == CoreErrorCode::Storage) {
            // Transient resource pressure or post-verification modification uses
            // bounded exponential backoff before pausing automatic retries.
            ++m_consecutiveFailures;
            static constexpr std::array<qint64, 3> backoffMs{60000, 300000, 1800000};
            if (m_consecutiveFailures <= static_cast<int>(backoffMs.size())) {
                m_retryAfter = m_clock.elapsed() + backoffMs[static_cast<std::size_t>(m_consecutiveFailures - 1)];
                if (modifiedAfterVerify && !m_firstDirty) markDirty();
            } else {
                m_pausedOnFailure = true;
                m_firstDirty.reset();
                m_timer.stop();
            }
        } else {
            // Deterministic structural or budget refusals repeat identically until
            // the destination changes or the user explicitly requests a retry.
            m_pausedOnFailure = true;
            m_firstDirty.reset();
            m_timer.stop();
        }
    }
    emit changed();
    schedule();
}

void RecoveryFolder::retry()
{
    if (m_stopped || m_job || pathOf(m_choice).isEmpty()) return;
    m_cancelled = false;
    resetFailureBackoff();
    m_verified.reset();
    destinationChanged();
    if (!m_unavailable) markDirty(true);
    emit changed();
}

QString RecoveryFolder::exportFile(const QString &path)
{
    if (m_stopped || m_job) return u"Wait for the current recovery operation to finish."_s;
    const auto file = StorePaths::absolute(path);
    try {
        const auto canonical = StorePaths::resolvedPath(path);
        if (!outsideAppStorage(canonical, m_profile))
            return u"Choose an export location outside application data, cache, state and configuration."_s;
        const auto folder = pathOf(m_choice);
        if (!folder.isEmpty() && StorePaths::within(canonical, StorePaths::absolute(folder)))
            return u"Choose an export location outside the automatic recovery directory."_s;
    } catch (const StorePaths::Refusal &failure) {
        return QString::fromUtf8(failure.what());
    }
    auto sent = exportCheckpointFile(m_owner, this, file, [this](CoreResult<CheckpointFileExportOutcome> result) {
        m_job.reset();
        m_exporting = false;
        if (m_stopped) return;
        if (result) m_exportMessage = u"Verified recovery file saved at %1."_s.arg(nativeName(result->file));
        else if (result.error().code == CoreErrorCode::Cancelled) m_exportMessage = u"Export cancelled."_s;
        else m_exportMessage = QString::fromStdString(result.error().detail);
        emit changed();
        schedule();
    });
    if (!sent) return QString::fromStdString(sent.error().detail);
    m_timer.stop();
    m_job = std::move(*sent);
    m_exporting = true;
    m_exportMessage.clear();
    emit changed();
    return {};
}

void RecoveryFolder::cancel()
{
    if (m_job) m_job->cancel();
}

void RecoveryFolder::setBulkActivity(bool active)
{
    if (m_bulkActive == active) return;
    m_bulkActive = active;
    if (m_bulkActive) {
        m_timer.stop();
    } else {
        schedule();
    }
}

void RecoveryFolder::stop()
{
    if (m_stopped) return;
    m_stopped = true;
    m_timer.stop();
    cancel();
    delete m_mountWatch;
    m_mountWatch = nullptr;
    if (m_mounts >= 0) ::close(m_mounts);
    m_mounts = -1;
}
