#include "scanner/CoreScanStore.h"

#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"
#include "domain/binding/FileContentProof.h"

#include <QDir>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <sys/stat.h>

using namespace muzaiten::domain;

namespace {

std::string commandId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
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
    : m_path(std::move(path)), m_configuration(configuration)
{
}

void CoreScanStore::bind(DomainCoordinator &owner)
{
    m_owner = &owner;
    owner.observeBindingEvidence(this, [this] {
        m_evidenceChanged = true;
        reconcileEvidence();
    });
}
qint64 CoreScanStore::committedCaptures(quint64 run) const { return m_counts.value(run).committed; }
qint64 CoreScanStore::deferredCaptures(quint64 run) const { return m_counts.value(run).deferred; }

void CoreScanStore::cancelRun(quint64 run)
{
    const auto request = m_inFlight.constFind(run);
    if (request != m_inFlight.cend()) request->cancel();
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
    if (enabled(QStringLiteral("local-move/1")) || enabled(QStringLiteral("restored-binding/1")))
        pipeline->selectContentBudget(m_contentBudget);
    connect(pipeline, &ScanPipeline::fileReadReady, this,
        [this, id = run.id, delivery](PendingFileRead file, std::optional<ScanReadWitness> witness,
                                     std::shared_ptr<const Track> track,
                                     std::shared_ptr<const binding::FileContentProof> content) {
            QMetaObject::invokeMethod(this, [this, id, delivery, file = std::move(file), witness,
                track = std::move(track), content = std::move(content)]() mutable {
                admit(id, delivery, std::move(file), witness, std::move(track), std::move(content));
            }, Qt::QueuedConnection);
        }, Qt::DirectConnection);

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
    m_walk.reset();
    m_revalidatedChanges.clear();
    pipeline->selectPlacementObserver([this, token]() -> std::optional<ScanPipeline::Options::ObservePlacements> {
        if (!*token) return {};
        return ScanPipeline::Options::ObservePlacements{**token, [this](binding::PlacementWalk walk) {
            QMetaObject::invokeMethod(this, [this, walk = std::move(walk)]() mutable {
                m_walk = std::move(walk);
            }, Qt::QueuedConnection);
        }};
    });
    connect(pipeline, &ScanPipeline::fileScanStarted, this, [this, id = run.id, root, token, delivery] {
        QMetaObject::invokeMethod(this, [this, id, root, token, delivery] {
            if (delivery->state().closed) { delivery->release(); return; }
            send(id, {commandId(), BeginFileScan{root}, {}}, [this, id, token, delivery](auto outcome) {
                if (!outcome) { refuse(id, delivery, errorText(outcome.error())); return; }
                *token = std::move(outcome->fileScan);
                delivery->release();
            });
        }, Qt::QueuedConnection);
    }, Qt::DirectConnection);
    connect(pipeline, &ScanPipeline::filePlacementsReady, this, [this, id = run.id, token, root, delivery](ScanFileChanges changes) {
        QMetaObject::invokeMethod(this, [this, id, token, root, delivery, changes = std::move(changes)]() mutable {
            commitPlacements(id, token, std::move(root), delivery, std::move(changes), 3);
        }, Qt::QueuedConnection);
    }, Qt::DirectConnection);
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
                    ScanFileState{file.signature, file.handle.version, file.present, file.retry, file.captured, file.pending});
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
    auto delivered = [this, run, reply = std::move(reply)](CoreResult<CoreCommandOutcome> outcome) mutable {
        m_inFlight.remove(run);
        reply(std::move(outcome));
    };
    if (!m_owner) {
        delivered(std::unexpected(CoreError{CoreErrorCode::Unopened, "Selected scanner owner is unavailable"}));
        return;
    }
    auto submitted = m_owner->submit(this, std::move(command), delivered);
    if (submitted) m_inFlight.insert(run, *submitted);
    else delivered(std::unexpected(submitted.error()));
}

void CoreScanStore::commitPlacements(quint64 run, const std::shared_ptr<std::optional<Token>> &token,
    std::string root, const std::shared_ptr<ScanDelivery> &delivery,
    ScanFileChanges changes, int remainingRetries)
{
    if (m_stopped || delivery->state().closed) { delivery->release(); return; }
    if (changes.empty()) { delivery->release(); return; }
    if (!token || !*token) {
        refuse(run, delivery, QStringLiteral("File scan token is unavailable"));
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
    send(run, {commandId(), UpdateFilePlacements{**token, std::move(changes)}, {}},
        [this, run, token, root = std::move(root), delivery, seen,
         missing = std::move(missing), present = std::move(present),
         sentChanges = std::move(sentChanges), remainingRetries](auto outcome) mutable {
            if (outcome) {
                if (seen) emit placeholdersCommitted(run, seen);
                if (!missing.isEmpty()) emit missingCommitted(missing);
                if (!present.isEmpty()) emit presentCommitted(present);
                delivery->release();
                return;
            }
            if (m_stopped || delivery->state().closed) {
                delivery->release();
                return;
            }
            if (outcome.error().code == CoreErrorCode::StaleRevision && remainingRetries > 0) {
                if (auto reader = CoreStore::open(m_path)) {
                    const auto liveRoot = reader->fileRoot(root);
                    if (liveRoot && *liveRoot && **liveRoot == **token) {
                        ScanFileChanges revalidated;
                        revalidated.reserve(sentChanges.size());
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
                            const auto fullPath = absolute(root, change.relativePath);
                            struct stat info {};
                            const int rc = lstat(fullPath.c_str(), &info);
                            bool drop = false;
                            if (rc == 0) {
                                if (const auto witness = scanReadWitness(info)) {
                                    change.signature = witness->signature;
                                } else if (*current && (**current).present) {
                                    change.signature = std::nullopt;
                                    change.reread = false;
                                } else {
                                    drop = true;
                                }
                            } else if (errno == ENOENT || errno == ENOTDIR) {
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
                            m_revalidatedChanges[change.relativePath] = drop
                                ? std::nullopt : std::optional(change);
                            if (!drop)
                                revalidated.push_back(std::move(change));
                        }
                        if (ok && anyChanged) {
                            commitPlacements(run, token, std::move(root), delivery,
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
    std::shared_ptr<const binding::FileContentProof> content)
{
    if (delivery->state().closed) { delivery->release(); return; }
    if (!witness) { defer(run, delivery, std::move(file.target)); return; }
    CoreCommand command{commandId(), CompleteFileCapture{file.target, *witness, FileTagCapture(*track), std::move(content)}, {}};
    send(run, std::move(command),
        [this, run, delivery, file = std::move(file), track = std::move(track)](auto outcome) {
            if (outcome) {
                ++m_counts[run].committed;
                emit tracksCommitted(run, {*track});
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
        if (outcome) ++m_counts[run].deferred;
        delivery->release();
    });
}

void CoreScanStore::refuse(quint64 run, const std::shared_ptr<ScanDelivery> &delivery, QString error)
{
    if (!delivery->state().closed) {
        emit failed(run, std::move(error));
        delivery->close(true);
    }
    delivery->release();
}

void CoreScanStore::stampRoot(const Run &run, QString error, ScanRootAvailability availability)
{
    if (!m_activeRoot || !*m_activeRoot) return;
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
            it->signature = updated->second->signature;
            it->reread = updated->second->reread;
            ++it;
        }
    }
    m_revalidatedChanges.clear();
    FinishFileScan finished{**m_activeRoot, error.isEmpty(), availability,
        complete ? std::make_shared<const binding::PlacementWalk>(*m_walk) : nullptr};
    send(run.id, {commandId(), std::move(finished), {}}, [this, id = run.id, availability](auto outcome) {
        if (!outcome) emit failed(id, errorText(outcome.error()));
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
    if (m_reconcileQueued || m_inFlight.contains(0) || !m_evidenceChanged || m_stopped) return;
    m_reconcileQueued = true;
    QMetaObject::invokeMethod(this, [this] {
        m_reconcileQueued = false;
        m_evidenceChanged = false;
        settleBindings(0, true, [this] { reconcileEvidence(); });
    }, Qt::QueuedConnection);
}

void CoreScanStore::settleBindings(quint64 run, bool completed, std::function<void()> done)
{
    if (!completed) { done(); return; }
    settleBindingsAtCut(run, true, std::move(done));
}

void CoreScanStore::settleBindingsAtCut(quint64 run, bool retry, std::function<void()> done)
{
    if (!m_owner || m_stopped) { done(); return; }
    const auto reader = CoreStore::open(m_path);
    if (!reader) { done(); return; }
    const auto installation = reader->installation();
    const auto stamp = reader->committedWriteStamp();
    if (!installation || !stamp) { done(); return; }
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
        std::min<std::size_t>(limit, maxBindingRunChanges)};
    const auto needed = reader->fileBindingWorkReady(requested);
    if (!needed || !*needed) { done(); return; }
    send(run, {commandId(), std::move(requested), installation->frontier}, [this, run, retry, done = std::move(done)](auto outcome) mutable {
        if (!outcome && retry && outcome.error().code == CoreErrorCode::StaleRevision) {
            settleBindingsAtCut(run, false, std::move(done));
            return;
        }
        if (outcome && outcome->bindings && outcome->bindings->moreWork) {
            settleBindingsAtCut(run, true, std::move(done));
            return;
        }
        const auto life = QPointer(this);
        done();
        if (!life) return;
        if (!outcome) emit bindingNotice(QStringLiteral("File binding decisions pending: %1").arg(errorText(outcome.error())));
        else if (outcome->bindings && outcome->bindings->changeLimited)
            emit bindingNotice(QStringLiteral("File binding change limit exceeded"));
        else if (outcome->bindings && outcome->bindings->pending)
            emit bindingNotice(QStringLiteral("Some file binding decisions are pending"));
    });
}

void CoreScanStore::whenCommitted(std::function<void()> done)
{
    if (m_owner) m_owner->flush(this, [done = std::move(done)](bool) { done(); });
    else done();
}

void CoreScanStore::shutdown()
{
    m_stopped = true;
    emit stopped();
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
