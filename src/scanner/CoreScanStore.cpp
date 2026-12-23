#include "scanner/CoreScanStore.h"
#include "scanner/FileTagCaptureQt.h"

#include "native/EventLoop.h"
#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"
#include "domain/binding/FileContentProof.h"

#include "native/Crypto.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using namespace muzaiten::domain;

struct CoreScanStore::EnumeratedRoot {
    std::mutex mutex;
    std::optional<binding::RootIdentity> identity;

    void set(binding::RootIdentity value)
    {
        std::lock_guard lock(mutex);
        identity = value;
    }

    std::optional<binding::RootIdentity> get()
    {
        std::lock_guard lock(mutex);
        return identity;
    }
};

namespace {

class ScopedFd {
public:
    explicit ScopedFd(int descriptor = -1) : value(descriptor) {}
    ~ScopedFd() { if (value >= 0) close(value); }
    ScopedFd(ScopedFd &&other) noexcept : value(std::exchange(other.value, -1)) {}
    ScopedFd &operator=(ScopedFd &&other) noexcept
    {
        std::swap(value, other.value);
        return *this;
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    int get() const { return value; }
    explicit operator bool() const { return value >= 0; }

private:
    int value;
};

constexpr int anchoredDirFlags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

ScopedFd openWithinBorrowed(int baseFd, std::string_view path, int leafFlags, int *error = nullptr)
{
    ScopedFd current;
    int parentFd = baseFd;
    for (;;) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..") {
            if (error) *error = EINVAL;
            return ScopedFd();
        }
        const auto name = std::string(part);
        const auto flags = slash == path.npos ? leafFlags : anchoredDirFlags;
        ScopedFd child(openat(parentFd, name.c_str(), flags));
        if (!child) {
            if (error) *error = errno;
            return ScopedFd();
        }
        if (slash == path.npos) return child;
        current = std::move(child);
        parentFd = current.get();
        path.remove_prefix(slash + 1);
    }
}

ScopedFd openAnchoredRoot(std::string_view path, int *error = nullptr)
{
    if (path.empty() || path.front() != '/') {
        if (error) *error = EINVAL;
        return ScopedFd();
    }
    ScopedFd root(open("/", anchoredDirFlags));
    if (!root) {
        if (error) *error = errno;
        return root;
    }
    if (path != "/")
        root = openWithinBorrowed(root.get(), path.substr(1), anchoredDirFlags, error);
    return root;
}

enum class RootCheckStatus { Matched, Changed, Unavailable };

struct VerifiedRoot {
    RootCheckStatus status = RootCheckStatus::Unavailable;
    ScopedFd fd;
};

VerifiedRoot verifyEnumeratedRoot(std::string_view rootPath, binding::RootIdentity expected)
{
    int err = 0;
    auto fd = openAnchoredRoot(rootPath, &err);
    if (!fd) {
        const bool unavailable = err == ENOENT || err == ENOTDIR || err == ELOOP;
        return {unavailable ? RootCheckStatus::Unavailable : RootCheckStatus::Changed, ScopedFd{}};
    }
    struct stat st {};
    if (fstat(fd.get(), &st) != 0)
        return {RootCheckStatus::Changed, ScopedFd{}};
    if (!S_ISDIR(st.st_mode))
        return {RootCheckStatus::Unavailable, ScopedFd{}};
    if (binding::RootIdentity{st.st_dev, st.st_ino} != expected)
        return {RootCheckStatus::Changed, ScopedFd{}};
    return {RootCheckStatus::Matched, std::move(fd)};
}

std::string commandId()
{
    return muzaiten::native::randomUuidV4();
}

QString errorText(const CoreError &error)
{
    return QString::fromStdString(error.detail);
}

std::string absolute(const std::string &root, std::string_view relative)
{
    return root + (root == "/" ? "" : "/") + std::string(relative);
}

}

CoreScanStore::CoreScanStore(CorePath path, Database &configuration)
    : m_path(std::move(path))
    , m_configuration(configuration)
    , m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_tracksFlushTimer(*m_loop)
{
    m_tracksFlushTimer.setSingleShot(true);
    m_tracksFlushTimer.setInterval(100);
    m_tracksFlushTimer.onTimeout([this] { flushCommittedTracks(); });
}

void CoreScanStore::bind(DomainCoordinator &owner)
{
    m_owner = &owner;
    m_ownerAlive = owner.aliveToken();
    owner.observeBindingEvidence(m_alive.token(), [this] {
        m_evidenceChanged = true;
        reconcileEvidence();
    });
}
qint64 CoreScanStore::committedCaptures(quint64 run) const { return m_counts.value(run).committed; }
qint64 CoreScanStore::deferredCaptures(quint64 run) const { return m_counts.value(run).deferred; }

void CoreScanStore::refreshPendingCount() const
{
    if (hasOwner() && !m_owner->identity().has_value()) {
        return;
    }
    if (const auto reader = CoreStore::open(m_path)) {
        if (const auto count = reader->pendingFileCount()) {
            m_pendingCount = std::max(0, *count);
            m_pendingCountKnown = true;
        }
    }
}

int CoreScanStore::pendingCount() const
{
    if (!m_pendingCountKnown) {
        refreshPendingCount();
    }
    return m_pendingCount;
}

void CoreScanStore::clearPendingFill(std::function<void(bool ok, QString error)> done)
{
    if (!hasOwner() || m_stopped) {
        if (done) done(false, QStringLiteral("Selected scanner owner is unavailable"));
        return;
    }
    auto submitted = m_owner->submit(m_alive.token(), {commandId(), ClearPendingFileCaptures{}, {}},
        [this, done = std::move(done)](CoreResult<CoreCommandOutcome> outcome) mutable {
            if (!outcome) {
                if (done) done(false, errorText(outcome.error()));
                return;
            }
            m_pendingCount = 0;
            m_pendingCountKnown = true;
            if (done) done(true, {});
        });
    if (!submitted && done) {
        done(false, errorText(submitted.error()));
    }
}

void CoreScanStore::scheduleTracksFlush()
{
    if (m_stopped) return;
    if (!m_tracksFlushTimer.isActive()) {
        m_tracksFlushTimer.start();
    }
}

void CoreScanStore::flushCommittedTracks(std::optional<quint64> onlyRun)
{
    if (onlyRun) {
        auto it = m_bufferedTracks.find(*onlyRun);
        if (it != m_bufferedTracks.end()) {
            auto batch = std::move(it.value());
            m_bufferedTracks.erase(it);
            if (!batch.isEmpty()) tracksCommitted(*onlyRun, std::move(batch));
        }
        if (m_bufferedTracks.isEmpty()) m_tracksFlushTimer.stop();
        return;
    }
    m_tracksFlushTimer.stop();
    if (m_bufferedTracks.isEmpty()) return;
    auto pending = std::exchange(m_bufferedTracks, {});
    for (auto it = pending.begin(); it != pending.end(); ++it) {
        if (!it.value().isEmpty()) {
            tracksCommitted(it.key(), std::move(it.value()));
        }
    }
}

void CoreScanStore::cancelRun(quint64 run)
{
    if (const auto it = m_inFlight.constFind(run); it != m_inFlight.cend()) {
        const auto requests = it->values();
        for (const auto &request : requests) {
            request.cancel();
        }
    }
    flushCommittedTracks(run);
}

QVector<ScanRoot> CoreScanStore::enabledRoots() const { return m_configuration.enabledScanRoots(); }

std::expected<QHash<QString, TrackFingerprint>, QString> CoreScanStore::fingerprints(const QString &) const
{
    return std::unexpected(QStringLiteral("Core scans use native file placements"));
}

void CoreScanStore::configurePipeline(ScanPipeline *pipeline, const Run &run,
    const std::shared_ptr<ScanDelivery> &delivery)
{
    auto &previous = run.kind == Kind::Directory ? m_previousScan : m_previousFill;
    m_counts.remove(std::exchange(previous, run.id));
    m_counts.insert(run.id, CaptureCounts{});
    if (enabled(QStringLiteral("local-move/1")) || enabled(QStringLiteral("restored-binding/1"))
        || enabled(QStringLiteral("local-content-match/1")))
        pipeline->selectContentBudget(m_contentBudget);
    const auto guard = aliveToken();
    auto *loop = m_loop;
    pipeline->fileReadReady.connect(guard,
        [this, loop, guard, id = run.id, delivery](PendingFileRead file, std::optional<ScanReadWitness> witness,
                                     std::shared_ptr<const Track> track,
                                     std::shared_ptr<const binding::FileContentProof> content,
                                     std::optional<binding::RootIdentity> rootIdentity) {
            muzaiten::native::postGuarded(*loop, guard, [this, id, delivery, file = std::move(file), witness,
                track = std::move(track), content = std::move(content), rootIdentity]() mutable {
                admit(id, delivery, std::move(file), witness, std::move(track), std::move(content), rootIdentity);
            });
        });

    if (run.kind == Kind::MetadataFill) {
        pipeline->selectFileFill([path = m_path, priority = run.priorityDirectory.toUtf8().toStdString()]
            (const std::vector<std::string> &paths) -> std::expected<ScanPipeline::FileReadList, QString> {
            auto reader = CoreStore::open(path);
            if (!reader) return std::unexpected(errorText(reader.error()));
            if (!paths.empty()) {
                ScanPipeline::FileReadList reads;
                for (const auto &file : paths) {
                    auto result = reader->pendingFileRead(file);
                    if (!result) return std::unexpected(errorText(result.error()));
                    if (*result) reads.push_back(std::move(**result));
                    if (reads.size() >= maxFilePlacementPage) break;
                }
                return reads;
            }
            if (!priority.empty()) {
                auto selected = reader->pendingFileReads(priority, 256);
                if (!selected) return std::unexpected(errorText(selected.error()));
                if (!selected->empty()) return std::move(*selected);
            }
            auto selected = reader->pendingFileReads({}, 512);
            if (!selected) return std::unexpected(errorText(selected.error()));
            return std::move(*selected);
        });
        return;
    }

    const auto root = run.rootPath.toUtf8().toStdString();
    const auto token = m_activeRoot = std::make_shared<std::optional<Token>>();
    const auto walkedRoot = m_enumeratedRoot = std::make_shared<EnumeratedRoot>();
    m_walk.reset();
    m_revalidatedChanges.clear();
    m_rootChanged = false;
    m_rootChangeUnavailable = false;
    pipeline->selectPlacementObserver([this, loop, guard, token, walkedRoot]() -> std::optional<ScanPipeline::Options::ObservePlacements> {
        if (!*token) return {};
        return ScanPipeline::Options::ObservePlacements{
            **token,
            [this, loop, guard](binding::PlacementWalk walk) {
                muzaiten::native::postGuarded(*loop, guard, [this, walk = std::move(walk)]() mutable {
                    m_walk = std::move(walk);
                });
            },
            [walkedRoot](binding::RootIdentity identity) {
                walkedRoot->set(identity);
            }};
    });
    pipeline->fileScanStarted.connect(guard, [this, loop, guard, id = run.id, root, token, delivery] {
        muzaiten::native::postGuarded(*loop, guard, [this, id, root, token, delivery] {
            if (delivery->state().closed) { delivery->release(); return; }
            send(id, {commandId(), BeginFileScan{root}, {}}, [this, id, token, delivery](auto outcome) {
                if (!outcome) { refuse(id, delivery, errorText(outcome.error())); return; }
                *token = std::move(outcome->fileScan);
                delivery->release();
            });
        });
    });
    pipeline->filePlacementsReady.connect(guard,
        [this, loop, guard, id = run.id, token, walkedRoot, root, delivery](ScanFileChanges changes) {
            muzaiten::native::postGuarded(*loop, guard, [this, id, token, walkedRoot, root, delivery, changes = std::move(changes)]() mutable {
                commitPlacements(id, token, walkedRoot, std::move(root), delivery, std::move(changes), 3);
            });
        });
    pipeline->selectFilePlacements([path = m_path, token]() -> std::expected<ScanPipeline::PlacementMap, QString> {
        auto reader = CoreStore::open(path);
        if (!reader) return std::unexpected(errorText(reader.error()));
        ScanPipeline::PlacementMap states;
        std::string after;
        for (;;) {
            auto page = reader->filePlacements((**token).root, after, maxFilePlacementPage);
            if (!page) return std::unexpected(errorText(page.error()));
            if (page->empty()) return states;
            after = page->back().relativePath;
            for (auto &file : *page)
                states.emplace(std::move(file.relativePath),
                    ScanFileState{file.signature, file.handle.version, file.present, file.retry, file.captured,
                        file.pending, file.failedCurrent});
            if (page->size() < maxFilePlacementPage) return states;
        }
    }, [path = m_path, root, token](const std::vector<std::string> &paths)
        -> std::expected<ScanPipeline::FileReadList, QString> {
        auto reader = CoreStore::open(path);
        if (!reader) return std::unexpected(errorText(reader.error()));
        ScanPipeline::FileReadList reads;
        for (const auto &relative : paths) {
            auto file = reader->filePlacement((**token).root, relative);
            if (!file) return std::unexpected(errorText(file.error()));
            if (*file && (**file).present && (**file).pending)
                reads.push_back({{**token, relative, std::move((**file).handle), (**file).signature},
                    absolute(root, relative)});
        }
        return reads;
    });
}

void CoreScanStore::send(quint64 run, CoreCommand command, Reply reply)
{
    const quint64 token = ++m_nextRequestToken;
    auto delivered = [this, run, token, reply = std::move(reply)](CoreResult<CoreCommandOutcome> outcome) mutable {
        if (auto it = m_inFlight.find(run); it != m_inFlight.end()) {
            it->remove(token);
            if (it->isEmpty()) m_inFlight.erase(it);
        }
        reply(std::move(outcome));
    };
    if (!hasOwner()) {
        delivered(std::unexpected(CoreError{CoreErrorCode::Unopened, "Selected scanner owner is unavailable"}));
        return;
    }
    auto submitted = m_owner->submit(m_alive.token(), std::move(command), delivered);
    if (submitted) m_inFlight[run].insert(token, *submitted);
    else delivered(std::unexpected(submitted.error()));
}

void CoreScanStore::commitPlacements(quint64 run, const std::shared_ptr<std::optional<Token>> &token,
    const std::shared_ptr<EnumeratedRoot> &walkedRoot,
    std::string root, const std::shared_ptr<ScanDelivery> &delivery,
    ScanFileChanges changes, int remainingRetries)
{
    if (m_stopped || delivery->state().closed) { delivery->release(); return; }
    if (changes.empty()) { delivery->release(); return; }
    if (!token || !*token) {
        refuse(run, delivery, QStringLiteral("File scan token is unavailable"));
        return;
    }
    const auto expectedRoot = walkedRoot ? walkedRoot->get() : std::nullopt;
    if (!expectedRoot) {
        refuse(run, delivery, QStringLiteral("Enumerated root identity is unavailable"));
        return;
    }
    const auto check = verifyEnumeratedRoot(root, *expectedRoot);
    if (check.status != RootCheckStatus::Matched) {
        m_rootChanged = true;
        m_rootChangeUnavailable = check.status == RootCheckStatus::Unavailable;
        refuse(run, delivery, QStringLiteral("Source directory changed during enumeration"));
        return;
    }
    QStringList missing, present;
    qsizetype seen = 0;
    for (const auto &change : changes) {
        if (change.signature) ++seen;
        if (change.signature && !change.expectedVersion) continue;
        const auto path = absolute(root, change.relativePath);
        const auto display = QString::fromStdString(path);
        if (display.toStdString() == path)
            (change.signature ? present : missing).push_back(display);
    }
    ScanFileChanges sentChanges = remainingRetries > 0 ? changes : ScanFileChanges{};
    send(run, {commandId(), UpdateFilePlacements{**token, std::move(changes), expectedRoot}, {}},
        [this, run, token, walkedRoot, expectedRoot, root = std::move(root), delivery, seen,
         missing = std::move(missing), present = std::move(present),
         sentChanges = std::move(sentChanges), remainingRetries](auto outcome) mutable {
            if (outcome) {
                refreshPendingCount();
                if (seen) placeholdersCommitted(run, seen);
                if (!missing.isEmpty()) missingCommitted(missing);
                if (!present.isEmpty()) presentCommitted(present);
                delivery->release();
                return;
            }
            if (m_stopped || delivery->state().closed) {
                delivery->release();
                return;
            }
            if (outcome.error().code == CoreErrorCode::StaleRevision
                && outcome.error().detail == "Source directory changed during enumeration") {
                m_rootChanged = true;
                const auto rootCheck = verifyEnumeratedRoot(root, *expectedRoot);
                m_rootChangeUnavailable = rootCheck.status == RootCheckStatus::Unavailable;
                refuse(run, delivery, QStringLiteral("Source directory changed during enumeration"));
                return;
            }
            if (outcome.error().code == CoreErrorCode::StaleRevision && remainingRetries > 0 && expectedRoot) {
                if (auto reader = CoreStore::open(m_path)) {
                    const auto liveRoot = reader->fileRoot(root);
                    if (liveRoot && *liveRoot && **liveRoot == **token) {
                        const auto beforeCheck = verifyEnumeratedRoot(root, *expectedRoot);
                        if (beforeCheck.status != RootCheckStatus::Matched) {
                            m_rootChanged = true;
                            m_rootChangeUnavailable = beforeCheck.status == RootCheckStatus::Unavailable;
                            refuse(run, delivery, QStringLiteral("Source directory changed during enumeration"));
                            return;
                        }
                        ScanFileChanges revalidated;
                        revalidated.reserve(sentChanges.size());
                        std::vector<std::pair<std::string, std::optional<ScanFileChange>>> pendingRevalidated;
                        pendingRevalidated.reserve(sentChanges.size());
                        bool anyChanged = false;
                        bool ok = true;
                        for (auto &change : sentChanges) {
                            auto current = reader->filePlacement((**token).root, change.relativePath);
                            if (!current) {
                                ok = false;
                                break;
                            }
                            const bool versionChanged = current->has_value() != change.expectedVersion.has_value()
                                || (*current && (**current).handle.version != *change.expectedVersion);
                            if (!versionChanged) {
                                revalidated.push_back(std::move(change));
                                continue;
                            }
                            anyChanged = true;
                            change.expectedVersion = *current
                                ? std::optional((**current).handle.version) : std::nullopt;
                            int statErr = 0;
                            const auto entryFd = openWithinBorrowed(
                                beforeCheck.fd.get(), change.relativePath, O_PATH | O_NOFOLLOW | O_CLOEXEC, &statErr);
                            struct stat info {};
                            bool drop = false;
                            if (entryFd && fstat(entryFd.get(), &info) == 0) {
                                if (const auto witness = scanReadWitness(info)) {
                                    change.signature = witness->signature;
                                } else if (*current && (**current).present) {
                                    change.signature = std::nullopt;
                                    change.reread = false;
                                } else {
                                    drop = true;
                                }
                            } else if (!entryFd && (statErr == ENOENT || statErr == ENOTDIR || statErr == ELOOP)) {
                                if (*current && (**current).present) {
                                    change.signature = std::nullopt;
                                    change.reread = false;
                                } else {
                                    drop = true;
                                }
                            } else {
                                ok = false;
                                break;
                            }
                            pendingRevalidated.emplace_back(
                                change.relativePath, drop ? std::nullopt : std::optional(change));
                            if (!drop)
                                revalidated.push_back(std::move(change));
                        }
                        const auto afterCheck = verifyEnumeratedRoot(root, *expectedRoot);
                        if (afterCheck.status != RootCheckStatus::Matched) {
                            m_rootChanged = true;
                            m_rootChangeUnavailable = afterCheck.status == RootCheckStatus::Unavailable;
                            refuse(run, delivery, QStringLiteral("Source directory changed during enumeration"));
                            return;
                        }
                        if (ok && anyChanged) {
                            for (auto &[rel, updated] : pendingRevalidated)
                                m_revalidatedChanges[std::move(rel)] = std::move(updated);
                            commitPlacements(run, token, walkedRoot, std::move(root), delivery,
                                std::move(revalidated), remainingRetries - 1);
                            return;
                        }
                    }
                }
            }
            refuse(run, delivery, errorText(outcome.error()));
        });
}

void CoreScanStore::admit(quint64 run, const std::shared_ptr<ScanDelivery> &delivery, PendingFileRead file,
    std::optional<ScanReadWitness> witness, std::shared_ptr<const Track> track,
    std::shared_ptr<const binding::FileContentProof> content,
    std::optional<binding::RootIdentity> rootIdentity)
{
    if (delivery->state().closed) { delivery->release(); return; }
    if (!witness) { defer(run, delivery, std::move(file.target)); return; }
    CoreCommand command{commandId(), CompleteFileCapture{file.target, *witness,
        muzaiten::scanner::fileTagCaptureFromTrack(*track), std::move(content), rootIdentity}, {}};
    send(run, std::move(command),
        [this, run, delivery, file = std::move(file), track = std::move(track)](auto outcome) {
            if (outcome) {
                ++m_counts[run].committed;
                if (m_pendingCountKnown && m_pendingCount > 0) --m_pendingCount;
                auto &batch = m_bufferedTracks[run];
                batch.push_back(*track);
                if (batch.size() >= 32) {
                    flushCommittedTracks(run);
                } else {
                    scheduleTracksFlush();
                }
                delivery->release();
                return;
            }
            if (outcome.error().code == CoreErrorCode::StaleRevision
                || outcome.error().code == CoreErrorCode::ResourceRefused
                || outcome.error().code == CoreErrorCode::Rejected) {
                defer(run, delivery, std::move(file.target));
                return;
            }
            refuse(run, delivery, errorText(outcome.error()));
        });
}

void CoreScanStore::defer(quint64 run, const std::shared_ptr<ScanDelivery> &delivery, FileCaptureTarget target)
{
    if (delivery->state().closed) { delivery->release(); return; }
    send(run, {commandId(), DeferFileCapture{std::move(target)}, {}}, [this, run, delivery](auto outcome) {
        if (!outcome && outcome.error().code != CoreErrorCode::StaleRevision) {
            refuse(run, delivery, errorText(outcome.error()));
            return;
        }
        if (outcome) {
            ++m_counts[run].deferred;
            if (m_pendingCountKnown && m_pendingCount > 0) --m_pendingCount;
        }
        delivery->release();
    });
}

void CoreScanStore::refuse(quint64 run, const std::shared_ptr<ScanDelivery> &delivery, QString error)
{
    if (!delivery->state().closed) {
        failed(run, std::move(error));
        delivery->close(true);
    }
    delivery->release();
}

void CoreScanStore::stampRoot(const Run &run, QString error, ScanRootAvailability availability)
{
    flushCommittedTracks(run.id);
    if (!m_activeRoot || !*m_activeRoot) return;
    if (m_rootChanged) {
        if (error.isEmpty())
            error = QStringLiteral("Source directory changed during enumeration");
        availability = m_rootChangeUnavailable ? ScanRootAvailability::Unavailable : ScanRootAvailability::Unobserved;
    } else if (error.isEmpty() && availability == ScanRootAvailability::Available) {
        const auto expected = m_enumeratedRoot ? m_enumeratedRoot->get() : std::nullopt;
        const auto expectedRoot = expected ? expected
            : (m_walk && m_walk->scan() == **m_activeRoot ? std::optional(m_walk->identity()) : std::nullopt);
        if (expectedRoot) {
            const auto check = verifyEnumeratedRoot(run.rootPath.toUtf8().toStdString(), *expectedRoot);
            if (check.status != RootCheckStatus::Matched) {
                error = QStringLiteral("Source directory changed during enumeration");
                availability = check.status == RootCheckStatus::Unavailable
                    ? ScanRootAvailability::Unavailable : ScanRootAvailability::Unobserved;
                failed(run.id, error);
            }
        }
    }
    const auto complete = error.isEmpty() && m_walk && m_walk->scan() == **m_activeRoot;
    if (complete && !m_revalidatedChanges.empty()) {
        auto &observed = m_walk->observed;
        for (auto it = observed.begin(); it != observed.end(); ) {
            const auto updated = m_revalidatedChanges.find(it->relativePath);
            if (updated == m_revalidatedChanges.end()) {
                ++it;
                continue;
            }
            if (!updated->second) {
                it = observed.erase(it);
                continue;
            }
            it->expectedVersion = updated->second->expectedVersion;
            it->signature = updated->second->signature;
            it->reread = updated->second->reread;
            ++it;
        }
    }
    m_revalidatedChanges.clear();
    m_rootChanged = false;
    m_rootChangeUnavailable = false;
    m_enumeratedRoot.reset();
    FinishFileScan finished{**m_activeRoot, error.isEmpty(), availability,
        complete ? std::make_shared<const binding::PlacementWalk>(*m_walk) : nullptr};
    send(run.id, {commandId(), std::move(finished), {}}, [this, id = run.id, availability](auto outcome) {
        if (!outcome) failed(id, errorText(outcome.error()));
        else if (availability == ScanRootAvailability::Available && m_onRootAvailable)
            m_onRootAvailable();
    });
}

bool CoreScanStore::enabled(const QString &rule) const
{
    return m_configuration.setting(QStringLiteral("core.binding.") + rule, QStringLiteral("true")) == QStringLiteral("true");
}

void CoreScanStore::reconcileEvidence()
{
    if (m_reconcileQueued || m_bindingInFlight || m_inFlight.contains(0) || !m_evidenceChanged || m_stopped) return;
    m_reconcileQueued = true;
    muzaiten::native::postGuarded(*m_loop, aliveToken(), [this] {
        m_reconcileQueued = false;
        if (m_stopped || !m_evidenceChanged) return;
        m_evidenceChanged = false;
        settleBindings(0, true, [this] { reconcileEvidence(); });
    });
}

void CoreScanStore::settleBindings(quint64 run, bool completed, std::function<void()> done)
{
    if (!completed || !hasOwner() || m_stopped) {
        if (done) done();
        return;
    }
    if (m_bindingInFlight) {
        m_bindingPending = true;
        if (run != 0) m_pendingBindingRun = run;
        if (done) m_bindingWaiters.push_back(std::move(done));
        return;
    }
    m_bindingInFlight = true;
    settleBindingsAtCut(run, /*remainingRetries=*/8, std::move(done));
}

void CoreScanStore::finishBindingPass(bool emitNotices, bool hadError, QString errorMsg,
                                      bool changeLimited, bool pending, std::function<void()> done)
{
    if (m_bindingPending && !m_stopped && hasOwner()) {
        const quint64 nextRun = std::exchange(m_pendingBindingRun, 0);
        m_bindingPending = false;
        if (done) m_bindingWaiters.push_back(std::move(done));
        settleBindingsAtCut(nextRun, /*remainingRetries=*/8, {});
        return;
    }
    m_bindingInFlight = false;
    auto waiters = std::exchange(m_bindingWaiters, {});
    const auto life = aliveToken();
    if (done) done();
    for (auto &waiter : waiters) {
        if (waiter) waiter();
    }
    if (!life.alive()) return;
    if (emitNotices) {
        if (hadError) bindingNotice(QStringLiteral("File binding decisions pending: %1").arg(errorMsg));
        else if (changeLimited) bindingNotice(QStringLiteral("File binding change limit exceeded"));
        else if (pending) bindingNotice(QStringLiteral("Some file binding decisions are pending"));
    }
    if (m_evidenceChanged && !m_stopped) reconcileEvidence();
}

void CoreScanStore::settleBindingsAtCut(quint64 run, int remainingRetries, std::function<void()> done)
{
    if (!hasOwner() || m_stopped) {
        finishBindingPass(false, false, {}, false, false, std::move(done));
        return;
    }
    const auto reader = CoreStore::open(m_path);
    if (!reader) {
        finishBindingPass(false, false, {}, false, false, std::move(done));
        return;
    }
    const auto installation = reader->installation();
    const auto stamp = reader->committedWriteStamp();
    if (!installation || !stamp) {
        finishBindingPass(false, false, {}, false, false, std::move(done));
        return;
    }
    std::vector<std::string> roots;
    for (const auto &root : enabledRoots())
        roots.push_back(root.path.toUtf8().toStdString());
    if (m_walk) roots.push_back(m_walk->root());
    std::ranges::sort(roots);
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    // Move and restore require the complete selection. Other policies
    // derive their scope from the installed captures.
    if (roots.size() > maxBindingRoots) roots.clear();
    const auto limit = m_configuration.setting(QStringLiteral("core.binding.changeLimit"), QStringLiteral("64")).toULongLong();
    ApplyFileBindings requested{installation->localGeneration, *stamp, run, std::move(roots),
        enabled(QStringLiteral("file-tag-identifiers/1")), enabled(QStringLiteral("recording-mbid-bucket/1")),
        enabled(QStringLiteral("local-move/1")), enabled(QStringLiteral("restored-binding/1")),
        std::min<std::size_t>(limit, maxBindingRunChanges), std::nullopt,
        enabled(QStringLiteral("local-content-match/1"))};
    const auto needed = reader->fileBindingWorkReady(requested);
    if (!needed || !*needed) {
        finishBindingPass(false, false, {}, false, false, std::move(done));
        return;
    }
    send(run, {commandId(), std::move(requested), installation->frontier},
        [this, run, remainingRetries, done = std::move(done)](auto outcome) mutable {
            if (!outcome && !m_stopped && remainingRetries > 0
                && (outcome.error().code == CoreErrorCode::StaleRevision
                    || outcome.error().code == CoreErrorCode::Busy)) {
                const int attempt = std::max(0, 8 - remainingRetries);
                const int delayMs = std::min(400, 150 + attempt * 50);
                const auto guard = aliveToken();
                auto sharedDone = std::make_shared<std::function<void()>>(std::move(done));
                m_loop->scheduleAfter(std::chrono::milliseconds(delayMs),
                    [this, guard, run, nextRetries = remainingRetries - 1, sharedDone]() mutable {
                        if (!guard.alive()) return;
                        settleBindingsAtCut(run, nextRetries, std::move(*sharedDone));
                    });
                return;
            }
            if (outcome && outcome->bindings && outcome->bindings->moreWork && !m_stopped) {
                settleBindingsAtCut(run, /*remainingRetries=*/8, std::move(done));
                return;
            }
            const bool hadError = !outcome;
            const QString errMsg = hadError ? errorText(outcome.error()) : QString{};
            const bool changeLimited = outcome && outcome->bindings && outcome->bindings->changeLimited;
            const bool pending = outcome && outcome->bindings && outcome->bindings->pending;
            finishBindingPass(true, hadError, errMsg, changeLimited, pending, std::move(done));
        });
}

void CoreScanStore::whenCommitted(std::function<void()> done)
{
    if (hasOwner()) {
        m_owner->flush(m_alive.token(), [this, done = std::move(done)](bool) mutable {
            flushCommittedTracks();
            refreshPendingCount();
            if (done) done();
        });
    } else {
        flushCommittedTracks();
        refreshPendingCount();
        if (done) done();
    }
}

void CoreScanStore::shutdown()
{
    m_stopped = true;
    m_bindingPending = false;
    m_tracksFlushTimer.stop();
    m_bufferedTracks.clear();
    stopped();
}

void CoreScanStore::submitPlaceholders(const Run &run, QVector<Track>, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, QStringLiteral("Legacy scan submission to Core"));
}
void CoreScanStore::submitTracks(const Run &run, QVector<Track>, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, QStringLiteral("Legacy scan submission to Core"));
}
void CoreScanStore::submitMissing(const Run &run, QStringList, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, QStringLiteral("Legacy scan submission to Core"));
}
void CoreScanStore::submitPresent(const Run &run, QStringList, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, QStringLiteral("Legacy scan submission to Core"));
}
