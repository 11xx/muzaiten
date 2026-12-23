#include "runtime/CoreRatingWorker.h"

#include "core/ScanReadWitness.h"
#include "domain/binding/FileContentProof.h"
#include "musicdata/TypeId.h"
#include "scanner/FileTagCaptureQt.h"
#include "scanner/TagReader.h"

#include <cerrno>
#include <sys/stat.h>

namespace {
using namespace muzaiten::domain;
using namespace muzaiten::scanner;

using Attempt = std::pair<RatingMirrorClaim, std::shared_ptr<RatingFilePublication>>;
using Prepared = std::expected<Attempt, std::pair<RatingIntentState, QString>>;

auto error(RatingIntentState state, QString message = {})
{
    return std::unexpected(std::pair{state, std::move(message)});
}

Prepared prepareFile(const CorePath &path, const std::filesystem::path &directory,
    std::int64_t intent, const std::string &attempt)
{
    if (mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
        return error(RatingIntentState::Failed, QStringLiteral("Cannot create private rating staging"));
    auto stage = prepareCoreRatingMirror(path, intent, attempt, QString::fromStdString(directory.string()));
    if (!stage) {
        if (const auto *core = std::get_if<CoreError>(&stage.error())) {
            auto state = RatingIntentState::Failed;
            if (core->code == CoreErrorCode::StaleRevision) state = RatingIntentState::Stale;
            if (core->code == CoreErrorCode::UnsafePath) state = RatingIntentState::Blocked;
            return error(state, QString::fromStdString(core->detail));
        }
        using Code = FileRatingMirrorFailure::Code;
        switch (std::get<FileRatingMirrorFailure>(stage.error()).code) {
        case Code::UnsupportedLayout:
        case Code::MalformedContainer:
        case Code::ResourceLimit:
        case Code::PreservationMismatch:
        case Code::RatingMismatch:
            return error(RatingIntentState::Unsupported, QStringLiteral("The file layout cannot preserve this rating edit"));
        case Code::StaleSource:
            return error(RatingIntentState::Stale, QStringLiteral("The file changed after it was selected"));
        default:
            return error(RatingIntentState::Failed, QStringLiteral("Could not verify a prepared file rating"));
        }
    }
    auto proof = RatingFilePublication::prepare(*stage);
    if (!proof) return error(RatingIntentState::Blocked, std::move(proof.error()));
    return Attempt{stage->claim(), std::make_shared<RatingFilePublication>(std::move(*proof))};
}

struct Settled {
    RatingFilePublication::State state;
    bool untouched = false;
    std::string preservedOriginal = {};
    std::shared_ptr<const RatingPublicationRead> read = {};
    bool rootUnreachable = false;
    std::string deferReason = {};
    std::optional<RatingConflictWitness> conflictWitness = {};
    bool retryVerification = false;
};

Settled verifyFile(const CorePath &corePath, std::int64_t intent, const RatingFilePublication &publication,
    std::string rootPath, std::string rootDevice, std::string rootInode,
    std::vector<std::pair<std::string, std::string>> confirmedRoots, bool allowOfflineRoot)
{
    std::optional<std::pair<std::string, std::string>> placement;
    bool rootUnavailable = false;
    const auto ensureRoot = [&] {
        if (!rootPath.empty()) return;
        if (auto reader = CoreStore::open(corePath)) {
            if (auto loaded = reader->ratingIntentRoot(intent); loaded && *loaded) {
                auto &context = **loaded;
                placement.emplace(context.rootPath, context.relativePath);
                rootPath = std::move(context.rootPath);
                rootUnavailable = context.rootUnavailable;
                if (rootDevice.empty() && rootInode.empty()) {
                    rootDevice = std::move(context.rootDevice);
                    rootInode = std::move(context.rootInode);
                }
                if (confirmedRoots.empty())
                    confirmedRoots = std::move(context.confirmedRoots);
            }
        }
    };
    const auto rootReachable = [&] {
        if (allowOfflineRoot) return true;
        ensureRoot();
        if (rootUnavailable) return false;
        return rootPath.empty() || publication.scanRootReachable(rootPath, rootDevice, rootInode, confirmedRoots);
    };
    if (!rootReachable())
        return {RatingFilePublication::State::Retry, false, {}, {}, true};
    const auto preConflict = allowOfflineRoot ? std::nullopt : publication.observeConflictWitness(rootPath);
    std::optional<ScanReadWitness> verified;
    bool untouched = false;
    std::string preservedOriginal;
    std::string deferReason;
    const auto state = publication.settle(&verified, &untouched, &preservedOriginal, nullptr, &deferReason);
    if (state != RatingFilePublication::State::Published) {
        if (state == RatingFilePublication::State::Conflict && !allowOfflineRoot) {
            if (!rootReachable())
                return {RatingFilePublication::State::Retry, false, {}, {}, true};
            const auto postConflict = publication.observeConflictWitness(rootPath);
            if (!preConflict || !postConflict || *preConflict != *postConflict) {
                return {RatingFilePublication::State::Retry, false, {}, {}, false,
                    "Rating file state changed during verification", {}, true};
            }
            return {state, untouched, std::move(preservedOriginal), {}, false, {}, *postConflict};
        }
        return {state, untouched, std::move(preservedOriginal), {}, false, std::move(deferReason)};
    }
    Track track;
    MetadataBlob::FullMetadata metadata;
    const auto &expected = publication.preparedFile();
    bool readInconclusive = false;
    const auto actual = TagReader().readObserved(publication.path(), expected.signature, track, metadata,
        false, &readInconclusive);
    if (!actual && readInconclusive) {
        return {RatingFilePublication::State::Retry, false, {}, {}, false,
            "Could not verify published audio file; deferring rating settlement"};
    }
    if (!actual || actual != verified || muzaiten::observeFileRating(metadata).fields != publication.expectedFields()) {
        if (!rootReachable())
            return {RatingFilePublication::State::Retry, false, {}, {}, true};
        const auto postConflict = publication.observeConflictWitness(rootPath);
        const bool witnessDisagreed = !actual || actual != verified;
        if (!postConflict || (witnessDisagreed
                && postConflict->target.kind == RatingLiveEntryWitness::Kind::RegularFile
                && postConflict->target.file == verified)) {
            return {RatingFilePublication::State::Retry, false, {}, {}, false,
                "Rating file state changed during verification", {}, true};
        }
        return {RatingFilePublication::State::Conflict, false, publication.preservedOriginalPath(), {}, false, {},
            *postConflict};
    }
    const auto encoded = MetadataBlob::encode(metadata);
    track.fullMetadataBlob = QByteArray(
        reinterpret_cast<const char *>(encoded.data.data()),
        static_cast<qsizetype>(encoded.data.size()));
    track.fullMetadataRawSize = encoded.rawSize;
    std::shared_ptr<const binding::FileContentProof> content;
    if (!placement) {
        if (auto reader = CoreStore::open(corePath)) {
            if (auto loaded = reader->ratingIntentPlacement(intent); loaded && *loaded)
                placement = std::move(*loaded);
        }
    }
    if (placement) {
        const auto &[placedRoot, relativePath] = *placement;
        const auto expectedPath = placedRoot + (placedRoot == "/" ? "" : "/") + relativePath;
        if (expectedPath == publication.path()) {
            const auto &digest = publication.outputDigest();
            const std::string digestHex = QByteArray(
                digest.data(), static_cast<qsizetype>(digest.size())).toHex().toStdString();
            content = binding::FileContentProof::readVerified(placedRoot, relativePath, *actual, track, digestHex);
            if (!content && scanPathWitness(publication.path()) != *actual) {
                if (!rootReachable())
                    return {RatingFilePublication::State::Retry, false, {}, {}, true};
                const auto postConflict = publication.observeConflictWitness(rootPath);
                if (!postConflict || (postConflict->target.kind == RatingLiveEntryWitness::Kind::RegularFile
                        && postConflict->target.file == *actual)) {
                    return {RatingFilePublication::State::Retry, false, {}, {}, false,
                        "Rating file state changed during verification", {}, true};
                }
                return {RatingFilePublication::State::Conflict, false, publication.preservedOriginalPath(), {}, false, {},
                    *postConflict};
            }
        }
    }
    return {state, false, {}, std::make_shared<RatingPublicationRead>(
        RatingPublicationRead{*actual, fileTagCaptureFromTrack(track), std::move(content)}), false};
}

struct NextWork {
    std::optional<RatingJournalEntry> journal;
    std::optional<RatingIntentStatus> row;
};

CoreResult<NextWork> readNext(const CorePath &path, std::int64_t cursor, bool recover)
{
    auto reader = CoreStore::open(path);
    if (!reader) return std::unexpected(reader.error());
    if (recover) {
        auto journals = reader->ratingJournals(cursor);
        if (!journals) return std::unexpected(journals.error());
        return NextWork{journals->empty() ? std::nullopt : std::optional(std::move(journals->front())), {}};
    }
    auto queue = reader->ratingIntents("", cursor, 1);
    if (!queue) return std::unexpected(queue.error());
    return NextWork{{}, queue->empty() ? std::nullopt : std::optional(std::move(queue->front()))};
}
}

CoreRatingWorker::CoreRatingWorker(DomainCoordinator &coordinator)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent()), owner(coordinator)
{
}

CoreRatingWorker::~CoreRatingWorker()
{
    m_alive.invalidate();
}

template<class Work, class Reply>
void CoreRatingWorker::onFileLane(Work work, Reply reply)
{
    const auto alive = m_alive.token();
    auto *loop = m_loop;
    files.submitDetached([loop, alive, work = std::move(work), reply = std::move(reply)]() mutable {
        auto value = work();
        muzaiten::native::postGuarded(*loop, alive, [reply = std::move(reply), value = std::move(value)]() mutable {
            reply(std::move(value));
        });
    });
}

void CoreRatingWorker::wake()
{
    if (closing) return;
    if (active) {
        requested = true;
        return;
    }
    active = true;
    cursor = 0;
    retriedIntent = 0;
    deferredJournals.clear();
    recovering = std::exchange(recoveryNeeded, false);
    next();
}

void CoreRatingWorker::shutdown()
{
    closing = true;
    if (!active) stopped();
}

void CoreRatingWorker::next()
{
    if (closing) return idle();
    onFileLane([path = owner.ratingCorePath(), after = cursor, recover = recovering] {
        return readNext(path, after, recover);
    }, [this](CoreResult<NextWork> item) {
        if (!item) return failed(item.error());
        if (closing) return idle();
        if (item->journal) {
            auto &journal = *item->journal;
            cursor = journal.intent;
            if (deferredJournals.contains(journal.intent)) return next();
            auto proof = Publication::restore(journal.manifest);
            if (!proof) {
                notice(proof.error(), 10000);
                return next();
            }
            auto publication = std::make_shared<Publication>(std::move(*proof));
            const bool terminalPrior = journal.disposition == State::Cancelled
                || journal.disposition == State::Superseded;
            const bool terminalNoOp = !journal.settled && terminalPrior && !publication->hasStage();
            if (journal.rootUnavailable && !terminalNoOp) {
                return deferJournal(journal.intent,
                    {CoreErrorCode::StaleRevision, "Rating scan root is currently unavailable"});
            }
            if (journal.settled) {
                if (journal.disposition == State::Published)
                    return retire(journal.intent, std::move(journal.attempt), std::move(publication));
                if (journal.disposition == State::ExternalConflict)
                    return recoverConflict(journal.intent, std::move(journal.attempt), std::move(publication));
                return cleanup(journal.intent, std::move(journal.attempt), std::move(publication));
            }
            return verify(journal.intent, std::move(journal.attempt), std::move(publication),
                Publication::State::Unchanged, std::move(journal.rootPath), std::move(journal.rootDevice),
                std::move(journal.rootInode), std::move(journal.confirmedRoots), terminalNoOp);
        }
        if (recovering) {
            recovering = false;
            cursor = 0;
            return next();
        }
        if (!item->row) return idle();
        cursor = item->row->target.id;
        work(std::move(*item->row));
    });
}

void CoreRatingWorker::work(RatingIntentStatus row)
{
    const auto attempt = muzaiten::musicdata::TypeId::mint("edit").format();
    auto sent = owner.submit(m_alive.token(), {attempt, ChangeRatingIntent{ChangeRatingIntent::Action::Claim,
        row.target.id, row.attempt}, {}}, [this, intent = row.target.id, attempt](CoreResult<CoreCommandOutcome> saved) {
        if (!saved) {
            if (saved.error().code == CoreErrorCode::StaleRevision) return next();
            return failed(saved.error());
        }
        prepare(intent, attempt);
    });
    if (!sent) failed(sent.error());
}

void CoreRatingWorker::prepare(std::int64_t intent, std::string attempt)
{
    if (closing) return idle();
    onFileLane([path = owner.ratingCorePath(), directory = owner.ratingStageDirectory(), intent, attempt] {
        return prepareFile(path, directory, intent, attempt);
    },
        [this, intent, attempt](Prepared work) {
            if (!work) {
                if (!work.error().second.isEmpty()) notice(work.error().second, 5000);
                return complete(intent, attempt, work.error().first);
            }
            auto &[claim, proof] = *work;
            auto saved = owner.recordRatingJournal(m_alive.token(), claim, proof->manifest(),
                [this, claim, proof](CoreResult<void> result) {
                    if (result) return publish(claim, proof);
                    if (result.error().code == CoreErrorCode::RecoveryRequired) return failed(result.error());
                    onFileLane([proof] {
                        proof->cleanup(Publication::State::Unchanged);
                        return true;
                    }, [this, error = result.error()](bool) {
                        if (error.code == CoreErrorCode::StaleRevision) {
                            notice(QString::fromStdString(error.detail), 10000);
                            return next();
                        }
                        failed(error);
                    });
                });
            if (!saved) {
                onFileLane([proof] {
                    proof->cleanup(Publication::State::Unchanged);
                    return true;
                }, [this, error = saved.error()](bool) { failed(error); });
            }
        });
}

void CoreRatingWorker::publish(Claim claim, std::shared_ptr<Publication> proof)
{
    const auto state = std::make_shared<Publication::State>(Publication::State::Unchanged);
    auto sent = owner.fenceRatingPublication(m_alive.token(), claim, [proof, state] {
        *state = proof->publish();
    }, [this, claim, proof, state](CoreResult<void> result) {
        if (!result) notice(QString::fromStdString(result.error().detail), 5000);
        verify(claim.intent, claim.attempt, proof, *state);
    });
    if (!sent) failed(sent.error());
}

void CoreRatingWorker::verify(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof,
    Publication::State operation, std::string rootPath, std::string rootDevice, std::string rootInode,
    std::vector<std::pair<std::string, std::string>> confirmedRoots, bool allowOfflineRoot)
{
    onFileLane([path = owner.ratingCorePath(), intent, proof, rootPath = std::move(rootPath),
        rootDevice = std::move(rootDevice), rootInode = std::move(rootInode),
        confirmedRoots = std::move(confirmedRoots), allowOfflineRoot]() mutable {
        return verifyFile(path, intent, *proof, std::move(rootPath), std::move(rootDevice), std::move(rootInode),
            std::move(confirmedRoots), allowOfflineRoot);
    },
        [this, intent, attempt, proof, operation](Settled result) {
            if (result.retryVerification && retriedIntent != intent) {
                retriedIntent = intent;
                return verify(intent, attempt, proof, operation);
            }
            if (result.rootUnreachable || !result.deferReason.empty()
                || result.state == Publication::State::Retry) {
                return deferJournal(intent, {CoreErrorCode::StaleRevision,
                    result.deferReason.empty()
                        ? std::string("Rating scan root is currently unavailable")
                        : std::move(result.deferReason)});
            }
            const auto verdict = result.state;
            using Result = Publication::State;
            State state = State::ExternalConflict;
            if (verdict == Result::Matching) state = State::Matching;
            if (verdict == Result::Published) state = State::Published;
            if (verdict == Result::Unchanged) {
                if (recovering) state = State::Pending;
                else if (operation == Result::Blocked) state = State::Blocked;
                else if (operation == Result::Retry) state = State::Failed;
                else state = State::Stale;
            }
            complete(intent, attempt, state, proof, result.untouched, std::move(result.preservedOriginal),
                std::move(result.read), std::move(result.conflictWitness));
        });
}

void CoreRatingWorker::complete(std::int64_t intent, std::string attempt, State state, std::shared_ptr<Publication> proof,
    bool untouched, std::string preservedOriginal, std::shared_ptr<const RatingPublicationRead> published,
    std::optional<RatingConflictWitness> conflictWitness)
{
    const auto sent = owner.settleRatingPublication(m_alive.token(), intent, attempt, state, bool(proof), std::move(published),
        [this, intent, attempt, proof, state, preserved = std::move(preservedOriginal)]
            (CoreResult<RatingPublicationSettlement> saved) {
            if (!saved) {
                if (saved.error().code == CoreErrorCode::StaleRevision && !proof) return next();
                if (saved.error().code == CoreErrorCode::StaleRevision && proof
                    && (state == State::Published || state == State::Matching || state == State::ExternalConflict)
                    && retriedIntent != intent) {
                    // Reacquire fresh root, file, and content proofs once when the
                    // target or enclosing directory changed between verification and commit.
                    retriedIntent = intent;
                    const auto retryOp = state == State::Published ? Publication::State::Published
                        : (state == State::Matching ? Publication::State::Matching : Publication::State::Conflict);
                    return verify(intent, attempt, proof, retryOp);
                }
                if (!preserved.empty()) {
                    notice(QStringLiteral("File changed during rating publication; preserved copy kept at %1")
                        .arg(QString::fromStdString(preserved)), 10000);
                }
                if (saved.error().code == CoreErrorCode::StaleRevision)
                    return deferJournal(intent, saved.error());
                return failed(saved.error());
            }
            if (retriedIntent == intent) retriedIntent = 0;
            changed();
            if (!saved->preservedOriginal.empty()) {
                notice(QStringLiteral("File changed during rating publication; preserved copy kept at %1")
                    .arg(QString::fromStdString(saved->preservedOriginal)), 10000);
            }
            if (proof && saved->disposition == State::Published)
                return retire(intent, attempt, proof);
            if (proof && saved->cleanupNeeded)
                return cleanup(intent, attempt, proof);
            next();
        }, !untouched, std::move(conflictWitness));
    if (!sent) failed(sent.error());
}

void CoreRatingWorker::retire(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof)
{
    onFileLane([proof] { return proof->retireOriginal(); }, [this, intent, attempt = std::move(attempt)](bool removed) {
        if (!removed) {
            recoveryNeeded = true;
            notice(QStringLiteral("The rating was written, but its recovery original needs attention"), 10000);
            return next();
        }
        const auto done = owner.finishRatingRetirement(m_alive.token(), intent, attempt, [this, intent](CoreResult<void> result) {
            if (!result) {
                if (result.error().code == CoreErrorCode::StaleRevision)
                    return deferJournal(intent, result.error());
                return failed(result.error());
            }
            changed();
            next();
        });
        if (!done) failed(done.error());
    });
}

void CoreRatingWorker::cleanup(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof)
{
    onFileLane([proof] { return proof->cleanup(Publication::State::Unchanged); },
        [this, intent, attempt = std::move(attempt)](bool removed) {
            if (!removed) {
                recoveryNeeded = true;
                notice(QStringLiteral("Rating recovery staging needs attention"), 10000);
                return next();
            }
            const auto done = owner.finishRatingCleanup(m_alive.token(), intent, attempt, [this, intent](CoreResult<void> result) {
                if (!result) {
                    if (result.error().code == CoreErrorCode::StaleRevision)
                        return deferJournal(intent, result.error());
                    return failed(result.error());
                }
                changed();
                next();
            });
            if (!done) failed(done.error());
        });
}

void CoreRatingWorker::recoverConflict(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof)
{
    onFileLane([proof] {
        auto preserved = proof->preservedOriginalPath();
        if (!preserved.empty()) return std::pair{std::move(preserved), false};
        return std::pair{std::string{}, proof->cleanup(Publication::State::Conflict)};
    }, [this, intent, attempt = std::move(attempt)](std::pair<std::string, bool> result) {
        if (!result.first.empty()) {
            recoveryNeeded = true;
            notice(QStringLiteral("File changed during rating publication; preserved copy kept at %1")
                .arg(QString::fromStdString(result.first)), 10000);
            return next();
        }
        if (!result.second) {
            recoveryNeeded = true;
            notice(QStringLiteral("Rating recovery staging needs attention"), 10000);
            return next();
        }
        const auto done = owner.finishRatingCleanup(m_alive.token(), intent, attempt, [this, intent](CoreResult<void> finished) {
            if (!finished) {
                if (finished.error().code == CoreErrorCode::StaleRevision)
                    return deferJournal(intent, finished.error());
                return failed(finished.error());
            }
            changed();
            next();
        });
        if (!done) failed(done.error());
    });
}

void CoreRatingWorker::deferJournal(std::int64_t intent, const CoreError &error)
{
    retriedIntent = 0;
    deferredJournals.insert(intent);
    recoveryNeeded = true;
    notice(QString::fromStdString(error.detail), 10000);
    next();
}

void CoreRatingWorker::failed(const CoreError &error)
{
    recoveryNeeded = true;
    notice(QString::fromStdString(error.detail), 10000);
    idle();
}

void CoreRatingWorker::idle()
{
    active = false;
    ++finishedPasses;
    if (closing) stopped();
    else if (std::exchange(requested, false)) {
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { wake(); });
    }
}
