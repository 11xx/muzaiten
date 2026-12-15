#include "domain/DomainCoordinator.h"
#include "core/StartupTiming.h"
#include "domain/CheckpointGenreSettings.h"
#include "domain/CorePlaylists.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"
#include "domain/FilePlacementsSql.h"

#include "core/AllocatorTuning.h"
#include "db/AsyncStoreWorker.h"
#include "domain/CoreSql.h"
#include "domain/GenerationLease.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "domain/PortableExport.h"
#include "domain/SourceIndexWriter.h"

#include <QPointer>
#include <QTimer>

#include <condition_variable>
#include <cstdlib>
#include <future>

namespace muzaiten::domain {
namespace {

constexpr unsigned maxPending = 16;
constexpr unsigned maxPendingScans = 2;
constexpr std::size_t maxPendingScanBytes =
    CatalogueBatch::maxBytes + CatalogueBatch::maxRecords * sizeof(CatalogueItem) + 1;

int resolveHistoryIdleCloseMs()
{
    constexpr int defaultMs = 30000;
    const char *env = std::getenv("MZT_HISTORY_IDLE_CLOSE_MS");
    if (!env || !*env) return defaultMs;
    char *end = nullptr;
    const long value = std::strtol(env, &end, 10);
    if (!end || *end != '\0' || value < 0 || value > 3600000) return defaultMs;
    return static_cast<int>(value);
}

template<class Store>
struct WriterLane {
    std::optional<Store> store;
    bool open(QString &) const { return true; }
};

using CoreLane = WriterLane<CoreStore>;

struct HistoryLane {
    std::optional<HistoryStore> store;
    std::function<CoreResult<HistoryStore>()> reopen;
    bool open(QString &) const { return true; }

    HistoryStore *ensureOpen(CoreError *error = nullptr)
    {
        if (store) return &*store;
        if (!reopen) {
            if (error) *error = {CoreErrorCode::Unopened, "History writer lane is unavailable"};
            return nullptr;
        }
        auto reopened = reopen();
        if (!reopened) {
            if (error) *error = std::move(reopened.error());
            return nullptr;
        }
        store.emplace(std::move(*reopened));
        return &*store;
    }

    void closeIdle()
    {
        store.reset();
    }
};

struct ReaderLane { bool open(QString &) const { return true; } };
using detail::PairProtocol;

// Reserve a FIFO slot on each writer. The Core task drives protocol order,
// and every SQLite call runs on the writer that owns its connection.
class HistoryWindow {
public:
    void run(std::function<void(HistoryStore &)> work)
    {
        Task task([work = std::move(work)](HistoryLane &lane) {
            CoreError openError;
            auto *store = lane.ensureOpen(&openError);
            if (!store) detail::fail(openError.code, std::move(openError.detail));
            work(*store);
        });
        auto result = task.get_future();
        {
            const std::scoped_lock lock(mutex);
            next.emplace(std::move(task));
        }
        ready.notify_one();
        result.get();
    }

    void serve(HistoryLane &lane)
    {
        for (;;) {
            auto task = [&]() -> std::optional<Task> {
                std::unique_lock lock(mutex);
                ready.wait(lock, [&] { return finished || next.has_value(); });
                return std::exchange(next, std::nullopt);
            }();
            if (!task) return;
            auto call = std::move(*task);
            call(lane);
        }
    }

    void finish()
    {
        {
            const std::scoped_lock lock(mutex);
            finished = true;
        }
        ready.notify_one();
    }

private:
    using Task = std::packaged_task<void(HistoryLane &)>;
    std::mutex mutex;
    std::condition_variable ready;
    std::optional<Task> next;
    bool finished = false;
};

struct ReadFence {
    std::promise<CoreResult<void>> drained;
    std::promise<void> pinned, resumed;
    std::atomic_bool pinReleased = false;

    void releasePin()
    {
        if (!pinReleased.exchange(true)) pinned.set_value();
    }
};

CoreError dispatcherError(const Async::Error &error)
{
    return {CoreErrorCode::Storage, error.message.toStdString()};
}

CoreError admissionError(bool ready, bool full)
{
    return ready && full ? CoreError{CoreErrorCode::Busy, "Generation command queue is full"}
                         : CoreError{CoreErrorCode::Unopened, "Generation owner is unavailable"};
}

void boundedCoordinate(const std::string &coordinate)
{
    if (coordinate.size() > 128)
        detail::fail(CoreErrorCode::ResourceRefused, "Command coordinate is too large");
}

std::size_t recordBytes(const std::vector<CatalogueItem> &records)
{
    if (records.size() > CatalogueBatch::maxRecords)
        detail::fail(CoreErrorCode::ResourceRefused, "Command has too many records");
    std::size_t bytes = 0;
    for (const auto &record : records) {
        if (record.body.size() > CatalogueBatch::maxRecordBytes)
            detail::fail(CoreErrorCode::ResourceRefused, "Command record is too large");
        bytes += record.body.size();
    }
    return bytes;
}

std::size_t catalogueBytes(const AdmitCatalogue &batch)
{
    boundedCoordinate(batch.origin);
    boundedCoordinate(batch.exportGeneration);
    boundedCoordinate(batch.playlist);
    return recordBytes(batch.records);
}

std::size_t boundedBytes(const CoreCommand &command)
{
    boundedCoordinate(command.id);
    if (const auto *queue = std::get_if<QueueCommand>(&command.body)) {
        detail::queueFingerprint(*queue, command.expectedFrontier);
        return 0;
    }
    if (const auto *playlist = std::get_if<PlaylistCommand>(&command.body))
        return 1 + detail::playlistFingerprint(*playlist, command.expectedFrontier).size();
    if (const auto *batch = std::get_if<AdmitCatalogue>(&command.body)) {
        const auto bytes = catalogueBytes(*batch);
        if (bytes > CatalogueBatch::maxBytes)
            detail::fail(CoreErrorCode::ResourceRefused, "Catalogue command is too large");
        // Include per-record dispatch storage and charge empty batches a slot.
        return 1 + bytes + batch->records.size() * sizeof(CatalogueItem);
    }
    if (std::holds_alternative<AdmitObservation>(command.body)
        || std::holds_alternative<AdmitObservationAnnotation>(command.body))
        // The checked helper result is capped at 2 MiB before selection.
        return 2 * 1024 * 1024;
    if (const auto *root = std::get_if<BeginFileScan>(&command.body)) {
        detail::checkScanPath(root->absoluteRoot, true);
        return 1 + root->absoluteRoot.size();
    }
    if (const auto *placements = std::get_if<UpdateFilePlacements>(&command.body)) {
        if (placements->files.size() > maxScanFileChanges)
            detail::fail(CoreErrorCode::ResourceRefused, "File placement batch exceeds the row limit");
        if (placements->files.empty())
            detail::fail(CoreErrorCode::Rejected, "Empty file placement batch");
        boundedCoordinate(placements->scan.generation);
        std::size_t bytes = 1 + placements->scan.generation.size() + placements->files.size() * sizeof(ScanFileChange);
        for (const auto &file : placements->files) {
            detail::checkScanPath(file.relativePath, false);
            bytes += file.relativePath.size();
        }
        return bytes;
    }
    const auto captureBytes = [](const FileCaptureTarget &target) {
        detail::checkScanPath(target.relativePath, false);
        boundedCoordinate(target.scan.generation);
        boundedCoordinate(target.handle.file);
        return 1 + target.relativePath.size() + target.scan.generation.size() + target.handle.file.size();
    };
    if (const auto *capture = std::get_if<CompleteFileCapture>(&command.body)) {
        const auto &tags = capture->tags;
        constexpr qsizetype limit = 256 * 1024;
        if (!tags.path.isValidUtf16() || !tags.codec.isValidUtf16())
            detail::fail(CoreErrorCode::Rejected, "Malformed file capture text");
        if (tags.archive.size() > limit || tags.archiveSize > limit
            || tags.path.size() > 4096 || tags.codec.size() > 4096)
            detail::fail(CoreErrorCode::ResourceRefused, "File capture exceeds the admission limit");
        std::size_t contentBytes = 0;
        if (const auto &proof = capture->content) {
            for (const auto &field : proof->description()) contentBytes += field.size();
            if (contentBytes > limit)
                detail::fail(CoreErrorCode::ResourceRefused, "File proof description exceeds the admission limit");
        }
        return contentBytes + captureBytes(capture->target) + static_cast<std::size_t>(tags.archive.size())
            + 2 * static_cast<std::size_t>(tags.path.size() + tags.codec.size());
    }
    if (const auto *adHoc = std::get_if<AdmitAdHocLocalFile>(&command.body)) {
        detail::checkScanPath(adHoc->nativePath, true);
        if (!adHoc->witness.signature.mtimeNanoseconds)
            detail::fail(CoreErrorCode::Rejected, "Ad-hoc file witness lacks nanosecond timestamp");
        const auto &tags = adHoc->tags;
        constexpr qsizetype limit = 256 * 1024;
        if (!tags.path.isValidUtf16() || !tags.codec.isValidUtf16())
            detail::fail(CoreErrorCode::Rejected, "Malformed ad-hoc file capture text");
        if (tags.archive.size() > limit || tags.archiveSize < 0 || tags.archiveSize > limit
            || tags.path.size() > 4096 || tags.codec.size() > 4096)
            detail::fail(CoreErrorCode::ResourceRefused, "Ad-hoc file capture exceeds the admission limit");
        std::size_t bytes = 1 + adHoc->nativePath.size() + static_cast<std::size_t>(tags.archive.size())
            + 2 * static_cast<std::size_t>(tags.path.size() + tags.codec.size());
        if (adHoc->enabledRoots) {
            if (adHoc->enabledRoots->size() > maxBindingRoots)
                detail::fail(CoreErrorCode::ResourceRefused, "Ad-hoc file enabled roots exceed the limit");
            for (const auto &root : *adHoc->enabledRoots) {
                detail::checkScanPath(root, true);
                bytes += root.size();
            }
        }
        return bytes;
    }
    if (const auto *defer = std::get_if<DeferFileCapture>(&command.body)) return captureBytes(defer->target);
    if (std::holds_alternative<ClearPendingFileCaptures>(command.body)) return 0;
    if (const auto *finish = std::get_if<FinishFileScan>(&command.body)) {
        boundedCoordinate(finish->scan.generation);
        return 1 + finish->scan.generation.size();
    }
    if (const auto *restore = std::get_if<StageFileBindingRestore>(&command.body)) {
        if (!restore->proof || restore->proof->sources().size() > binding::maxLocalBindingChanges)
            detail::fail(CoreErrorCode::ResourceRefused, "Local binding restore exceeds the admission limit");
        return 1024 * 1024;
    }
    if (const auto *bindings = std::get_if<ApplyFileBindings>(&command.body)) {
        if (bindings->roots.size() > maxBindingRoots || bindings->changeLimit > maxBindingRunChanges)
            detail::fail(CoreErrorCode::ResourceRefused, "Binding run exceeds its scope limit");
        boundedCoordinate(bindings->generation);
        boundedCoordinate(bindings->stamp);
        std::size_t bytes = 1 + bindings->generation.size() + bindings->stamp.size();
        for (const auto &root : bindings->roots) {
            detail::checkScanPath(root, true);
            bytes += root.size();
        }
        if (const auto &selection = bindings->selection) {
            const auto measure = [&](const auto &subjects, std::size_t limit) {
                if (subjects.size() > maxBindingRunChanges)
                    detail::fail(CoreErrorCode::ResourceRefused, "Binding selection exceeds its scope limit");
                for (const auto &subject : subjects) {
                    if (subject.size() > limit)
                        detail::fail(CoreErrorCode::ResourceRefused, "Binding job exceeds its coordinate limit");
                    bytes += subject.size();
                }
            };
            measure(selection->fileClaims, 512);
            measure(selection->recordingKeys, 128);
        }
        return bytes;
    }
    const auto boundedExpectedHeads = [](const std::optional<std::vector<std::string>> &heads) {
        if (!heads) return;
        if (heads->size() > CatalogueBatch::maxRecords)
            detail::fail(CoreErrorCode::ResourceRefused, "Expected annotation heads exceed the record limit");
        for (const auto &head : *heads) boundedCoordinate(head);
    };
    if (const auto *local = std::get_if<EditLocalRating>(&command.body)) {
        boundedCoordinate(local->selected.listener);
        boundedCoordinate(local->selected.recording);
        boundedCoordinate(local->selected.file);
        boundedExpectedHeads(local->expectedHeads);
        if (local->expectedSubject) boundedCoordinate(*local->expectedSubject);
        return 0;
    }
    if (const auto *intent = std::get_if<ChangeRatingIntent>(&command.body)) {
        if (intent->previousAttempt) boundedCoordinate(*intent->previousAttempt);
        if (intent->observedBasis.size() > 32)
            detail::fail(CoreErrorCode::Rejected, "Invalid rating observation witness");
        return 0;
    }
    if (const auto *split = std::get_if<SplitRatingBinding>(&command.body)) {
        boundedCoordinate(split->acceptedLink);
        return 0;
    }
    if (const auto *rating = std::get_if<ResolveRatingDifference>(&command.body)) {
        boundedCoordinate(rating->selection.file);
        boundedCoordinate(rating->selection.recording);
        if (rating->selection.split) boundedCoordinate(*rating->selection.split);
        if (rating->selection.basis.size() != 32)
            detail::fail(CoreErrorCode::Rejected, "Invalid rating decision witness");
        return 0;
    }
    if (const auto *radio = std::get_if<EditRadioAnnotations>(&command.body)) {
        if (radio->values.empty() || radio->values.size() > CatalogueBatch::maxRecords)
            detail::fail(CoreErrorCode::ResourceRefused, "Invalid radio annotation count");
        for (const auto &[subject, value] : radio->values) boundedCoordinate(subject);
        return 0;
    }
    if (const auto *edit = std::get_if<EditAnnotation>(&command.body)) {
        boundedCoordinate(edit->listener);
        boundedCoordinate(edit->subject);
        boundedExpectedHeads(edit->expectedHeads);
    } else if (const auto *proposal = std::get_if<ProposeListingLink>(&command.body)) {
        boundedCoordinate(proposal->extension);
        boundedCoordinate(proposal->connection);
        boundedCoordinate(proposal->listing);
        boundedCoordinate(proposal->recording);
        if (proposal->evidence.empty() || proposal->evidence.size() > 16384)
            detail::fail(CoreErrorCode::ResourceRefused, "Link proposal evidence exceeds its limit");
        return 1 + proposal->evidence.size();
    } else if (const auto *reconcile = std::get_if<ReconcileLegacyIdentities>(&command.body)) {
        if (reconcile->links.empty() || reconcile->links.size() > CatalogueBatch::maxRecords
            || reconcile->enabledRoots.empty() || reconcile->enabledRoots.size() > maxBindingRoots)
            detail::fail(CoreErrorCode::ResourceRefused, "Legacy identity reconciliation exceeds its batch limit");
        std::size_t bytes = 1;
        for (const auto &root : reconcile->enabledRoots) {
            detail::checkScanPath(root, true);
            bytes += root.size();
        }
        for (const auto &proof : reconcile->links) {
            boundedCoordinate(proof.legacyFile);
            boundedCoordinate(proof.legacyRecording);
            boundedCoordinate(proof.scannerFile);
            boundedCoordinate(proof.scannerRecording);
            boundedCoordinate(proof.captureEvidence);
            detail::checkScanPath(proof.path, true);
            if (!proof.witness.signature.mtimeNanoseconds)
                detail::fail(CoreErrorCode::Rejected, "Legacy identity witness lacks nanosecond timestamp");
            bytes += proof.legacyFile.size() + proof.legacyRecording.size() + proof.scannerFile.size()
                + proof.scannerRecording.size() + proof.captureEvidence.size() + proof.path.size()
                + sizeof(LegacyIdentityLinkProof);
            if (bytes > CatalogueBatch::maxBytes)
                detail::fail(CoreErrorCode::ResourceRefused, "Legacy identity reconciliation exceeds the byte limit");
        }
        return bytes;
    } else if (const auto *fp = std::get_if<AdmitFileChromaprint>(&command.body)) {
        boundedCoordinate(fp->file);
        if (!fp->witness.signature.mtimeNanoseconds)
            detail::fail(CoreErrorCode::Rejected, "Chromaprint file witness lacks nanosecond timestamp");
        if (fp->algorithm != 2 || fp->durationMs == 0 || fp->at < 0
            || fp->fingerprint.size() < 4 || fp->fingerprint.size() % 4 != 0
            || fp->fingerprint.size() > 64 * 1024)
            detail::fail(CoreErrorCode::Rejected, "Invalid chromaprint evidence payload");
        return 1 + fp->file.size() + fp->fingerprint.size();
    } else if (const auto *match = std::get_if<AdmitAudioMatch>(&command.body)) {
        boundedCoordinate(match->subjectFile);
        boundedCoordinate(match->otherFile);
        boundedCoordinate(match->subjectFingerprintEvidence);
        boundedCoordinate(match->otherFingerprintEvidence);
        boundedCoordinate(match->method);
        if (match->subjectFile == match->otherFile || match->score > 10000
            || match->overlapMs == 0 || match->at < 0)
            detail::fail(CoreErrorCode::Rejected, "Invalid audio match command");
        return 1 + match->subjectFile.size() + match->otherFile.size() + match->method.size();
    } else if (const auto *resolve = std::get_if<ResolveAudioMatch>(&command.body)) {
        boundedCoordinate(resolve->recordingA);
        boundedCoordinate(resolve->recordingB);
        if (resolve->recordingA == resolve->recordingB || resolve->at < 0)
            detail::fail(CoreErrorCode::Rejected, "Invalid audio match resolution command");
        return 1 + resolve->recordingA.size() + resolve->recordingB.size();
    } else if (const auto *auth = std::get_if<AdmitAuthorityResolution>(&command.body)) {
        boundedCoordinate(auth->requested);
        boundedCoordinate(auth->outcome);
        if (auth->resolved) boundedCoordinate(*auth->resolved);
        if (auth->at < 0)
            detail::fail(CoreErrorCode::Rejected, "Invalid authority resolution timestamp");
        std::size_t bytes = 1 + auth->requested.size() + auth->outcome.size();
        if (auth->resolved) bytes += auth->resolved->size();
        if (const auto &meta = auth->metadata) {
            if (meta->title) {
                if (meta->title->size() > 4096)
                    detail::fail(CoreErrorCode::ResourceRefused, "Authority metadata title is too large");
                bytes += meta->title->size();
            }
            if (meta->isrcs.size() > 64)
                detail::fail(CoreErrorCode::ResourceRefused, "Authority metadata has too many ISRCs");
            for (const auto &isrc : meta->isrcs) {
                boundedCoordinate(isrc);
                bytes += isrc.size();
            }
        }
        return bytes;
    } else if (const auto *acoust = std::get_if<AdmitAcoustIdCandidates>(&command.body)) {
        boundedCoordinate(acoust->file);
        if (acoust->at < 0 || (acoust->acoustIdTracks.empty() && acoust->recordingMbids.empty())
            || acoust->acoustIdTracks.size() > 32 || acoust->recordingMbids.size() > 32)
            detail::fail(CoreErrorCode::Rejected, "Invalid AcoustID candidate command");
        std::size_t bytes = 1 + acoust->file.size();
        for (const auto &id : acoust->acoustIdTracks) {
            boundedCoordinate(id);
            bytes += id.size();
        }
        for (const auto &id : acoust->recordingMbids) {
            boundedCoordinate(id);
            bytes += id.size();
        }
        return bytes;
    } else if (const auto *art = std::get_if<AdmitArtworkObservation>(&command.body)) {
        const auto validateArtwork = [&](const AdmitArtworkObservation &item) -> std::size_t {
            boundedCoordinate(item.recording);
            boundedCoordinate(item.release);
            boundedCoordinate(item.service);
            boundedCoordinate(item.artworkKey);
            boundedCoordinate(item.listing);
            boundedCoordinate(item.embeddedFile);
            boundedCoordinate(item.sidecarLocator);
            boundedCoordinate(item.url);
            boundedCoordinate(item.format);
            if ((item.recording.empty() && item.release.empty())
                || ((item.width == 0) != (item.height == 0))
                || (item.hasPdq && item.pdq[32] > 100)
                || item.placeholder.size() > 128
                || item.palette.size() > 64
                || item.at < 0)
                detail::fail(CoreErrorCode::Rejected, "Invalid artwork observation command");
            return 1 + item.recording.size() + item.release.size() + item.service.size() + item.artworkKey.size()
                + item.listing.size() + item.embeddedFile.size() + item.sidecarLocator.size() + item.url.size()
                + item.placeholder.size() + item.palette.size() + 65;
        };
        return validateArtwork(*art);
    } else if (const auto *artBatch = std::get_if<AdmitArtworkObservations>(&command.body)) {
        if (artBatch->observations.empty() || artBatch->observations.size() > AdmitArtworkObservations::maxBatchSize)
            detail::fail(CoreErrorCode::Rejected, "Invalid artwork observation batch command");
        std::size_t total = 1;
        for (const auto &item : artBatch->observations) {
            boundedCoordinate(item.recording);
            boundedCoordinate(item.release);
            boundedCoordinate(item.service);
            boundedCoordinate(item.artworkKey);
            boundedCoordinate(item.listing);
            boundedCoordinate(item.embeddedFile);
            boundedCoordinate(item.sidecarLocator);
            boundedCoordinate(item.url);
            boundedCoordinate(item.format);
            if ((item.recording.empty() && item.release.empty())
                || ((item.width == 0) != (item.height == 0))
                || (item.hasPdq && item.pdq[32] > 100)
                || item.placeholder.size() > 128
                || item.palette.size() > 64
                || item.at < 0)
                detail::fail(CoreErrorCode::Rejected, "Invalid artwork observation command");
            total += item.recording.size() + item.release.size() + item.service.size() + item.artworkKey.size()
                + item.listing.size() + item.embeddedFile.size() + item.sidecarLocator.size() + item.url.size()
                + item.placeholder.size() + item.palette.size() + 65;
        }
        return total;
    } else if (const auto *lfp = std::get_if<AdmitListingChromaprint>(&command.body)) {
        boundedCoordinate(lfp->listing);
        boundedCoordinate(lfp->recording);
        if (lfp->algorithm != 2 || lfp->durationMs == 0 || lfp->at < 0
            || lfp->fingerprint.size() < 4 || lfp->fingerprint.size() % 4 != 0
            || lfp->fingerprint.size() > 64 * 1024)
            detail::fail(CoreErrorCode::Rejected, "Invalid listing chromaprint evidence payload");
        return 1 + lfp->listing.size() + lfp->recording.size() + lfp->fingerprint.size();
    } else if (const auto *conv = std::get_if<ConvertExtensionObservations>(&command.body)) {
        if (!isValidConversionDigest(conv->confirmDigest) || conv->at < 0 || conv->manifests.size() > 256)
            detail::fail(CoreErrorCode::Rejected, "Invalid extension observation conversion command");
        std::size_t bytes = 1 + conv->confirmDigest.size();
        for (const auto &m : conv->manifests) {
            boundedCoordinate(m.id);
            bytes += m.id.size();
            if (m.services.size() > 16 || m.serviceItems.size() > 32)
                detail::fail(CoreErrorCode::ResourceRefused, "Conversion manifest exceeds limits");
            for (const auto &s : m.services) {
                boundedCoordinate(s);
                bytes += s.size();
            }
            for (const auto &si : m.serviceItems) {
                boundedCoordinate(si.subjectKind);
                boundedCoordinate(si.service);
                boundedCoordinate(si.item);
                bytes += si.subjectKind.size() + si.service.size() + si.item.size();
            }
        }
        return bytes;
    } else {
        boundedCoordinate(std::get<SetOriginTrust>(command.body).origin);
    }
    return 0;
}

std::size_t boundedBytes(const CrossStoreCommand &command)
{
    const auto &body = command.body;
    boundedCoordinate(command.id);
    boundedCoordinate(body.requiredRecording);
    const auto bytes = catalogueBytes(body.catalogue) + recordBytes(body.history);
    const auto records = body.catalogue.records.size() + body.history.size();
    if (records > CatalogueBatch::maxRecords || bytes > CatalogueBatch::maxBytes)
        detail::fail(CoreErrorCode::ResourceRefused, "Observation is too large");
    return 1 + bytes + records * sizeof(CatalogueItem);
}

}

struct DomainCoordinator::Lanes {
    Lanes()
        : core(delivery, 1, [] { return std::make_unique<CoreLane>(); }, AsyncStoreWorker<CoreLane>::Policy::AcceptedWrite),
          history(delivery, 1, [] { return std::make_unique<HistoryLane>(); }, AsyncStoreWorker<HistoryLane>::Policy::AcceptedWrite),
          reader(delivery, 1, [] { return std::make_unique<ReaderLane>(); }, AsyncStoreWorker<ReaderLane>::Policy::AcceptedWrite)
    {}

    ~Lanes()
    {
        // The delivery object outlives the frontend until neither worker can
        // post to it. Posted replies check the frontend on its own thread.
        auto remaining = std::make_shared<unsigned>(3);
        const auto release = [receiver = delivery, remaining] {
            if (--*remaining == 0) receiver->deleteLater();
        };
        core.stop(release);
        history.stop(release);
        reader.stop(release);
    }

    void pair(QObject *context, std::function<void(CoreStore *, const PairProtocol::HistoryCall &)> work,
        AsyncStoreWorker<CoreLane>::Completion done = {}, std::function<void()> released = {})
    {
        auto window = std::make_shared<HistoryWindow>();
        history.submit(context, {}, [window](HistoryLane &lane) {
            window->serve(lane);
        }, {});
        core.submit(context, {}, [window, work = std::move(work), released = std::move(released)](CoreLane &lane) {
            struct Release {
                HistoryWindow &window;
                const std::function<void()> &released;
                ~Release() { window.finish(); if (released) released(); }
            } release{*window, released};
            work(lane.store ? &*lane.store : nullptr, [&](auto call) { window->run(std::move(call)); });
        }, std::move(done));
    }

    QObject *delivery = new QObject;
    AsyncStoreWorker<CoreLane> core;
    AsyncStoreWorker<HistoryLane> history;
    AsyncStoreWorker<ReaderLane> reader;
};

DomainCoordinator::DomainCoordinator(HistoryPath path, DomainOpen mode, Ready ready)
    : lanes(std::make_unique<Lanes>()), selected(path),
      publishedSources(std::make_shared<detail::PublishedSources>()), opened(std::move(ready)),
      historyIdleCloseMs(resolveHistoryIdleCloseMs())
{
    historyIdleTimer.setSingleShot(true);
    historyIdleTimer.setTimerType(Qt::CoarseTimer);
    QObject::connect(&historyIdleTimer, &QTimer::timeout, this, &DomainCoordinator::closeIdleHistory);
    start(std::move(path), mode);
}

void DomainCoordinator::markHistoryActive()
{
    historyIdleTimer.stop();
    historyActivityEpoch->fetch_add(1, std::memory_order_relaxed);
}

void DomainCoordinator::scheduleHistoryIdleClose()
{
    if (phase != Phase::Ready || historyIdleCloseMs <= 0
        || pendingHistory > 0 || propagationQueued || reading || importing) {
        return;
    }
    historyIdleTimer.start(historyIdleCloseMs);
}

void DomainCoordinator::closeIdleHistory()
{
    if (phase != Phase::Ready || pendingHistory > 0 || propagationQueued || reading || importing) return;
    const auto expectedEpoch = historyActivityEpoch->load(std::memory_order_relaxed);
    lanes->history.submit(this, {}, [epoch = historyActivityEpoch, expectedEpoch](HistoryLane &lane) {
        if (epoch->load(std::memory_order_relaxed) != expectedEpoch) return;
        if (lane.store) {
            lane.closeIdle();
            AllocatorTuning::reclaimUnusedMemory();
        }
    }, {});
}

DomainCoordinator::~DomainCoordinator()
{
    destroying = true;
    close();
}

void DomainCoordinator::assertFrontend() const
{
    Q_ASSERT(thread() == QThread::currentThread());
}

std::shared_ptr<const SourceIndex> DomainCoordinator::sourceIndex() const
{
    assertFrontend();
    return phase == Phase::Ready ? publishedSources->load() : nullptr;
}

std::optional<DomainIdentity> DomainCoordinator::identity() const
{
    assertFrontend();
    return phase == Phase::Ready ? domainIdentity : std::nullopt;
}

std::optional<PairedCut> DomainCoordinator::currentCut() const
{
    assertFrontend();
    return phase == Phase::Ready ? observedCut : std::nullopt;
}

void DomainCoordinator::observeDurableFrontiers(QObject *receiver, std::function<void(const PairedCut &)> observe)
{
    assertFrontend();
    Q_ASSERT(!receiver || receiver->thread() == thread());
    frontierReceiver = receiver;
    frontierObserver = std::move(observe);
}

void DomainCoordinator::notifyFrontiers()
{
    if (phase == Phase::Ready && observedCut && frontierReceiver && frontierObserver)
        frontierObserver(*observedCut);
}

void DomainCoordinator::updateCoreProgress(std::uint64_t frontier, std::uint64_t admitted, std::uint64_t settled,
    std::uint64_t quarantined, std::optional<std::string> firstQuarantine)
{
    if (!observedCut) return;
    updatePairedCut({frontier, observedCut->historyFrontier, admitted, settled, observedCut->applied,
        quarantined, std::move(firstQuarantine)});
}

void DomainCoordinator::updateHistoryProgress(std::uint64_t frontier, std::uint64_t applied)
{
    if (!observedCut) return;
    updatePairedCut({observedCut->coreFrontier, frontier, observedCut->admitted, observedCut->settled, applied,
        observedCut->quarantined, observedCut->firstQuarantine});
}

void DomainCoordinator::updatePairedCut(const PairedCut &cut)
{
    bool changed = false;
    if (!observedCut) {
        observedCut = cut;
        changed = true;
    } else {
        auto bump = [&](std::uint64_t &field, std::uint64_t value) {
            if (value > field) {
                field = value;
                changed = true;
            }
        };
        bump(observedCut->coreFrontier, cut.coreFrontier);
        bump(observedCut->historyFrontier, cut.historyFrontier);
        bump(observedCut->admitted, cut.admitted);
        bump(observedCut->settled, cut.settled);
        bump(observedCut->applied, cut.applied);
        bump(observedCut->quarantined, cut.quarantined);
        if (!observedCut->firstQuarantine && cut.firstQuarantine) {
            observedCut->firstQuarantine = cut.firstQuarantine;
            changed = true;
        }
    }
    if (changed) notifyFrontiers();
}

void DomainCoordinator::start(HistoryPath path, DomainOpen mode)
{
    using detail::GenerationLease;
    struct Startup {
        std::weak_ptr<GenerationLease> lease;
        CoreInstallation installation;
    };
    auto core = std::make_shared<CoreResult<Startup>>();
    const auto pathForCore = path.core;
    const auto historyFile = path.file;
    const QPointer life(this);
    const bool fresh = mode == DomainOpen::InitializePair;
    const auto cancel = [flag = openingCancelled] { return flag->load(); };
    lanes->core.submit(this, {}, [core, pathForCore, historyFile, fresh, cancel](CoreLane &lane) {
        *core = detail::storeResult([&] {
            detail::checkedResult(HistoryPath::checkNotUnpublishedRestoreStage(pathForCore.profile, pathForCore.generation));
            auto lease = GenerationLease::acquire(pathForCore, fresh);
            if (!fresh && !detail::privateFileExists(historyFile))
                detail::fail(CoreErrorCode::Unopened, "History is incomplete");
            auto coreStore = CoreStore::open(pathForCore,
                fresh ? CoreOpen::Initialize : CoreOpen::WriteExisting, lease, true, cancel);
            StartupTiming::mark("core_writer_open", bool(coreStore));
            if (!coreStore) coreStore.error().operation = StoreOperation::OpenCore;
            lane.store.emplace(detail::checkedResult(std::move(coreStore)));
            return Startup{lease, detail::checkedResult(lane.store->installation())};
        });
    }, [this, life, core, path = std::move(path), fresh, cancel](auto, auto, Async::Status status, Async::Error error) {
        if (!life || phase != Phase::Starting) return;
        if (status != Async::Status::Ok) return stop(dispatcherError(error));
        if (!*core) return stop(std::move(core->error()));
        auto history = std::make_shared<CoreResult<void>>();
        auto owner = core->value().lease.lock();
        lanes->history.submit(this, {}, [history, path, fresh, core, owner = std::move(owner)](HistoryLane &lane) {
            const auto historyMode = fresh ? HistoryOpen::InitializePair : HistoryOpen::WriteExisting;
            StartupTiming::mark("history_writer_start");
            auto result = HistoryStore::open(path, historyMode, owner, &core->value().installation);
            StartupTiming::mark("history_writer_open", bool(result));
            if (result) {
                lane.store.emplace(std::move(*result));
                lane.reopen = [path, weakOwner = std::weak_ptr<GenerationLease>(owner),
                               partner = core->value().installation]() -> CoreResult<HistoryStore> {
                    auto locked = weakOwner.lock();
                    if (!locked) return std::unexpected(CoreError{CoreErrorCode::Unopened, "Generation lease is unavailable"});
                    return HistoryStore::open(path, HistoryOpen::WriteExisting, std::move(locked), &partner);
                };
            } else {
                if (result.error().operation == StoreOperation::None)
                    result.error().operation = StoreOperation::OpenHistory;
                *history = std::unexpected(std::move(result.error()));
            }
        }, [this, life, history, core, generation = path.core.generation, fresh, cancel]
            (auto, auto, Async::Status second, Async::Error reason) {
            if (!life || phase != Phase::Starting) return;
            if (second != Async::Status::Ok) return stop(dispatcherError(reason));
            if (!*history) return stop(std::move(history->error()));
            struct InitialPair {
                DomainIdentity identity;
                PairedCut cut;
                bool needsFileSummaryBackfill = false;
            };
            auto recovered = std::make_shared<CoreResult<InitialPair>>();
            lanes->pair(this, [recovered, sources = publishedSources, generation, fresh, cancel]
                (CoreStore *store, const PairProtocol::HistoryCall &peer) {
                *recovered = detail::storeResult([&] {
                    if (!store) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
                    PairProtocol::start(*store, peer);
                    StartupTiming::mark("pair_recovered");
                    store->startSourceIndex(sources, generation, cancel);
                    StartupTiming::mark("source_index_ready");
                    const bool needsBackfill = !fresh
                        && detail::checkedResult(store->hasUnbackfilledFileSummaries());
                    StartupTiming::mark("core_summary_probe_done");
                    const auto coreMeta = detail::checkedResult(store->installation());
                    std::string historyOrigin;
                    PairedCut initialCut{};
                    peer([&](HistoryStore &historyStore) {
                        historyOrigin = detail::checkedResult(historyStore.installation()).writerOrigin;
                        initialCut = PairProtocol::cut(*store, historyStore);
                    });
                    return InitialPair{{coreMeta.localGeneration, coreMeta.listener,
                        coreMeta.writerOrigin, std::move(historyOrigin)}, std::move(initialCut), needsBackfill};
                });
            }, [this, life, recovered, core](auto, auto, Async::Status recoveryStatus, const Async::Error &recoveryError) {
                if (!life || phase != Phase::Starting) return;
                if (recoveryStatus != Async::Status::Ok) return stop(dispatcherError(recoveryError));
                if (!*recovered) return stop(std::move(recovered->error()));
                fileSummaryBackfillNeeded = recovered->value().needsFileSummaryBackfill;
                domainIdentity = recovered->value().identity;
                observedCut = recovered->value().cut;
                generationLease = core->value().lease;
                generationLease.lock()->publishReaders();
                phase = Phase::Ready;
                scheduleHistoryIdleClose();
                if (auto callback = std::exchange(opened, {})) callback({});
            });
        });
    });
}

template<class Outcome, class Worker, class Work>
DomainRequest DomainCoordinator::dispatch(Worker &worker, QObject *requester, Work work,
    std::function<void(CoreResult<Outcome>)> reply, unsigned &pending, std::size_t scanBytes,
    std::shared_ptr<bool> invalidated)
{
    Q_ASSERT(!requester || requester->thread() == thread());
    QPointer<QObject> interest(requester ? requester : this);
    auto cancel = std::make_shared<std::atomic_bool>(false);
    auto result = std::make_shared<CoreResult<Outcome>>();
    const bool observing = frontierReceiver && frontierObserver;
    auto coreSnap = observing ? std::make_shared<std::optional<PairProtocol::CoreProgress>>() : nullptr;
    auto historySnap = observing ? std::make_shared<std::optional<PairProtocol::HistoryProgress>>() : nullptr;
    ++pending;
    if (scanBytes) {
        ++pendingScans;
        pendingScanBytes += scanBytes;
    }
    if constexpr (std::is_same_v<Worker, AsyncStoreWorker<HistoryLane>>) {
        markHistoryActive();
    }
    worker.submit(this, {}, [result, cancel, work = std::move(work), coreSnap, historySnap](auto &lane) {
        if constexpr (std::is_same_v<Worker, AsyncStoreWorker<HistoryLane>>) {
            CoreError openError;
            auto *store = lane.ensureOpen(&openError);
            if (store) {
                *result = work(*store, [cancel] { return cancel->load(); });
                if (historySnap) {
                    if (auto progress = detail::storeResult([&] { return PairProtocol::historyProgress(*store); }))
                        *historySnap = std::move(*progress);
                }
            } else {
                *result = std::unexpected(std::move(openError));
            }
        } else {
            if (lane.store) {
                *result = work(*lane.store, [cancel] { return cancel->load(); });
                if (coreSnap) {
                    if (auto progress = detail::storeResult([&] { return PairProtocol::coreProgress(*lane.store); }))
                        *coreSnap = std::move(*progress);
                }
            } else {
                *result = std::unexpected(CoreError{CoreErrorCode::Unopened, "Generation writer lane has failed"});
            }
        }
    }, [this, life = QPointer(this), result, interest, reply = std::move(reply), &pending, scanBytes,
        invalidated = std::move(invalidated), coreSnap, historySnap]
        (auto, auto, Async::Status status, const Async::Error &error) {
        if (!life) return;
        --pending;
        if (scanBytes) {
            --pendingScans;
            pendingScanBytes -= scanBytes;
        }
        if (invalidated && *invalidated) propagationNeeded = true;
        if (coreSnap && *coreSnap) {
            updateCoreProgress(coreSnap->value().coreFrontier, coreSnap->value().admitted,
                coreSnap->value().settled, coreSnap->value().quarantined,
                std::move(coreSnap->value().firstQuarantine));
        }
        if (historySnap && *historySnap)
            updateHistoryProgress(historySnap->value().historyFrontier, historySnap->value().applied);
        if (!life) return;
        if (interest && reply) {
            if (status == Async::Status::Ok) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life) {
            propagate();
            if constexpr (std::is_same_v<Worker, AsyncStoreWorker<HistoryLane>>) {
                scheduleHistoryIdleClose();
            }
        }
    });
    return DomainRequest(cancel);
}

void DomainCoordinator::observeBindingEvidence(QObject *receiver, std::function<void()> observe)
{
    assertFrontend();
    Q_ASSERT(receiver && receiver->thread() == thread());
    bindingReceiver = receiver;
    bindingObserver = std::move(observe);
}

void DomainCoordinator::notifyBindingEvidence()
{
    if (bindingReceiver && bindingObserver) bindingObserver();
}

void DomainCoordinator::observeQueueChanges(QObject *receiver, std::function<void(bool)> observe)
{
    assertFrontend();
    queueReceiver = receiver;
    queueObserver = std::move(observe);
}

void DomainCoordinator::observeSavedQueueInvalidation(QObject *receiver, std::function<void(bool)> observe)
{
    assertFrontend();
    Q_ASSERT(receiver && receiver->thread() == thread());
    savedQueueReceiver = receiver;
    savedQueueObserver = std::move(observe);
}

void DomainCoordinator::notifySavedQueueInvalidation(bool immediate)
{
    if (savedQueueReceiver && savedQueueObserver) savedQueueObserver(immediate);
}

void DomainCoordinator::observePlaylistChanges(QObject *receiver, std::function<void()> observe)
{
    assertFrontend();
    Q_ASSERT(receiver && receiver->thread() == thread());
    playlistReceiver = receiver;
    playlistObserver = std::move(observe);
}

void DomainCoordinator::observeCatalogueChanges(QObject *receiver, std::function<void()> observe)
{
    assertFrontend();
    Q_ASSERT(receiver && receiver->thread() == thread());
    catalogueReceiver = receiver;
    catalogueObserver = std::move(observe);
}

void DomainCoordinator::notifyCatalogueChange()
{
    if (catalogueReceiver && catalogueObserver) catalogueObserver();
}

void DomainCoordinator::observeRatingChanges(QObject *receiver, std::function<void()> observe)
{
    assertFrontend();
    Q_ASSERT(receiver && receiver->thread() == thread());
    ratingReceiver = receiver;
    ratingObserver = std::move(observe);
}

void DomainCoordinator::notifyRatingChange()
{
    if (ratingReceiver && ratingObserver) ratingObserver();
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, CoreCommand command, CoreReply reply,
    QueueProjection projectEnqueue)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    const auto bytes = detail::storeResult([&] { return boundedBytes(command); });
    if (!bytes) return std::unexpected(bytes.error());
    if (*bytes && (pendingScans >= maxPendingScans || *bytes > maxPendingScanBytes - pendingScanBytes))
        return std::unexpected(admissionError(true, true));
    // FIFO preserves frontier fences. At most two scan batches can be
    // ahead of an accepted interactive command.
    auto invalidated = std::make_shared<bool>(false);
    auto unpublished = projectEnqueue ? std::make_shared<CoreCommandOutcome>() : nullptr;
    const auto *observationEdit = std::get_if<AdmitObservationAnnotation>(&command.body);
    const bool affectsBindings = observationEdit || std::holds_alternative<AdmitCatalogue>(command.body)
        || std::holds_alternative<SetOriginTrust>(command.body) || std::holds_alternative<AdmitObservation>(command.body)
        || std::holds_alternative<SplitRatingBinding>(command.body) || std::holds_alternative<ProposeListingLink>(command.body)
        || std::holds_alternative<ReconcileLegacyIdentities>(command.body)
        || std::holds_alternative<AdmitAudioMatch>(command.body)
        || std::holds_alternative<ResolveAudioMatch>(command.body)
        || std::holds_alternative<AdmitAuthorityResolution>(command.body)
        || std::holds_alternative<AdmitAcoustIdCandidates>(command.body)
        || std::holds_alternative<AdmitArtworkObservation>(command.body)
        || std::holds_alternative<AdmitArtworkObservations>(command.body)
        || std::holds_alternative<AdmitListingChromaprint>(command.body);
    const bool affectsRatings = std::holds_alternative<EditLocalRating>(command.body)
        || (observationEdit && std::holds_alternative<RatingEdit>(observationEdit->value))
        || (std::holds_alternative<EditAnnotation>(command.body)
            && std::holds_alternative<RatingEdit>(std::get<EditAnnotation>(command.body).value));
    const QPointer interest(requester ? requester : this);
    reply = [this, life = QPointer(this), interest, reply = std::move(reply), affectsBindings, affectsRatings,
             unpublished, projectEnqueue = std::move(projectEnqueue)](CoreResult<CoreCommandOutcome> result) {
        if (result && !result->replayed) {
            if (affectsBindings && result->changed) notifyBindingEvidence();
            if (life && result->catalogueChanged) notifyCatalogueChange();
            const bool refreshedSnapshots = result->queueChanged && result->queueSnapshotsChanged;
            if (life && affectsRatings && result->changed) notifyRatingChange();
            if (life && result->queueChanged && queueReceiver && queueObserver)
                queueObserver(result->queueSnapshotsChanged);
            if (life && result->playlistChanged && playlistReceiver && playlistObserver) playlistObserver();
            if (life && !refreshedSnapshots && (result->catalogueChanged || (affectsRatings && result->changed)))
                notifySavedQueueInvalidation(affectsRatings);
        }
        if (life && projectEnqueue)
            projectEnqueue(result ? &*result : (unpublished->committedQueueKey.empty() ? nullptr : unpublished.get()));
        if (interest && reply) reply(std::move(result));
    };
    return dispatch<CoreCommandOutcome>(lanes->core, this,
        [command = std::move(command), invalidated, unpublished](CoreStore &store, const std::function<bool()> &stop) {
            return store.execute(command, stop, *invalidated, unpublished.get());
        }, std::move(reply), pendingCore, *bytes, invalidated);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, GenreSettingsEdit edit,
    std::function<void(CoreResult<QString>)> reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    auto bounded = detail::storeResult([&] { detail::boundGenreSettingsEdit(edit); });
    if (!bounded) return std::unexpected(std::move(bounded.error()));
    return dispatch<QString>(lanes->core, requester,
        [edit = std::move(edit)](CoreStore &store, const auto &stop) {
            return store.editGenreSettings(edit, stop);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::submitMpdImport(QObject *requester, MpdCatalogue::Step step,
    std::shared_ptr<const std::atomic_bool> cancelled, std::function<void(CoreResult<bool>)> reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    qsizetype bytes = 0;
    if (const auto *stage = std::get_if<MpdCatalogue::Stage>(&step)) {
        const auto tooLarge = CoreError{CoreErrorCode::ResourceRefused, "MPD batch exceeds the writer limit"};
        if (stage->tracks.size() > MpdCatalogue::batchRows) return std::unexpected(tooLarge);
        for (const auto &track : stage->tracks) {
            bytes += MpdCatalogue::bytes(track);
            if (bytes > MpdCatalogue::batchBytes) return std::unexpected(tooLarge);
        }
    }
    const auto stagedBytes = static_cast<std::size_t>(bytes);
    if (stagedBytes && (pendingScans >= maxPendingScans || stagedBytes > maxPendingScanBytes - pendingScanBytes))
        return std::unexpected(admissionError(true, true));
    return dispatch<bool>(lanes->core, requester,
        [step = std::move(step), cancelled = std::move(cancelled)](CoreStore &store, const auto &stop) {
            return store.applyMpdImport(step, [&] { return (cancelled && cancelled->load()) || stop(); });
        }, std::move(reply), pendingCore, stagedBytes);
}

CoreResult<DomainRequest> DomainCoordinator::finishRatingRetirement(QObject *requester, std::int64_t intent,
    std::string attempt, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, requester,
        [intent, attempt = std::move(attempt)](CoreStore &store, const auto &) {
            return store.finishRatingRetirement(intent, attempt);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::finishRatingCleanup(QObject *requester, std::int64_t intent,
    std::string attempt, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, requester,
        [intent, attempt = std::move(attempt)](CoreStore &store, const auto &) {
            return store.finishRatingCleanup(intent, attempt);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::recordRatingJournal(QObject *requester, RatingMirrorClaim claim,
    QByteArray manifest, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, requester,
        [claim = std::move(claim), manifest = std::move(manifest)](CoreStore &store, const auto &) {
            return store.recordRatingJournal(claim, manifest);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::fenceRatingPublication(QObject *requester, RatingMirrorClaim claim,
    std::function<void()> publish, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, requester,
        [claim = std::move(claim), publish = std::move(publish)](CoreStore &store, const auto &) {
            return store.fenceRatingPublication(claim, publish);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::settleRatingPublication(QObject *requester, std::int64_t intent,
    std::string attempt, RatingIntentState state, bool journal, std::shared_ptr<const RatingPublicationRead> published,
    SettlementReply reply, bool fileModified, std::optional<RatingConflictWitness> conflictWitness)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    auto invalidated = std::make_shared<bool>(false);
    auto captured = std::make_shared<bool>(false);
    Q_ASSERT(!requester || requester->thread() == thread());
    const QPointer interest(requester ? requester : this);
    return dispatch<RatingPublicationSettlement>(lanes->core, this,
        [intent, attempt = std::move(attempt), state, journal, published = std::move(published), invalidated, captured,
            fileModified, conflictWitness = std::move(conflictWitness)]
            (CoreStore &store, const auto &) {
            return store.settleRatingPublication(intent, attempt, state, journal, published.get(), *invalidated, *captured,
                fileModified, conflictWitness);
        }, [this, life = QPointer(this), interest, captured, reply = std::move(reply)](CoreResult<RatingPublicationSettlement> result) {
            if (*captured) {
                notifyBindingEvidence();
                if (life) notifySavedQueueInvalidation(false);
            }
            if (interest && reply) reply(std::move(result));
        }, pendingCore, 0, invalidated);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, ListenCommand command, ListenReply reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    if (command.id.size() > 128 || command.recording.size() > 128
        || command.at.size() > CatalogueBatch::maxRecordBytes || command.source.size() > CatalogueBatch::maxRecordBytes
        || command.display.size() > CatalogueBatch::maxRecordBytes || command.occurrence.size() > 128
        || std::size_t(command.snapshot.size()) > CatalogueBatch::maxRecordBytes)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "Native listen command is too large"});
    Q_ASSERT(!requester || requester->thread() == thread());
    const QPointer interest(requester ? requester : this);
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    const auto stop = [cancelled] { return cancelled->load(); };
    struct Attempt {
        CoreResult<NativeListenOutcome> result;
        bool retryCoreWitness = false;
    };
    auto attempt = std::make_shared<Attempt>();
    const auto append = [command = std::move(command), attempt, stop](HistoryStore &store, bool allowRetry) {
        attempt->result = store.append({command.id, command.recording, command.at, command.source, command.display,
            command.occurrence, command.snapshot, command.association},
            stop, command.expectedFrontier, true, allowRetry ? &attempt->retryCoreWitness : nullptr);
    };
    ++pendingHistory;
    markHistoryActive();
    const auto finish = [this, life = QPointer(this), interest, attempt, reply = std::move(reply)]
        (auto, auto, Async::Status status, const Async::Error &error) {
        if (!life) return;
        --pendingHistory;
        if (status == Async::Status::Ok && attempt->result && observedCut)
            updateHistoryProgress(attempt->result->acceptedFrontier, observedCut->applied);
        if (!life) return;
        if (interest && reply) {
            if (status == Async::Status::Ok) reply(std::move(attempt->result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life) {
            propagate();
            scheduleHistoryIdleClose();
        }
    };
    lanes->history.submit(this, {}, [append, attempt](HistoryLane &lane) {
        CoreError openError;
        if (auto *store = lane.ensureOpen(&openError)) append(*store, true);
        else attempt->result = std::unexpected(std::move(openError));
    }, [this, life = QPointer(this), append, attempt, finish, stop]
        (auto key, auto request, Async::Status status, const Async::Error &error) {
        if (!life) return;
        if (status != Async::Status::Ok || !attempt->retryCoreWitness || phase != Phase::Ready)
            return finish(key, request, status, error);
        // Core may have committed or published while the peer snapshot opened.
        // Retry once with both writers fenced at the same point.
        lanes->pair(this, [append, attempt, stop](CoreStore *core, const PairProtocol::HistoryCall &peer) {
            auto prepared = detail::storeResult([&] {
                detail::checkCancelled(stop);
                if (!core) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
                PairProtocol::publish(*core);
                peer([&](HistoryStore &store) { append(store, false); });
            });
            if (!prepared) attempt->result = std::unexpected(std::move(prepared.error()));
        }, finish);
    });
    return DomainRequest(cancelled);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, RetireNativeListenAssociation command, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    return dispatch<void>(lanes->history, requester,
        [id = std::move(command.listen)](HistoryStore &store, const auto &stop) {
            return store.retireNativeListenAssociation(id, stop);
        }, std::move(reply), pendingHistory);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, HistoryRuntimeRecord event, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    if (event.id.size() > 128 || event.kind.size() > 128 || std::size_t(event.body.size()) > CatalogueBatch::maxRecordBytes)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "History event exceeds the byte limit"});
    return dispatch<void>(lanes->history, requester,
        [event = std::move(event)](HistoryStore &store, const auto &stop) { return store.appendRuntime(event, stop); },
        std::move(reply), pendingHistory);
}

CoreResult<DomainRequest> DomainCoordinator::appendHistoryObservations(QObject *requester, std::vector<CatalogueItem> records,
    std::function<void(CoreResult<HistoryCommit>)> reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    std::size_t remaining = CatalogueBatch::maxBytes;
    for (const auto &record : records) {
        if (record.body.size() > remaining || record.body.size() > CatalogueBatch::maxRecordBytes)
            return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "History observations exceed the byte limit"});
        remaining -= record.body.size();
    }
    return dispatch<HistoryCommit>(lanes->history, requester,
        [records = std::move(records)](HistoryStore &store, const auto &stop) {
            std::vector<HistoryRecord> batch;
            batch.reserve(records.size());
            for (const auto &record : records) batch.push_back({record.kind, record.body});
            return store.appendObservations(batch, stop);
        }, std::move(reply), pendingHistory);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, CrossStoreCommand command, CrossReply reply)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    const bool full = pendingCore >= maxPending || pendingHistory >= maxPending || pendingScans >= maxPendingScans;
    if (phase != Phase::Ready || full) return std::unexpected(admissionError(phase == Phase::Ready, full));
    const auto bytes = detail::storeResult([&] { return boundedBytes(command); });
    if (!bytes) return std::unexpected(bytes.error());
    if (*bytes > maxPendingScanBytes - pendingScanBytes) return std::unexpected(admissionError(true, true));

    auto cancelled = std::make_shared<std::atomic_bool>(false);
    auto result = std::make_shared<CoreResult<CrossStoreOutcome>>();
    auto pairedCut = frontierReceiver && frontierObserver ? std::make_shared<std::optional<PairedCut>>() : nullptr;
    const QPointer interest(requester ? requester : this);
    ++pendingCore;
    ++pendingHistory;
    ++pendingScans;
    pendingScanBytes += *bytes;
    markHistoryActive();
    lanes->pair(this, [command = std::move(command), cancelled, result, pairedCut](CoreStore *core, const PairProtocol::HistoryCall &peer) {
        *result = detail::storeResult([&] {
            if (!core) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
            return PairProtocol::execute(*core, peer, command, [cancelled] { return cancelled->load(); });
        });
        if (core && pairedCut) {
            (void)detail::storeResult([&] {
                peer([&](HistoryStore &historyStore) {
                    *pairedCut = PairProtocol::cut(*core, historyStore);
                });
            });
        }
    }, [this, life = QPointer(this), interest, result, pairedCut, bytes = *bytes, reply = std::move(reply)]
        (auto, auto, Async::Status status, const Async::Error &error) {
        if (!life) return;
        --pendingCore;
        --pendingHistory;
        --pendingScans;
        pendingScanBytes -= bytes;
        if (pairedCut && *pairedCut) updatePairedCut(**pairedCut);
        if (!life) return;
        if (status == Async::Status::Ok && *result && (*result)->coreChanged && !(*result)->replayed) {
            notifyBindingEvidence();
            if (life) notifyCatalogueChange();
            if (life) notifySavedQueueInvalidation(false);
        }
        if (interest && reply) {
            if (status == Async::Status::Ok) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life) {
            propagate();
            scheduleHistoryIdleClose();
        }
    });
    return DomainRequest(cancelled);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, ExportPortable command, ReadReply reply)
{
    return readPair(requester, [command = std::move(command)](const PairedRead &read, const auto &stop) {
        return detail::storeResult([&] { detail::exportPortable(read, command, stop); });
    }, std::move(reply));
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, ImportPortable command, PortableReply reply)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    if (phase != Phase::Ready || importing)
        return std::unexpected(admissionError(phase == Phase::Ready, bool(importing)));
    if (command.ancestors.size() > musicdata::PortableInputLimits{}.ancestors)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "Too many bundle ancestors"});

    const auto cancel = importing = std::make_shared<std::atomic_bool>(false);
    const auto stop = [cancel, external = command.cancelled] {
        return cancel->load() || (external && external->load());
    };
    const QPointer interest(requester ? requester : this);
    const auto disconnect = requester && requester != this
        ? QObject::connect(requester, &QObject::destroyed, this, [cancel] { cancel->store(true); })
        : QMetaObject::Connection{};
    const auto finish = [this, life = QPointer(this), interest, disconnect, reply = std::move(reply)]
        (CoreResult<PortableImportOutcome> result) {
        if (!life) return;
        QObject::disconnect(disconnect);
        importing.reset();
        if (result && !result->replayed) {
            notifyBindingEvidence();
            if (life) notifyCatalogueChange();
            if (life && (result->playlists || result->proposals)) {
                if (playlistReceiver && playlistObserver) playlistObserver();
                if (life && queueReceiver && queueObserver) queueObserver(true);
            } else if (life) {
                notifySavedQueueInvalidation(true);
            }
        }
        if (interest && reply) reply(std::move(result));
        if (life) propagate();
    };

    using Stage = std::unique_ptr<detail::PortableStage>;
    const auto prepared = std::make_shared<CoreResult<Stage>>();
    lanes->reader.submit(this, {}, [prepared, command = std::move(command), stop](ReaderLane &) {
        *prepared = detail::storeResult([&] { return std::make_unique<detail::PortableStage>(command, stop); });
    }, [this, life = QPointer(this), prepared, stop, finish]
        (auto, auto, Async::Status status, const Async::Error &error) {
        if (!life) return;
        if (status != Async::Status::Ok) return finish(std::unexpected(dispatcherError(error)));
        if (!*prepared) return finish(std::unexpected(prepared->error()));
        if (phase != Phase::Ready || stop())
            return finish(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Portable import cancelled"}));
        if (pendingCore >= maxPending || pendingHistory >= maxPending)
            return finish(std::unexpected(admissionError(true, true)));
        ++pendingCore;
        ++pendingHistory;
        markHistoryActive();
        const auto result = std::make_shared<CoreResult<PortableImportOutcome>>();
        const auto pairedCut = frontierReceiver && frontierObserver ? std::make_shared<std::optional<PairedCut>>() : nullptr;
        lanes->pair(this, [prepared, stop, result, pairedCut](CoreStore *core, const PairProtocol::HistoryCall &peer) {
            *result = detail::storeResult([&] {
                if (!core) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
                return PairProtocol::importPortable(*core, peer, *prepared->value(), stop);
            });
            if (core && pairedCut) {
                (void)detail::storeResult([&] {
                    peer([&](HistoryStore &historyStore) {
                        *pairedCut = PairProtocol::cut(*core, historyStore);
                    });
                });
            }
        }, [this, life, result, pairedCut, finish](auto, auto, Async::Status completed, const Async::Error &failed) {
            if (!life) return;
            --pendingCore;
            --pendingHistory;
            if (pairedCut && *pairedCut) updatePairedCut(**pairedCut);
            if (!life) return;
            if (completed == Async::Status::Ok) finish(std::move(*result));
            else finish(std::unexpected(dispatcherError(failed)));
            if (life) scheduleHistoryIdleClose();
        });
    });
    return DomainRequest(cancel);
}

void DomainCoordinator::propagate()
{
    // Idle propagation must not reserve History while an unrelated Core
    // catalogue scan ahead of it is still running. Paired calls drain
    // synchronously at their own reserved point.
    if (phase != Phase::Ready || propagationQueued || !propagationNeeded || pendingCore != 0) return;
    propagationNeeded = false;
    propagationQueued = true;
    markHistoryActive();
    auto pairedCut = frontierReceiver && frontierObserver ? std::make_shared<std::optional<PairedCut>>() : nullptr;
    lanes->pair(this, [pairedCut](CoreStore *core, const PairProtocol::HistoryCall &peer) {
        if (!core) return;
        (void)detail::storeResult([&] {
            PairProtocol::recover(*core, peer);
            if (pairedCut) {
                peer([&](HistoryStore &historyStore) {
                    *pairedCut = PairProtocol::cut(*core, historyStore);
                });
            }
        });
    }, [this, life = QPointer(this), pairedCut](auto, auto, auto, auto) {
        if (!life || phase != Phase::Ready) return;
        propagationQueued = false;
        if (pairedCut && *pairedCut) updatePairedCut(**pairedCut);
        if (life) {
            propagate();
            scheduleHistoryIdleClose();
        }
    });
}

CoreResult<std::vector<std::string>> PairedRead::affectedListens(std::uint64_t sequence,
    std::string_view after, unsigned limit) const
{
    return PairProtocol::effects(history, sequence, after, limit);
}

CoreResult<std::optional<PairOperation>> PairedRead::operation(std::uint64_t sequence) const
{
    return PairProtocol::operation(core, history, sequence);
}

CoreResult<DomainRequest> DomainCoordinator::readPair(QObject *requester, Scan scan, ReadReply reply, FinishRead finish,
    PairReadAccounting accounting)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    if (phase != Phase::Ready)
        return std::unexpected(admissionError(false, false));
    if (reading && pendingReads.size() >= maxPending)
        return std::unexpected(admissionError(true, true));
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    const auto cancelOnDestruction = requester && requester != this
        ? QObject::connect(requester, &QObject::destroyed, this, [cancelled] { cancelled->store(true); })
        : QMetaObject::Connection{};
    PendingRead entry{QPointer<QObject>(requester ? requester : this), requester != nullptr,
        cancelOnDestruction, cancelled, std::move(scan), std::move(reply), std::move(finish), accounting};
    if (reading) {
        pendingReads.push_back(std::move(entry));
    } else {
        startReadPair(std::move(entry));
    }
    return DomainRequest(cancelled);
}

void DomainCoordinator::startReadPair(PendingRead entry)
{
    reading = entry.cancelled;
    markHistoryActive();
    const auto stop = [cancelled = entry.cancelled] { return cancelled->load(); };
    using ReadClock = std::chrono::steady_clock;
    const auto start = ReadClock::now();
    auto fence = std::make_shared<ReadFence>();
    auto drained = fence->drained.get_future().share();
    auto pinned = fence->pinned.get_future().share();
    auto resumed = fence->resumed.get_future().share();
    auto result = std::make_shared<CoreResult<PairedCut>>();
    lanes->pair(this, [fence, pinned, stop](CoreStore *core, const PairProtocol::HistoryCall &peer) {
        try {
            fence->drained.set_value(detail::storeResult([&] {
                if (!core) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
                if (stop()) detail::fail(CoreErrorCode::Cancelled, "Paired read cancelled");
                PairProtocol::recover(*core, peer, stop);
            }));
        } catch (...) {
            fence->drained.set_exception(std::current_exception());
        }
        pinned.wait();
    }, {}, [fence] { fence->resumed.set_value(); });
    lanes->reader.submit(this, {}, [path = selected, owner = generationLease.lock(), fence,
        drained, resumed, scan = std::move(entry.scan), finish = std::move(entry.finish), stop, result, start,
        accounting = entry.accounting](ReaderLane &) {
        struct Unpin {
            ReadFence &fence;
            void release() { fence.releasePin(); }
            ~Unpin() { release(); }
        } unpin{*fence};
        *result = detail::storeResult([&] {
            if (!drained.get()) throw detail::Failure{drained.get().error()};
            if (!owner) detail::fail(CoreErrorCode::Unopened, "Paired read requires the generation owner");
            if (stop()) detail::fail(CoreErrorCode::Cancelled, "Paired read cancelled");
            const auto cut = [&] {
                const auto pinStart = ReadClock::now();
                const auto core = detail::checkedResult(CoreStore::open(path.core));
                const auto history = detail::checkedResult(HistoryStore::open(path));
                const auto position = PairProtocol::cut(core, history);
                std::optional<PairedWalBytes> wal;
                if (accounting == PairReadAccounting::WalGrowth) {
                    wal = PairedWalBytes{detail::walFileBytes(path.core.file.string() + "-wal"),
                        detail::walFileBytes(path.file.string() + "-wal")};
                }
                const PairedReadTiming timing{pinStart - start, ReadClock::now() - pinStart, pinStart, wal};
                unpin.release();
                resumed.wait();
                if (stop()) detail::fail(CoreErrorCode::Cancelled, "Paired read cancelled");
                if (scan) {
                    const auto scanned = scan(PairedRead(core, history, position, timing), stop);
                    if (!scanned) throw detail::Failure{scanned.error()};
                }
                return position;
            }();
            if (stop()) detail::fail(CoreErrorCode::Cancelled, "Paired read cancelled");
            if (finish) {
                const auto finished = finish(cut, stop);
                if (!finished) throw detail::Failure{finished.error()};
            }
            return cut;
        });
    }, [this, life = QPointer(this), interest = entry.interest, result, fence,
        cancelOnDestruction = entry.cancelOnDestruction, reply = std::move(entry.reply)]
        (auto, auto, Async::Status status, const Async::Error &error) {
        fence->releasePin();
        if (!life) return;
        QObject::disconnect(cancelOnDestruction);
        reading.reset();
        if (status == Async::Status::Ok && *result) updatePairedCut(**result);
        if (!life) return;
        if (interest && reply) {
            if (status == Async::Status::Ok) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life) {
            drainPendingReads();
            scheduleHistoryIdleClose();
        }
    });
}

void DomainCoordinator::drainPendingReads()
{
    const QPointer life(this);
    while (life && phase == Phase::Ready && !reading && !pendingReads.empty()) {
        auto next = std::move(pendingReads.front());
        pendingReads.pop_front();
        if (next.cancelled->load() || (next.hasRequester && !next.interest)) {
            QObject::disconnect(next.cancelOnDestruction);
            if (next.interest && next.reply)
                next.reply(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Paired read cancelled"}));
            continue;
        }
        startReadPair(std::move(next));
        break;
    }
}

void DomainCoordinator::flush(QObject *requester, std::function<void(bool)> done)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    QPointer<QObject> interest(requester ? requester : this);
    if (phase != Phase::Ready) {
        QTimer::singleShot(0, this, [interest, done = std::move(done)] { if (interest && done) done(false); });
        return;
    }
    auto remaining = std::make_shared<int>(2);
    auto success = std::make_shared<bool>(true);
    const auto acknowledge = [interest, remaining, success, done = std::move(done)](bool ok) {
        *success &= ok;
        if (--*remaining == 0 && interest && done) done(*success);
    };
    lanes->core.flush(this, acknowledge);
    lanes->history.flush(this, acknowledge);
}

void DomainCoordinator::backfillFileSummaries(QObject *requester, unsigned limit,
    std::function<void(CoreResult<std::size_t>)> reply)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    QPointer<QObject> interest(requester ? requester : this);
    if (phase != Phase::Ready || limit == 0 || !fileSummaryBackfillNeeded) {
        if (reply) {
            QTimer::singleShot(0, this, [interest, reply = std::move(reply)] {
                if (interest) reply(std::size_t{0});
            });
        }
        return;
    }
    if (pendingCore > 0) {
        if (reply) {
            QTimer::singleShot(0, this, [interest, reply = std::move(reply)] {
                if (interest) reply(std::unexpected(CoreError{CoreErrorCode::Busy, "Core lane busy"}));
            });
        }
        return;
    }
    const QPointer self(this);
    dispatch<std::size_t>(lanes->core, requester,
        [limit](CoreStore &store, const std::function<bool()> &cancelled) {
            auto res = store.backfillFileSummaries(limit, cancelled);
            if (!res || *res < limit) {
                store.shrinkMemory();
                AllocatorTuning::reclaimUnusedMemory();
            }
            return res;
        }, [self, limit, reply = std::move(reply)](CoreResult<std::size_t> result) mutable {
            if (self && result && *result < limit) self->fileSummaryBackfillNeeded = false;
            if (reply) reply(std::move(result));
        }, pendingCore);
}

void DomainCoordinator::releaseIdleMemory()
{
    assertFrontend();
    if (phase != Phase::Ready) return;
    lanes->core.forEachLane([](CoreLane &lane) {
        if (lane.store) lane.store->shrinkMemory();
        AllocatorTuning::reclaimUnusedMemory();
    });
    const bool historyIdle = pendingHistory == 0 && !propagationQueued && !reading && !importing;
    const auto expectedEpoch = historyActivityEpoch->load(std::memory_order_relaxed);
    lanes->history.forEachLane([epoch = historyActivityEpoch, expectedEpoch, historyIdle](HistoryLane &lane) {
        if (historyIdle && epoch->load(std::memory_order_relaxed) == expectedEpoch) {
            lane.closeIdle();
        } else if (lane.store) {
            lane.store->shrinkMemory();
        }
        AllocatorTuning::reclaimUnusedMemory();
    });
}

void DomainCoordinator::close(std::function<void()> done)
{
    assertFrontend();
    if (phase == Phase::Closed) {
        if (done) QTimer::singleShot(0, this, std::move(done));
        return;
    }
    if (done) closeCallbacks.push_back(std::move(done));
    if (phase == Phase::Ready) {
        // A write can have committed before its frontend notification.
        // Queue the final drain behind every admitted call on both lanes.
        lanes->pair(this, [](CoreStore *store, const PairProtocol::HistoryCall &peer) {
            if (store) (void) detail::storeResult([&] { PairProtocol::recover(*store, peer); });
        });
    }
    if (phase != Phase::Closing) stop(openingError);
}

void DomainCoordinator::stop(CoreError reason)
{
    historyIdleTimer.stop();
    phase = Phase::Closing;
    openingCancelled->store(true);
    if (reading) reading->store(true);
    if (importing) importing->store(true);
    auto queued = std::exchange(pendingReads, {});
    for (auto &entry : queued) {
        QObject::disconnect(entry.cancelOnDestruction);
        entry.cancelled->store(true);
    }
    openingError = std::move(reason);
    stoppingLanes = 3;
    const auto stopped = [this, life = QPointer(this)] { if (life) laneStopped(); };
    lanes->core.stop(stopped);
    lanes->history.stop(stopped);
    lanes->reader.stop(stopped);
    if (!destroying) {
        const QPointer life(this);
        for (auto &entry : queued) {
            if (!life) break;
            if (entry.interest && entry.reply)
                entry.reply(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Paired read cancelled"}));
        }
    }
}

void DomainCoordinator::laneStopped()
{
    if (--stoppingLanes != 0) return;
    phase = Phase::Closed;
    const QPointer guard(this);
    auto callbacks = std::exchange(closeCallbacks, {});
    if (auto callback = std::exchange(opened, {})) callback(std::unexpected(openingError));
    for (auto &callback : callbacks)
        if (guard && callback) callback();
}

}
