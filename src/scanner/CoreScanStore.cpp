#include "scanner/CoreScanStore.h"

#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "domain/binding/FileContentProof.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Log.h"
#include "native/Utf8.h"
#include "scanner/FileTagCapture.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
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

// Files that stay pending because they could not be opened. The metadata fill
// passes over them until the next directory scan, so that it can finish.
struct CoreScanStore::UnreadFiles {
    std::mutex mutex;
    // Root identities seen by this process's walks, to recognize a drive that
    // is gone from a mount point that is still there.
    std::unordered_map<std::string, binding::RootIdentity> walked;
    std::unordered_set<std::string> files;
    std::unordered_set<std::int64_t> roots;
    // Every pending file of the root up to this path is unread.
    std::unordered_map<std::int64_t, std::string> passed;

    bool holds(const PendingFileRead &file) const
    {
        return roots.contains(file.target.scan.root) || files.contains(file.target.handle.file);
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

std::string rootOf(const PendingFileRead &file)
{
    const auto length = file.absolutePath.size() - file.target.relativePath.size();
    return file.absolutePath.substr(0, std::max<std::size_t>(1, length - 1));
}

std::string commandId()
{
    return muzaiten::native::randomUuidV4();
}

std::string errorText(const CoreError &error)
{
    return error.detail;
}

std::string absolute(const std::string &root, std::string_view relative)
{
    return root + (root == "/" ? "" : "/") + std::string(relative);
}

std::uint64_t parseUint64(std::string_view text)
{
    std::uint64_t value = 0;
    const auto trimmed = muzaiten::native::trim(text);
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    return (ec == std::errc() && ptr == trimmed.data() + trimmed.size()) ? value : 0;
}

}

CoreScanStore::CoreScanStore(CorePath path, Database &configuration)
    : m_path(std::move(path))
    , m_configuration(configuration)
    , m_unread(std::make_shared<UnreadFiles>())
    , m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_tracksFlushTimer(*m_loop)
    , m_heldTimer(*m_loop)
{
    m_tracksFlushTimer.setSingleShot(true);
    m_tracksFlushTimer.setInterval(100);
    m_tracksFlushTimer.onTimeout([this] { flushCommittedTracks(); });
    m_heldTimer.setSingleShot(true);
    m_heldTimer.setInterval(10);
    m_heldTimer.onTimeout([this] { retryHeld(); });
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
std::int64_t CoreScanStore::committedCaptures(std::uint64_t run) const
{
    const auto it = m_counts.find(run);
    return it != m_counts.end() ? it->second.committed : 0;
}
std::int64_t CoreScanStore::deferredCaptures(std::uint64_t run) const
{
    const auto it = m_counts.find(run);
    return it != m_counts.end() ? it->second.deferred : 0;
}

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

void CoreScanStore::clearPendingFill(std::function<void(bool ok, std::string error)> done)
{
    if (!hasOwner() || m_stopped) {
        if (done) done(false, "Selected scanner owner is unavailable");
        return;
    }
    m_pendingCountKnown = false;
    clearPendingPage(++m_discard, std::move(done));
}

void CoreScanStore::clearPendingPage(std::uint64_t discard, std::function<void(bool ok, std::string error)> done)
{
    auto submitted = m_owner->submit(m_alive.token(), {commandId(), ClearPendingFileCaptures{}, {}},
        [this, discard, done](CoreResult<CoreCommandOutcome> outcome) {
            if (!outcome) {
                if (done) done(false, errorText(outcome.error()));
                return;
            }
            if (outcome->changed) {
                if (discard != m_discard) {
                    if (done) done(true, {});
                } else if (!hasOwner() || m_stopped) {
                    if (done) done(false, "Selected scanner owner is unavailable");
                } else {
                    clearPendingPage(discard, done);
                }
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

void CoreScanStore::flushCommittedTracks(std::optional<std::uint64_t> onlyRun)
{
    if (onlyRun) {
        auto it = m_bufferedTracks.find(*onlyRun);
        if (it != m_bufferedTracks.end()) {
            auto batch = std::move(it->second);
            m_bufferedTracks.erase(it);
            if (!batch.empty()) tracksCommitted(*onlyRun, std::move(batch));
        }
        if (m_bufferedTracks.empty()) m_tracksFlushTimer.stop();
        return;
    }
    m_tracksFlushTimer.stop();
    if (m_bufferedTracks.empty()) return;
    auto pending = std::exchange(m_bufferedTracks, {});
    for (auto &[runId, tracks] : pending) {
        if (!tracks.empty()) {
            tracksCommitted(runId, std::move(tracks));
        }
    }
}

void CoreScanStore::cancelRun(std::uint64_t run)
{
    if (const auto it = m_inFlight.find(run); it != m_inFlight.end()) {
        std::vector<Request> requests;
        requests.reserve(it->second.size());
        for (const auto &[token, req] : it->second) {
            requests.push_back(req);
        }
        for (const auto &request : requests) {
            request.cancel();
        }
    }
    dropHeld(run);
    flushCommittedTracks(run);
}

std::vector<ScanRoot> CoreScanStore::enabledRoots() const { return m_configuration.enabledScanRoots(); }

std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> CoreScanStore::fingerprints(
    const std::string &) const
{
    return std::unexpected("Core scans use native file placements");
}

void CoreScanStore::configurePipeline(ScanPipeline *pipeline, const Run &run,
    const std::shared_ptr<ScanDelivery> &delivery)
{
    if (run.kind == Kind::Directory) {
        ++m_discard;
        // A new scan looks at the unread files again. A canceled fill keeps the
        // list it started with, so what it still finds does not end up here.
        auto fresh = std::make_shared<UnreadFiles>();
        {
            const std::lock_guard lock(m_unread->mutex);
            fresh->walked = m_unread->walked;
        }
        m_unread = std::move(fresh);
    }
    auto &previous = run.kind == Kind::Directory ? m_previousScan : m_previousFill;
    m_counts.erase(std::exchange(previous, run.id));
    m_counts[run.id] = CaptureCounts{};
    if (enabled("local-move/1") || enabled("restored-binding/1")
        || enabled("local-content-match/1"))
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

    pipeline->fileUnread.connect(guard, [this, loop, guard, id = run.id, unread = m_unread](const PendingFileRead &file) {
        {
            const auto rootPath = rootOf(file);
            // Opening the folder can block on a stalled drive, and the event loop takes this lock.
            const auto live = binding::FileContentProof::observeRoot(rootPath);
            const std::lock_guard lock(unread->mutex);
            unread->files.insert(file.target.handle.file);
            const auto walked = unread->walked.find(rootPath);
            if (!live || (walked != unread->walked.end() && *live != walked->second))
                unread->roots.insert(file.target.scan.root);
        }
        muzaiten::native::postGuarded(*loop, guard, [this, id] { ++m_counts[id].deferred; });
    });

    if (run.kind == Kind::MetadataFill) {
        std::vector<std::string> roots;
        for (const auto &root : enabledRoots()) roots.push_back(root.path);
        pipeline->selectFileFill([path = m_path, priority = run.priorityDirectory, unread = m_unread, roots = std::move(roots)]
            (const std::vector<std::string> &paths) -> std::expected<ScanPipeline::FileReadList, std::string> {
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
            // The store is read without the lock, which the event loop takes too.
            const auto select = [&](std::string_view directory, unsigned limit) {
                auto selected = reader->pendingFileReads(directory, limit);
                const std::lock_guard lock(unread->mutex);
                if (selected) std::erase_if(*selected, [&](const auto &file) { return unread->holds(file); });
                return selected;
            };
            if (!priority.empty()) {
                auto selected = select(priority, 256);
                if (!selected) return std::unexpected(errorText(selected.error()));
                if (!selected->empty()) return std::move(*selected);
            }
            auto selected = select({}, 512);
            if (!selected) return std::unexpected(errorText(selected.error()));
            {
                const std::lock_guard lock(unread->mutex);
                if (!selected->empty() || (unread->files.empty() && unread->roots.empty())) return std::move(*selected);
            }
            // The first page holds unread files only. Look behind them.
            for (const auto &root : roots) {
                const auto scan = reader->fileRoot(root);
                if (!scan) return std::unexpected(errorText(scan.error()));
                if (!*scan) continue;
                std::string passed;
                {
                    const std::lock_guard lock(unread->mutex);
                    if (unread->roots.contains((**scan).root)) continue;
                    passed = unread->passed[(**scan).root];
                }
                for (;;) {
                    auto page = reader->filePlacements((**scan).root, passed, maxFilePlacementPage, FilePlacementFilter::Pending);
                    if (!page) return std::unexpected(errorText(page.error()));
                    if (page->empty()) break;
                    const std::lock_guard lock(unread->mutex);
                    for (auto &file : *page) {
                        if (unread->files.contains(file.handle.file)) continue;
                        const auto absolutePath = absolute(root, file.relativePath);
                        selected->push_back({{**scan, file.relativePath, file.handle, file.signature}, absolutePath});
                    }
                    if (!selected->empty()) return std::move(*selected);
                    unread->passed[(**scan).root] = passed = page->back().relativePath;
                }
            }
            return std::move(*selected);
        });
        return;
    }

    const auto &root = run.rootPath;
    const auto token = m_activeRoot = std::make_shared<std::optional<Token>>();
    const auto walkedRoot = m_enumeratedRoot = std::make_shared<EnumeratedRoot>();
    m_walk.reset();
    m_revalidatedChanges.clear();
    m_rootChanged = false;
    m_rootChangeUnavailable = false;
    pipeline->selectPlacementObserver([this, loop, guard, token, walkedRoot, unread = m_unread, root]() -> std::optional<ScanPipeline::Options::ObservePlacements> {
        if (!*token) return {};
        return ScanPipeline::Options::ObservePlacements{
            **token,
            [this, loop, guard](binding::PlacementWalk walk) {
                muzaiten::native::postGuarded(*loop, guard, [this, walk = std::move(walk)]() mutable {
                    m_walk = std::move(walk);
                });
            },
            [walkedRoot, unread, root](binding::RootIdentity identity) {
                walkedRoot->set(identity);
                const std::lock_guard lock(unread->mutex);
                unread->walked.insert_or_assign(root, identity);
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
    pipeline->selectFilePlacements([path = m_path, token]() -> std::expected<ScanPipeline::PlacementMap, std::string> {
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
        -> std::expected<ScanPipeline::FileReadList, std::string> {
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

void CoreScanStore::send(std::uint64_t run, CoreCommand command, Reply reply)
{
    Held next{run, std::move(command), std::move(reply), {}};
    // The writer applies commands in the order they were sent.
    if (m_held.empty() && admitted(next)) return;
    m_held.push_back(std::move(next));
    if (!m_heldTimer.isActive()) m_heldTimer.start();
}

// False when the writer's queue is full. The command can then be sent again.
bool CoreScanStore::admitted(Held &held)
{
    const std::uint64_t token = ++m_nextRequestToken;
    auto delivered = [this, run = held.run, token, reply = held.reply](CoreResult<CoreCommandOutcome> outcome) mutable {
        if (auto it = m_inFlight.find(run); it != m_inFlight.end()) {
            it->second.erase(token);
            if (it->second.empty()) m_inFlight.erase(it);
        }
        reply(std::move(outcome));
    };
    if (!hasOwner()) {
        delivered(std::unexpected(CoreError{CoreErrorCode::Unopened, "Selected scanner owner is unavailable"}));
        return true;
    }
    auto submitted = m_owner->submit(m_alive.token(), held.command, delivered);
    if (submitted) m_inFlight[held.run].emplace(token, *submitted);
    else if (submitted.error().code == CoreErrorCode::Busy) return false;
    else delivered(std::unexpected(submitted.error()));
    return true;
}

void CoreScanStore::retryHeld()
{
    while (!m_held.empty()) {
        auto next = std::move(m_held.front());
        m_held.pop_front();
        if (next.barrier) {
            flushOwner(std::move(next.barrier));
        } else if (!admitted(next)) {
            m_held.push_front(std::move(next));
            m_heldTimer.start();
            return;
        }
    }
}

void CoreScanStore::dropHeld(std::optional<std::uint64_t> onlyRun)
{
    auto held = std::exchange(m_held, {});
    std::vector<Held> dropped;
    for (auto &next : held) {
        if (!onlyRun || (!next.barrier && next.run == *onlyRun)) dropped.push_back(std::move(next));
        else m_held.push_back(std::move(next));
    }
    for (auto &next : dropped) {
        if (next.barrier) next.barrier();
        else next.reply(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Scan command canceled"}));
    }
}

void CoreScanStore::commitPlacements(std::uint64_t run, const std::shared_ptr<std::optional<Token>> &token,
    const std::shared_ptr<EnumeratedRoot> &walkedRoot,
    std::string root, const std::shared_ptr<ScanDelivery> &delivery,
    ScanFileChanges changes, int remainingRetries)
{
    if (m_stopped || delivery->state().closed) { delivery->release(); return; }
    if (changes.empty()) { delivery->release(); return; }
    if (!token || !*token) {
        refuse(run, delivery, "File scan token is unavailable");
        return;
    }
    const auto expectedRoot = walkedRoot ? walkedRoot->get() : std::nullopt;
    if (!expectedRoot) {
        refuse(run, delivery, "Enumerated root identity is unavailable");
        return;
    }
    const auto check = verifyEnumeratedRoot(root, *expectedRoot);
    if (check.status != RootCheckStatus::Matched) {
        m_rootChanged = true;
        m_rootChangeUnavailable = check.status == RootCheckStatus::Unavailable;
        refuse(run, delivery, "Source directory changed during enumeration");
        return;
    }
    std::vector<std::string> missing, present;
    std::size_t seen = 0;
    for (const auto &change : changes) {
        if (change.signature) ++seen;
        if (change.signature && !change.expectedVersion) continue;
        const auto path = absolute(root, change.relativePath);
        if (muzaiten::native::isValidUtf8(path))
            (change.signature ? present : missing).push_back(path);
    }
    ScanFileChanges sentChanges = remainingRetries > 0 ? changes : ScanFileChanges{};
    send(run, {commandId(), UpdateFilePlacements{**token, std::move(changes), expectedRoot}, {}},
        [this, run, token, walkedRoot, expectedRoot, root = std::move(root), delivery, seen,
         missing = std::move(missing), present = std::move(present),
         sentChanges = std::move(sentChanges), remainingRetries](auto outcome) mutable {
            if (outcome) {
                refreshPendingCount();
                if (seen) placeholdersCommitted(run, seen);
                if (!missing.empty()) missingCommitted(missing);
                if (!present.empty()) presentCommitted(present);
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
                refuse(run, delivery, "Source directory changed during enumeration");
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
                            refuse(run, delivery, "Source directory changed during enumeration");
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
                            refuse(run, delivery, "Source directory changed during enumeration");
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

void CoreScanStore::admit(std::uint64_t run, const std::shared_ptr<ScanDelivery> &delivery, PendingFileRead file,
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
            if (outcome.error().code == CoreErrorCode::StaleRevision && !delivery->state().closed) {
                // The song was read, but it changed or its drive went away before
                // it was saved. It stays pending for the next directory scan.
                {
                    const std::lock_guard lock(m_unread->mutex);
                    m_unread->files.insert(file.target.handle.file);
                }
                ++m_counts[run].deferred;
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

void CoreScanStore::defer(std::uint64_t run, const std::shared_ptr<ScanDelivery> &delivery, FileCaptureTarget target)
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

void CoreScanStore::refuse(std::uint64_t run, const std::shared_ptr<ScanDelivery> &delivery, std::string error)
{
    if (!delivery->state().closed) {
        failed(run, std::move(error));
        delivery->close(true);
    }
    delivery->release();
}

// What "Source directories" says about this folder.
void CoreScanStore::recordLastScan(int folder, const std::string &error)
{
    if (folder > 0 && !m_configuration.setScanRootLastScanned(folder, error))
        muzaiten::native::logWarnf("The last scan of a source directory was not recorded: %s",
                                   m_configuration.lastError().c_str());
}

void CoreScanStore::stampRoot(const Run &run, std::string error, ScanRootAvailability availability)
{
    flushCommittedTracks(run.id);
    if (!m_activeRoot || !*m_activeRoot) {
        recordLastScan(run.rootId, error);
        return;
    }
    if (m_rootChanged) {
        if (error.empty())
            error = "Source directory changed during enumeration";
        availability = m_rootChangeUnavailable ? ScanRootAvailability::Unavailable : ScanRootAvailability::Unobserved;
    } else if (error.empty() && availability == ScanRootAvailability::Available) {
        const auto expected = m_enumeratedRoot ? m_enumeratedRoot->get() : std::nullopt;
        const auto expectedRoot = expected ? expected
            : (m_walk && m_walk->scan() == **m_activeRoot ? std::optional(m_walk->identity()) : std::nullopt);
        if (expectedRoot) {
            const auto check = verifyEnumeratedRoot(run.rootPath, *expectedRoot);
            if (check.status != RootCheckStatus::Matched) {
                error = "Source directory changed during enumeration";
                availability = check.status == RootCheckStatus::Unavailable
                    ? ScanRootAvailability::Unavailable : ScanRootAvailability::Unobserved;
                failed(run.id, error);
            }
        }
    }
    const auto complete = error.empty() && m_walk && m_walk->scan() == **m_activeRoot;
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
    FinishFileScan finished{**m_activeRoot, error.empty(), availability,
        complete ? std::make_shared<const binding::PlacementWalk>(*m_walk) : nullptr};
    send(run.id, {commandId(), std::move(finished), {}}, [this, id = run.id, folder = run.rootId, availability, error](auto outcome) {
        const auto refusal = outcome ? std::string{} : errorText(outcome.error());
        recordLastScan(folder, refusal.empty() ? error : refusal);
        if (!outcome) failed(id, refusal);
        else if (availability == ScanRootAvailability::Available && m_onRootAvailable)
            m_onRootAvailable();
    });
}

bool CoreScanStore::enabled(std::string_view rule) const
{
    std::string key("core.binding.");
    key.append(rule);
    return m_configuration.setting(key, "true") == "true";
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

void CoreScanStore::settleBindings(std::uint64_t run, bool completed, std::function<void()> done)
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

void CoreScanStore::finishBindingPass(bool emitNotices, bool hadError, std::string errorMsg,
                                      bool changeLimited, bool pending, std::function<void()> done)
{
    if (m_bindingPending && !m_stopped && hasOwner()) {
        const std::uint64_t nextRun = std::exchange(m_pendingBindingRun, 0);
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
        if (hadError) bindingNotice("File binding decisions pending: " + errorMsg);
        else if (changeLimited) bindingNotice("File binding change limit exceeded");
        else if (pending) bindingNotice("Some file binding decisions are pending");
    }
    if (m_evidenceChanged && !m_stopped) reconcileEvidence();
}

void CoreScanStore::settleBindingsAtCut(std::uint64_t run, int remainingRetries, std::function<void()> done)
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
        roots.push_back(root.path);
    if (m_walk) roots.push_back(m_walk->root());
    std::ranges::sort(roots);
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    // Move and restore require the complete selection. Other policies
    // derive their scope from the installed captures.
    if (roots.size() > maxBindingRoots) roots.clear();
    const auto limit = parseUint64(m_configuration.setting("core.binding.changeLimit", "64"));
    ApplyFileBindings requested{installation->localGeneration, *stamp, run, std::move(roots),
        enabled("file-tag-identifiers/1"), enabled("recording-mbid-bucket/1"),
        enabled("local-move/1"), enabled("restored-binding/1"),
        std::min<std::size_t>(limit, maxBindingRunChanges), std::nullopt,
        enabled("local-content-match/1")};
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
            const std::string errMsg = hadError ? errorText(outcome.error()) : std::string{};
            const bool changeLimited = outcome && outcome->bindings && outcome->bindings->changeLimited;
            const bool pending = outcome && outcome->bindings && outcome->bindings->pending;
            finishBindingPass(true, hadError, errMsg, changeLimited, pending, std::move(done));
        });
}

void CoreScanStore::whenCommitted(std::function<void()> done)
{
    if (m_held.empty()) flushOwner(std::move(done));
    else m_held.push_back({0, {}, {}, done ? std::move(done) : [] {}});
}

void CoreScanStore::flushOwner(std::function<void()> done)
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
    m_heldTimer.stop();
    m_bufferedTracks.clear();
    dropHeld();
    stopped();
}

void CoreScanStore::submitPlaceholders(const Run &run, std::vector<Track>, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, "Legacy scan submission to Core");
}
void CoreScanStore::submitTracks(const Run &run, std::vector<Track>, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, "Legacy scan submission to Core");
}
void CoreScanStore::submitMissing(const Run &run, std::vector<std::string>, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, "Legacy scan submission to Core");
}
void CoreScanStore::submitPresent(const Run &run, std::vector<std::string>, std::shared_ptr<ScanDelivery> delivery)
{
    refuse(run.id, delivery, "Legacy scan submission to Core");
}
