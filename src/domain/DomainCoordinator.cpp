#include "domain/DomainCoordinator.h"
#include "core/StartupTiming.h"
#include "domain/CheckpointGenreSettings.h"
#include "domain/CorePlaylists.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"
#include "domain/FilePlacementsSql.h"

#include "core/AllocatorTuning.h"
#include "native/EventLoop.h"
#include "native/Utf8.h"
#include "domain/CoreSql.h"
#include "domain/GenerationLease.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "domain/PortableExport.h"
#include "domain/SourceIndexWriter.h"

#include <algorithm>
#include <cassert>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <future>
#include <limits>
#include <mutex>
#include <linux/ioprio.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <thread>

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
    bool open(std::string &) const { return true; }
};

using CoreLane = WriterLane<CoreStore>;

struct HistoryLane {
    std::optional<HistoryStore> store;
    std::function<CoreResult<HistoryStore>()> reopen;
    bool open(std::string &) const { return true; }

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

struct ReaderLane { bool open(std::string &) const { return true; } };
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

CoreError dispatcherError(const std::optional<CoreError> &error)
{
    return error.value_or(CoreError{CoreErrorCode::Storage, "Storage operation failed"});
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
        constexpr std::size_t limit = 256 * 1024;
        if (!native::isValidUtf8(tags.path) || !native::isValidUtf8(tags.codec))
            detail::fail(CoreErrorCode::Rejected, "Malformed file capture text");
        if (tags.archive.size() > limit || tags.archiveSize > static_cast<std::int64_t>(limit)
            || tags.path.size() > 4096 || tags.codec.size() > 4096)
            detail::fail(CoreErrorCode::ResourceRefused, "File capture exceeds the admission limit");
        std::size_t contentBytes = 0;
        if (const auto &proof = capture->content) {
            for (const auto &field : proof->description()) contentBytes += field.size();
            if (contentBytes > limit)
                detail::fail(CoreErrorCode::ResourceRefused, "File proof description exceeds the admission limit");
        }
        return contentBytes + captureBytes(capture->target) + tags.archive.size()
            + 2 * (tags.path.size() + tags.codec.size());
    }
    if (const auto *adHoc = std::get_if<AdmitAdHocLocalFile>(&command.body)) {
        detail::checkScanPath(adHoc->nativePath, true);
        if (!adHoc->witness.signature.mtimeNanoseconds)
            detail::fail(CoreErrorCode::Rejected, "Ad-hoc file witness lacks nanosecond timestamp");
        const auto &tags = adHoc->tags;
        constexpr std::size_t limit = 256 * 1024;
        if (!native::isValidUtf8(tags.path) || !native::isValidUtf8(tags.codec))
            detail::fail(CoreErrorCode::Rejected, "Malformed ad-hoc file capture text");
        if (tags.archive.size() > limit || tags.archiveSize < 0 || tags.archiveSize > static_cast<std::int64_t>(limit)
            || tags.path.size() > 4096 || tags.codec.size() > 4096)
            detail::fail(CoreErrorCode::ResourceRefused, "Ad-hoc file capture exceeds the admission limit");
        std::size_t bytes = 1 + adHoc->nativePath.size() + tags.archive.size()
            + 2 * (tags.path.size() + tags.codec.size());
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
    if (const auto *album = std::get_if<RateReleases>(&command.body)) {
        boundedCoordinate(album->listener);
        if (album->releases.empty() || album->releases.size() > CatalogueBatch::maxRecords)
            detail::fail(CoreErrorCode::ResourceRefused, "Invalid release count for an album rating");
        for (const auto &release : album->releases) boundedCoordinate(release);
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
    } else if (const auto *carry = std::get_if<CarryLegacyFiles>(&command.body)) {
        if (carry->evidence.empty() || carry->evidence.size() > CarryLegacyFiles::maxBatchSize
            || carry->enabledRoots.empty() || carry->enabledRoots.size() > maxBindingRoots)
            detail::fail(CoreErrorCode::ResourceRefused, "The older library files exceed their batch limit");
        std::size_t bytes = 1;
        for (const auto &root : carry->enabledRoots) {
            detail::checkScanPath(root, true);
            bytes += root.size();
        }
        for (const auto &id : carry->evidence) {
            boundedCoordinate(id);
            bytes += id.size();
        }
        return bytes;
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

template<class Lane>
class NativeStoreLane final {
public:
    using Completion = std::function<void(std::optional<CoreError>)>;

    NativeStoreLane(muzaiten::native::EventLoop &ownerLoop, const char *threadName)
        : m_ownerLoop(&ownerLoop)
    {
        m_thread = std::jthread([this, threadName]() {
            ::pthread_setname_np(::pthread_self(), threadName);
            m_workerLoop.run();
            m_lane.reset();
            std::vector<std::function<void()>> callbacks;
            {
                std::scoped_lock lock(m_mutex);
                m_stopped = true;
                callbacks = std::move(m_stopCallbacks);
            }
            if (!callbacks.empty()) {
                m_ownerLoop->post([callbacks = std::move(callbacks)]() mutable {
                    for (auto &cb : callbacks) {
                        if (cb) cb();
                    }
                });
            }
        });
    }

    ~NativeStoreLane()
    {
        stop();
        join();
    }

    void join()
    {
        if (m_thread.joinable() && std::this_thread::get_id() != m_thread.get_id()) {
            m_thread.join();
        }
    }

    void submit(std::function<void(Lane &)> work, Completion done)
    {
        bool isStopping = false;
        {
            std::scoped_lock lock(m_mutex);
            isStopping = m_stopping || m_stopped;
        }
        auto *ownerLoop = m_ownerLoop;
        auto deliver = [ownerLoop, done = std::move(done)](std::optional<CoreError> error) mutable {
            if (!done) return;
            ownerLoop->post([done = std::move(done), error = std::move(error)]() mutable {
                done(std::move(error));
            });
        };
        if (isStopping) {
            deliver(CoreError{CoreErrorCode::Cancelled, "Storage worker is stopped"});
            return;
        }
        m_workerLoop.post([this, work = std::move(work), deliver = std::move(deliver)]() mutable {
            try {
                if (!m_lane) m_lane = std::make_unique<Lane>();
                std::string error;
                if (!m_lane->open(error)) {
                    m_lane.reset();
                    m_failed = true;
                    deliver(CoreError{CoreErrorCode::Storage,
                                      error.empty() ? "Storage could not be opened" : std::move(error)});
                    return;
                }
                work(*m_lane);
                m_failed = false;
                deliver(std::nullopt);
            } catch (const std::exception &error) {
                m_lane.reset();
                m_failed = true;
                deliver(CoreError{CoreErrorCode::Storage, error.what()});
            } catch (...) {
                m_lane.reset();
                m_failed = true;
                deliver(CoreError{CoreErrorCode::Storage, "Storage operation failed"});
            }
        });
    }

    void forEachLane(std::function<void(Lane &)> work)
    {
        if (!work) return;
        {
            std::scoped_lock lock(m_mutex);
            if (m_stopping || m_stopped) return;
        }
        m_workerLoop.post([this, work = std::move(work)]() mutable {
            if (m_lane) work(*m_lane);
        });
    }

    void flush(std::function<void(bool)> done)
    {
        if (!done) return;
        bool isStopping = false;
        {
            std::scoped_lock lock(m_mutex);
            isStopping = m_stopping || m_stopped;
        }
        auto *ownerLoop = m_ownerLoop;
        if (isStopping) {
            ownerLoop->post([done = std::move(done)]() mutable { done(false); });
            return;
        }
        m_workerLoop.post([this, ownerLoop, done = std::move(done)]() mutable {
            const bool ok = !m_failed;
            ownerLoop->post([ok, done = std::move(done)]() mutable { done(ok); });
        });
    }

    void stop(std::function<void()> done = {})
    {
        bool alreadyStopped = false;
        bool firstStop = false;
        {
            std::scoped_lock lock(m_mutex);
            alreadyStopped = m_stopped;
            if (!alreadyStopped && done) m_stopCallbacks.push_back(std::move(done));
            if (!m_stopping && !m_stopped) {
                m_stopping = true;
                firstStop = true;
            }
        }
        if (alreadyStopped) {
            if (done) m_ownerLoop->post(std::move(done));
            return;
        }
        if (firstStop) {
            m_workerLoop.post([this]() {
                m_lane.reset();
                m_workerLoop.quit();
            });
        }
    }

private:
    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    muzaiten::native::EventLoop m_workerLoop;
    std::unique_ptr<Lane> m_lane;
    bool m_failed = false;
    std::mutex m_mutex;
    bool m_stopping = false;
    bool m_stopped = false;
    std::vector<std::function<void()>> m_stopCallbacks;
    std::jthread m_thread;
};

}

// The calling thread leaves the processor and the disk to all others.
static void giveWay()
{
    (void)::setpriority(PRIO_PROCESS, 0, 19);
    (void)::syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0));
}

struct DomainCoordinator::RuntimeEvents {
    struct Entry {
        std::uint64_t serial;
        std::uint64_t batch;
        HistoryRuntimeRecord event;
        std::shared_ptr<std::atomic_bool> cancelled;
        muzaiten::native::AliveToken interest;
        Ready reply;
        CoreResult<void> result = {};
    };

    std::vector<Entry> take(std::uint64_t batch, std::uint64_t through = std::numeric_limits<std::uint64_t>::max())
    {
        const std::scoped_lock lock(mutex);
        // Events of an earlier batch are still here when their task could not open
        // the store. They stay for that task's completion, because this batch may
        // be behind a flush.
        const auto begin = std::ranges::find_if(waiting, [&](const Entry &entry) { return entry.batch >= batch; });
        const auto end = std::find_if(begin, waiting.end(),
            [&](const Entry &entry) { return entry.batch > batch || entry.serial > through; });
        std::vector<Entry> taken(std::make_move_iterator(begin), std::make_move_iterator(end));
        waiting.erase(begin, end);
        return taken;
    }

    std::mutex mutex;
    std::deque<Entry> waiting;
    std::uint64_t serial = 0; // frontend only
    std::uint64_t batch = 0; // frontend only
    std::uint64_t activity = 0; // frontend only, the History activity after the last event
    std::size_t bytes = 0; // frontend only
};

struct DomainCoordinator::Lanes {
    explicit Lanes(muzaiten::native::EventLoop &ownerLoop)
        : core(ownerLoop, "mzt-core-lane")
        , history(ownerLoop, "mzt-hist-lane")
        , reader(ownerLoop, "mzt-read-lane")
        , stage(ownerLoop, "mzt-stage-lane")
    {}

    ~Lanes()
    {
        core.stop();
        history.stop();
        reader.stop();
        stage.stop();
        core.join();
        history.join();
        reader.join();
        stage.join();
    }

    void pair(std::function<void(CoreStore *, const PairProtocol::HistoryCall &)> work,
        NativeStoreLane<CoreLane>::Completion done = {}, std::function<void()> released = {})
    {
        auto window = std::make_shared<HistoryWindow>();
        history.submit([window](HistoryLane &lane) {
            window->serve(lane);
        }, {});
        core.submit([window, work = std::move(work), released = std::move(released)](CoreLane &lane) {
            struct Release {
                HistoryWindow &window;
                const std::function<void()> &released;
                ~Release() { window.finish(); if (released) released(); }
            } release{*window, released};
            work(lane.store ? &*lane.store : nullptr, [&](auto call) { window->run(std::move(call)); });
        }, std::move(done));
    }

    NativeStoreLane<CoreLane> core;
    NativeStoreLane<HistoryLane> history;
    NativeStoreLane<ReaderLane> reader;
    // Import files are staged apart from paired reads, which hold both writers
    // until the reader lane has pinned its snapshots.
    NativeStoreLane<ReaderLane> stage;
    // A copy of the library reads for minutes, while other paired reads answer
    // a listener. Each copy has a new thread, because a thread that has lowered
    // its priority cannot raise it again to pin the next snapshot.
    std::unique_ptr<NativeStoreLane<ReaderLane>> copier;
};

DomainCoordinator::DomainCoordinator(HistoryPath path, DomainOpen mode, Ready ready,
                                     muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_frontendThread(std::this_thread::get_id())
    , lanes(std::make_unique<Lanes>(*m_loop))
    , runtimeEvents(std::make_shared<RuntimeEvents>())
    , selected(path)
    , publishedSources(std::make_shared<detail::PublishedSources>())
    , opened(std::move(ready))
    , historyIdleTimer(*m_loop)
    , historyIdleCloseMs(resolveHistoryIdleCloseMs())
    , walRetryTimer(*m_loop)
{
    historyIdleTimer.setSingleShot(true);
    historyIdleTimer.onTimeout([this]() { closeIdleHistory(); });
    walRetryTimer.setSingleShot(true);
    walRetryTimer.onTimeout([this]() {
        propagationNeeded = true;
        propagate();
    });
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
        || pendingHistory > 0 || pendingEvents > 0 || propagationQueued || reading || copying || importing) {
        return;
    }
    historyIdleTimer.start(historyIdleCloseMs);
}

void DomainCoordinator::closeIdleHistory()
{
    if (phase != Phase::Ready || pendingHistory > 0 || pendingEvents > 0 || propagationQueued || reading || copying || importing)
        return;
    const auto expectedEpoch = historyActivityEpoch->load(std::memory_order_relaxed);
    lanes->history.submit([epoch = historyActivityEpoch, expectedEpoch](HistoryLane &lane) {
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
    m_alive.invalidate();
    lanes.reset();
}

void DomainCoordinator::assertFrontend() const
{
    assert(std::this_thread::get_id() == m_frontendThread);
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

void DomainCoordinator::observeDurableFrontiers(muzaiten::native::AliveToken receiver, std::function<void(const PairedCut &)> observe)
{
    assertFrontend();
    frontierReceiver = std::move(receiver);
    frontierObserver = std::move(observe);
}

void DomainCoordinator::notifyFrontiers()
{
    if (phase == Phase::Ready && observedCut && frontierReceiver.alive() && frontierObserver)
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
    const auto life = m_alive.token();
    const bool fresh = mode == DomainOpen::InitializePair;
    const auto cancel = [flag = openingCancelled] { return flag->load(); };
    lanes->core.submit([core, pathForCore, historyFile, fresh, cancel](CoreLane &lane) {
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
    }, [this, life, core, path = std::move(path), fresh, cancel](std::optional<CoreError> error) {
        if (!life.alive() || phase != Phase::Starting) return;
        if (error) return stop(dispatcherError(error));
        if (!*core) return stop(std::move(core->error()));
        auto history = std::make_shared<CoreResult<void>>();
        auto owner = core->value().lease.lock();
        lanes->history.submit([history, path, fresh, core, owner = std::move(owner)](HistoryLane &lane) {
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
                    return HistoryStore::open(path, HistoryOpen::ResumeWriter, std::move(locked), &partner);
                };
                HistoryStore::keepWriterResumable(path, owner);
            } else {
                if (result.error().operation == StoreOperation::None)
                    result.error().operation = StoreOperation::OpenHistory;
                *history = std::unexpected(std::move(result.error()));
            }
        }, [this, life, history, core, generation = path.core.generation, fresh, cancel]
            (std::optional<CoreError> reason) {
            if (!life.alive() || phase != Phase::Starting) return;
            if (reason) return stop(dispatcherError(reason));
            if (!*history) return stop(std::move(history->error()));
            struct InitialPair {
                DomainIdentity identity;
                PairedCut cut;
                bool needsFileSummaryBackfill = false;
            };
            auto recovered = std::make_shared<CoreResult<InitialPair>>();
            lanes->pair([recovered, sources = publishedSources, generation, fresh, cancel]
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
            }, [this, life, recovered, core](std::optional<CoreError> recoveryError) {
                if (!life.alive() || phase != Phase::Starting) return;
                if (recoveryError) return stop(dispatcherError(recoveryError));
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
DomainRequest DomainCoordinator::dispatch(Worker &worker, muzaiten::native::AliveToken requester, Work work,
    std::function<void(CoreResult<Outcome>)> reply, unsigned &pending, std::size_t scanBytes,
    std::shared_ptr<bool> invalidated)
{
    const auto interest = resolveInterest(requester);
    auto cancel = std::make_shared<std::atomic_bool>(false);
    auto result = std::make_shared<CoreResult<Outcome>>();
    const bool observing = frontierReceiver.alive() && frontierObserver;
    auto coreSnap = observing ? std::make_shared<std::optional<PairProtocol::CoreProgress>>() : nullptr;
    auto historySnap = observing ? std::make_shared<std::optional<PairProtocol::HistoryProgress>>() : nullptr;
    ++pending;
    if (scanBytes) {
        ++pendingScans;
        pendingScanBytes += scanBytes;
    }
    if constexpr (std::is_same_v<Worker, NativeStoreLane<HistoryLane>>) {
        markHistoryActive();
    }
    worker.submit([result, cancel, work = std::move(work), coreSnap, historySnap,
                   coreEpoch = coreCommitEpochCounter](auto &lane) {
        if constexpr (std::is_same_v<Worker, NativeStoreLane<HistoryLane>>) {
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
                coreEpoch->fetch_add(1, std::memory_order_release);
                if (coreSnap) {
                    if (auto progress = detail::storeResult([&] { return PairProtocol::coreProgress(*lane.store); }))
                        *coreSnap = std::move(*progress);
                }
            } else {
                *result = std::unexpected(CoreError{CoreErrorCode::Unopened, "Generation writer lane has failed"});
            }
        }
    }, [this, life = m_alive.token(), result, interest, reply = std::move(reply), &pending, scanBytes,
        invalidated = std::move(invalidated), coreSnap, historySnap]
        (std::optional<CoreError> error) {
        if (!life.alive()) return;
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
        if (!life.alive()) return;
        if (interest.alive() && reply) {
            if (!error) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life.alive()) {
            propagate();
            if constexpr (std::is_same_v<Worker, NativeStoreLane<HistoryLane>>) {
                scheduleHistoryIdleClose();
            }
        }
    });
    return DomainRequest(cancel);
}

void DomainCoordinator::observeBindingEvidence(muzaiten::native::AliveToken receiver, std::function<void()> observe)
{
    assertFrontend();
    bindingReceiver = std::move(receiver);
    bindingObserver = std::move(observe);
}

void DomainCoordinator::notifyBindingEvidence()
{
    if (bindingReceiver.alive() && bindingObserver) bindingObserver();
}

void DomainCoordinator::observeQueueChanges(muzaiten::native::AliveToken receiver, std::function<void(bool)> observe)
{
    assertFrontend();
    queueReceiver = std::move(receiver);
    queueObserver = std::move(observe);
}

void DomainCoordinator::observeSavedQueueInvalidation(muzaiten::native::AliveToken receiver, std::function<void(bool)> observe)
{
    assertFrontend();
    savedQueueReceiver = std::move(receiver);
    savedQueueObserver = std::move(observe);
}

void DomainCoordinator::notifySavedQueueInvalidation(bool immediate)
{
    if (savedQueueReceiver.alive() && savedQueueObserver) savedQueueObserver(immediate);
}

void DomainCoordinator::observePlaylistChanges(muzaiten::native::AliveToken receiver, std::function<void()> observe)
{
    assertFrontend();
    playlistReceiver = std::move(receiver);
    playlistObserver = std::move(observe);
}

void DomainCoordinator::observeCatalogueChanges(muzaiten::native::AliveToken receiver, std::function<void()> observe)
{
    assertFrontend();
    catalogueReceiver = std::move(receiver);
    catalogueObserver = std::move(observe);
}

void DomainCoordinator::notifyCatalogueChange()
{
    if (catalogueReceiver.alive() && catalogueObserver) catalogueObserver();
}

void DomainCoordinator::observeRatingChanges(muzaiten::native::AliveToken receiver, std::function<void()> observe)
{
    assertFrontend();
    ratingReceiver = std::move(receiver);
    ratingObserver = std::move(observe);
}

void DomainCoordinator::notifyRatingChange()
{
    if (ratingReceiver.alive() && ratingObserver) ratingObserver();
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, CoreCommand command, CoreReply reply,
    QueueProjection projectEnqueue)
{
    assertFrontend();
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
        || std::holds_alternative<RateReleases>(command.body)
        || (observationEdit && std::holds_alternative<RatingEdit>(observationEdit->value))
        || (std::holds_alternative<EditAnnotation>(command.body)
            && std::holds_alternative<RatingEdit>(std::get<EditAnnotation>(command.body).value));
    const auto interest = resolveInterest(requester);
    reply = [this, life = m_alive.token(), interest, reply = std::move(reply), affectsBindings, affectsRatings,
             unpublished, projectEnqueue = std::move(projectEnqueue)](CoreResult<CoreCommandOutcome> result) {
        if (result && !result->replayed) {
            if (affectsBindings && result->changed) notifyBindingEvidence();
            if (life.alive() && result->catalogueChanged) notifyCatalogueChange();
            const bool refreshedSnapshots = result->queueChanged && result->queueSnapshotsChanged;
            if (life.alive() && affectsRatings && result->changed) notifyRatingChange();
            if (life.alive() && result->queueChanged && queueReceiver.alive() && queueObserver)
                queueObserver(result->queueSnapshotsChanged);
            if (life.alive() && result->playlistChanged && playlistReceiver.alive() && playlistObserver) playlistObserver();
            if (life.alive() && !refreshedSnapshots && (result->catalogueChanged || (affectsRatings && result->changed)))
                notifySavedQueueInvalidation(affectsRatings);
        }
        if (life.alive() && projectEnqueue)
            projectEnqueue(result ? &*result : (unpublished->committedQueueKey.empty() ? nullptr : unpublished.get()));
        if (interest.alive() && reply) reply(std::move(result));
    };
    return dispatch<CoreCommandOutcome>(lanes->core, m_alive.token(),
        [command = std::move(command), invalidated, unpublished](CoreStore &store, const std::function<bool()> &stop) {
            return store.execute(command, stop, *invalidated, unpublished.get());
        }, std::move(reply), pendingCore, *bytes, invalidated);
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, GenreSettingsEdit edit,
    std::function<void(CoreResult<std::string>)> reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    auto bounded = detail::storeResult([&] { detail::boundGenreSettingsEdit(edit); });
    if (!bounded) return std::unexpected(std::move(bounded.error()));
    return dispatch<std::string>(lanes->core, std::move(requester),
        [edit = std::move(edit)](CoreStore &store, const auto &stop) {
            return store.editGenreSettings(edit, stop);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::submitMpdImport(muzaiten::native::AliveToken requester, MpdCatalogue::Step step,
    std::shared_ptr<const std::atomic_bool> cancelled, std::function<void(CoreResult<bool>)> reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    std::size_t bytes = 0;
    if (const auto *stage = std::get_if<MpdCatalogue::Stage>(&step)) {
        const auto tooLarge = CoreError{CoreErrorCode::ResourceRefused, "MPD batch exceeds the writer limit"};
        if (stage->tracks.size() > MpdCatalogue::batchRows) return std::unexpected(tooLarge);
        for (const auto &track : stage->tracks) {
            bytes += MpdCatalogue::bytes(track);
            if (bytes > MpdCatalogue::batchBytes) return std::unexpected(tooLarge);
        }
    }
    const auto stagedBytes = bytes;
    if (stagedBytes && (pendingScans >= maxPendingScans || stagedBytes > maxPendingScanBytes - pendingScanBytes))
        return std::unexpected(admissionError(true, true));
    return dispatch<bool>(lanes->core, std::move(requester),
        [step = std::move(step), cancelled = std::move(cancelled)](CoreStore &store, const auto &stop) {
            return store.applyMpdImport(step, [&] { return (cancelled && cancelled->load()) || stop(); });
        }, std::move(reply), pendingCore, stagedBytes);
}

CoreResult<DomainRequest> DomainCoordinator::finishRatingRetirement(muzaiten::native::AliveToken requester, std::int64_t intent,
    std::string attempt, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, std::move(requester),
        [intent, attempt = std::move(attempt)](CoreStore &store, const auto &) {
            return store.finishRatingRetirement(intent, attempt);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::finishRatingCleanup(muzaiten::native::AliveToken requester, std::int64_t intent,
    std::string attempt, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, std::move(requester),
        [intent, attempt = std::move(attempt)](CoreStore &store, const auto &) {
            return store.finishRatingCleanup(intent, attempt);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::recordRatingJournal(muzaiten::native::AliveToken requester, RatingMirrorClaim claim,
    std::string manifest, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, std::move(requester),
        [claim = std::move(claim), manifest = std::move(manifest)](CoreStore &store, const auto &) {
            return store.recordRatingJournal(claim, manifest);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::fenceRatingPublication(muzaiten::native::AliveToken requester, RatingMirrorClaim claim,
    std::function<void()> publish, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    return dispatch<void>(lanes->core, std::move(requester),
        [claim = std::move(claim), publish = std::move(publish)](CoreStore &store, const auto &) {
            return store.fenceRatingPublication(claim, publish);
        }, std::move(reply), pendingCore);
}

CoreResult<DomainRequest> DomainCoordinator::settleRatingPublication(muzaiten::native::AliveToken requester, std::int64_t intent,
    std::string attempt, RatingIntentState state, bool journal, std::shared_ptr<const RatingPublicationRead> published,
    SettlementReply reply, bool fileModified, std::optional<RatingConflictWitness> conflictWitness)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    auto invalidated = std::make_shared<bool>(false);
    auto captured = std::make_shared<bool>(false);
    const auto interest = resolveInterest(requester);
    return dispatch<RatingPublicationSettlement>(lanes->core, m_alive.token(),
        [intent, attempt = std::move(attempt), state, journal, published = std::move(published), invalidated, captured,
            fileModified, conflictWitness = std::move(conflictWitness)]
            (CoreStore &store, const auto &) {
            return store.settleRatingPublication(intent, attempt, state, journal, published.get(), *invalidated, *captured,
                fileModified, conflictWitness);
        }, [this, life = m_alive.token(), interest, captured, reply = std::move(reply)](CoreResult<RatingPublicationSettlement> result) {
            if (*captured) {
                notifyBindingEvidence();
                if (life.alive()) notifySavedQueueInvalidation(false);
            }
            if (interest.alive() && reply) reply(std::move(result));
        }, pendingCore, 0, invalidated);
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, ListenCommand command, ListenReply reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    if (command.id.size() > 128 || command.recording.size() > 128
        || command.at.size() > CatalogueBatch::maxRecordBytes || command.source.size() > CatalogueBatch::maxRecordBytes
        || command.display.size() > CatalogueBatch::maxRecordBytes || command.occurrence.size() > 128
        || std::size_t(command.snapshot.size()) > CatalogueBatch::maxRecordBytes)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "Native listen command is too large"});
    const auto interest = resolveInterest(requester);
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
    const auto finish = [this, life = m_alive.token(), interest, attempt, reply = std::move(reply)]
        (std::optional<CoreError> error) {
        if (!life.alive()) return;
        --pendingHistory;
        if (!error && attempt->result && observedCut)
            updateHistoryProgress(attempt->result->acceptedFrontier, observedCut->applied);
        if (!life.alive()) return;
        if (interest.alive() && reply) {
            if (!error) reply(std::move(attempt->result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life.alive()) {
            propagate();
            scheduleHistoryIdleClose();
        }
    };
    lanes->history.submit([append, attempt](HistoryLane &lane) {
        CoreError openError;
        if (auto *store = lane.ensureOpen(&openError)) append(*store, true);
        else attempt->result = std::unexpected(std::move(openError));
    }, [this, life = m_alive.token(), append, attempt, finish, stop]
        (std::optional<CoreError> error) {
        if (!life.alive()) return;
        if (error || !attempt->retryCoreWitness || phase != Phase::Ready)
            return finish(std::move(error));
        // Core may have committed or published while the peer snapshot opened.
        // Retry once with both writers fenced at the same point.
        ++runtimeEvents->batch;
        lanes->pair([append, attempt, stop](CoreStore *core, const PairProtocol::HistoryCall &peer) {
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

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, RetireNativeListenAssociation command, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    return dispatch<void>(lanes->history, std::move(requester),
        [id = std::move(command.listen)](HistoryStore &store, const auto &stop) {
            return store.retireNativeListenAssociation(id, stop);
        }, std::move(reply), pendingHistory);
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, HistoryRuntimeRecord event, Ready reply)
{
    assertFrontend();
    if (phase != Phase::Ready) return std::unexpected(admissionError(false, false));
    if (event.id.size() > 128 || event.kind.size() > 128 || std::size_t(event.body.size()) > CatalogueBatch::maxRecordBytes)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "History event exceeds the byte limit"});
    // One queue edit records an event per song before any completion can run,
    // so events are bounded by size instead of by command slots.
    const auto bytes = sizeof(RuntimeEvents::Entry) + event.id.size() + event.kind.size() + event.body.size();
    if (bytes > CatalogueBatch::maxBytes - runtimeEvents->bytes) return std::unexpected(admissionError(true, true));
    runtimeEvents->bytes += bytes;
    const auto serial = ++runtimeEvents->serial;
    // An event never overtakes other History work that was queued before it.
    if (historyActivityEpoch->load(std::memory_order_relaxed) != runtimeEvents->activity) ++runtimeEvents->batch;
    const auto number = runtimeEvents->batch;
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    {
        const std::scoped_lock lock(runtimeEvents->mutex);
        runtimeEvents->waiting.push_back({serial, number, std::move(event), cancelled, resolveInterest(requester), std::move(reply)});
    }
    // The first task to run writes every event of its batch in one transaction.
    // The others keep their place in the queue, so close still drains them all.
    const auto batch = std::make_shared<std::vector<RuntimeEvents::Entry>>();
    dispatch<void>(lanes->history, m_alive.token(),
        [events = runtimeEvents, batch, number](HistoryStore &store, const auto &) -> CoreResult<void> {
            *batch = events->take(number);
            if (batch->empty()) return {};
            std::vector<HistoryStore::RuntimeWrite> writes;
            writes.reserve(batch->size());
            for (auto &entry : *batch)
                writes.push_back({entry.event, [&entry] { return entry.cancelled->load(); }, entry.result});
            return store.appendRuntime(writes);
        }, [life = m_alive.token(), events = runtimeEvents, batch, number, serial](CoreResult<void> result) {
            // A lane that could not open its store has taken nothing.
            if (!result && batch->empty()) *batch = events->take(number, serial);
            for (auto &entry : *batch) {
                events->bytes -= sizeof(entry) + entry.event.id.size() + entry.event.kind.size() + entry.event.body.size();
                if (!entry.interest.alive() || !entry.reply) continue;
                entry.reply(result ? std::move(entry.result) : result);
                if (!life.alive()) return;
            }
        }, pendingEvents);
    runtimeEvents->activity = historyActivityEpoch->load(std::memory_order_relaxed);
    return DomainRequest(cancelled);
}

CoreResult<DomainRequest> DomainCoordinator::appendHistoryObservations(muzaiten::native::AliveToken requester, std::vector<CatalogueItem> records,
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
    return dispatch<HistoryCommit>(lanes->history, std::move(requester),
        [records = std::move(records)](HistoryStore &store, const auto &stop) {
            std::vector<HistoryRecord> batch;
            batch.reserve(records.size());
            for (const auto &record : records) batch.push_back({record.kind, record.body});
            return store.appendObservations(batch, stop);
        }, std::move(reply), pendingHistory);
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, CrossStoreCommand command, CrossReply reply)
{
    assertFrontend();
    const bool full = pendingCore >= maxPending || pendingHistory >= maxPending || pendingScans >= maxPendingScans;
    if (phase != Phase::Ready || full) return std::unexpected(admissionError(phase == Phase::Ready, full));
    const auto bytes = detail::storeResult([&] { return boundedBytes(command); });
    if (!bytes) return std::unexpected(bytes.error());
    if (*bytes > maxPendingScanBytes - pendingScanBytes) return std::unexpected(admissionError(true, true));

    auto cancelled = std::make_shared<std::atomic_bool>(false);
    auto result = std::make_shared<CoreResult<CrossStoreOutcome>>();
    auto pairedCut = frontierReceiver.alive() && frontierObserver ? std::make_shared<std::optional<PairedCut>>() : nullptr;
    const auto interest = resolveInterest(requester);
    ++pendingCore;
    ++pendingHistory;
    ++pendingScans;
    pendingScanBytes += *bytes;
    markHistoryActive();
    lanes->pair([command = std::move(command), cancelled, result, pairedCut,
                 coreEpoch = coreCommitEpochCounter](CoreStore *core, const PairProtocol::HistoryCall &peer) {
        *result = detail::storeResult([&] {
            if (!core) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
            return PairProtocol::execute(*core, peer, command, [cancelled] { return cancelled->load(); });
        });
        if (core) {
            coreEpoch->fetch_add(1, std::memory_order_release);
        }
        if (core && pairedCut) {
            (void)detail::storeResult([&] {
                peer([&](HistoryStore &historyStore) {
                    *pairedCut = PairProtocol::cut(*core, historyStore);
                });
            });
        }
    }, [this, life = m_alive.token(), interest, result, pairedCut, bytes = *bytes, reply = std::move(reply)]
        (std::optional<CoreError> error) {
        if (!life.alive()) return;
        --pendingCore;
        --pendingHistory;
        --pendingScans;
        pendingScanBytes -= bytes;
        if (pairedCut && *pairedCut) updatePairedCut(**pairedCut);
        if (!life.alive()) return;
        if (!error && *result && (*result)->coreChanged && !(*result)->replayed) {
            notifyBindingEvidence();
            if (life.alive()) notifyCatalogueChange();
            if (life.alive()) notifySavedQueueInvalidation(false);
        }
        if (interest.alive() && reply) {
            if (!error) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life.alive()) {
            propagate();
            scheduleHistoryIdleClose();
        }
    });
    return DomainRequest(cancelled);
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, ExportPortable command, ReadReply reply)
{
    return readPair(std::move(requester), [command = std::move(command)](const PairedRead &read, const auto &stop) {
        return detail::storeResult([&] { detail::exportPortable(read, command, stop); });
    }, std::move(reply));
}

CoreResult<DomainRequest> DomainCoordinator::submit(muzaiten::native::AliveToken requester, ImportPortable command, PortableReply reply)
{
    assertFrontend();
    if (phase != Phase::Ready || importing)
        return std::unexpected(admissionError(phase == Phase::Ready, bool(importing)));
    if (command.ancestors.size() > musicdata::PortableInputLimits{}.ancestors)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "Too many bundle ancestors"});

    const auto cancel = importing = std::make_shared<std::atomic_bool>(false);
    const auto interest = resolveInterest(requester);
    const auto stop = [cancel, external = command.cancelled, interest] {
        return cancel->load() || (external && external->load()) || !interest.alive();
    };
    const auto finish = [this, life = m_alive.token(), interest, reply = std::move(reply)]
        (CoreResult<PortableImportOutcome> result) {
        if (!life.alive()) return;
        importing.reset();
        if (result && !result->replayed) {
            notifyBindingEvidence();
            if (life.alive()) notifyCatalogueChange();
            if (life.alive() && (result->playlists || result->proposals)) {
                if (playlistReceiver.alive() && playlistObserver) playlistObserver();
                if (life.alive() && queueReceiver.alive() && queueObserver) queueObserver(true);
            } else if (life.alive()) {
                notifySavedQueueInvalidation(true);
            }
        }
        if (interest.alive() && reply) reply(std::move(result));
        if (!life.alive()) return;
        // Recovery returns a store that a reader kept in rollback mode to WAL.
        propagationNeeded = true;
        propagate();
    };

    using Stage = std::unique_ptr<detail::PortableStage>;
    const auto prepared = std::make_shared<CoreResult<Stage>>();
    lanes->stage.submit([prepared, command = std::move(command), stop](ReaderLane &) {
        *prepared = detail::storeResult([&] { return std::make_unique<detail::PortableStage>(command, stop); });
    }, [this, life = m_alive.token(), prepared, stop, finish]
        (std::optional<CoreError> error) {
        if (!life.alive()) return;
        if (error) return finish(std::unexpected(dispatcherError(error)));
        if (!*prepared) return finish(std::unexpected(prepared->error()));
        if (phase != Phase::Ready || stop())
            return finish(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Portable import cancelled"}));
        if (pendingCore >= maxPending || pendingHistory >= maxPending)
            return finish(std::unexpected(admissionError(true, true)));
        ++pendingCore;
        ++pendingHistory;
        markHistoryActive();
        const auto result = std::make_shared<CoreResult<PortableImportOutcome>>();
        const auto pairedCut = frontierReceiver.alive() && frontierObserver ? std::make_shared<std::optional<PairedCut>>() : nullptr;
        lanes->pair([prepared, stop, result, pairedCut,
                     coreEpoch = coreCommitEpochCounter](CoreStore *core, const PairProtocol::HistoryCall &peer) {
            *result = detail::storeResult([&] {
                if (!core) detail::fail(CoreErrorCode::Unopened, "Core writer lane is unavailable");
                return PairProtocol::importPortable(*core, peer, *prepared->value(), stop);
            });
            if (core) coreEpoch->fetch_add(1, std::memory_order_release);
            if (core && pairedCut) {
                (void)detail::storeResult([&] {
                    peer([&](HistoryStore &historyStore) {
                        *pairedCut = PairProtocol::cut(*core, historyStore);
                    });
                });
            }
        }, [this, life, result, pairedCut, finish](std::optional<CoreError> failed) {
            if (!life.alive()) return;
            --pendingCore;
            --pendingHistory;
            if (pairedCut && *pairedCut) updatePairedCut(**pairedCut);
            if (!life.alive()) return;
            if (!failed) finish(std::move(*result));
            else finish(std::unexpected(dispatcherError(failed)));
            if (life.alive()) scheduleHistoryIdleClose();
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
    auto pairedCut = frontierReceiver.alive() && frontierObserver ? std::make_shared<std::optional<PairedCut>>() : nullptr;
    const auto walPending = std::make_shared<bool>(false);
    lanes->pair([pairedCut, walPending](CoreStore *core, const PairProtocol::HistoryCall &peer) {
        if (!core) return;
        (void)detail::storeResult([&] {
            const auto recovered = detail::storeResult([&] { PairProtocol::recover(*core, peer); });
            *walPending = PairProtocol::walPending(*core, peer);
            if (!recovered) return;
            if (pairedCut) {
                peer([&](HistoryStore &historyStore) {
                    *pairedCut = PairProtocol::cut(*core, historyStore);
                });
            }
        });
    }, [this, life = m_alive.token(), pairedCut, walPending](const std::optional<CoreError> &) {
        if (!life.alive() || phase != Phase::Ready) return;
        propagationQueued = false;
        walRetryMs = *walPending ? std::clamp(walRetryMs * 2, 1000, 60000) : 0;
        if (walRetryMs > 0) walRetryTimer.start(walRetryMs);
        if (pairedCut && *pairedCut) updatePairedCut(**pairedCut);
        if (life.alive()) {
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

CoreResult<DomainRequest> DomainCoordinator::readPair(muzaiten::native::AliveToken requester, Scan scan, ReadReply reply, FinishRead finish,
    PairReadAccounting accounting)
{
    assertFrontend();
    if (phase != Phase::Ready)
        return std::unexpected(admissionError(false, false));
    const auto &active = accounting == PairReadAccounting::WalGrowth ? copying : reading;
    if (active && pendingReads.size() >= maxPending)
        return std::unexpected(admissionError(true, true));
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    PendingRead entry{resolveInterest(requester), !requester.isEmpty(),
        cancelled, std::move(scan), std::move(reply), std::move(finish), accounting};
    if (active) {
        pendingReads.push_back(std::move(entry));
    } else {
        startReadPair(std::move(entry));
    }
    return DomainRequest(cancelled);
}

void DomainCoordinator::startReadPair(PendingRead entry)
{
    const bool copy = entry.accounting == PairReadAccounting::WalGrowth;
    if (copy) {
        // The writers wait for this thread, so it has to exist before they are reserved.
        try {
            lanes->copier = std::make_unique<NativeStoreLane<ReaderLane>>(*m_loop, "mzt-copy-lane");
        } catch (const std::exception &) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(),
                [interest = entry.interest, reply = std::move(entry.reply)] {
                    if (interest.alive() && reply)
                        reply(std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "Cannot start the thread for a copy"}));
                });
            return;
        }
    }
    (copy ? copying : reading) = entry.cancelled;
    markHistoryActive();
    const auto stop = [cancelled = entry.cancelled, interest = entry.interest] {
        return cancelled->load() || !interest.alive();
    };
    using ReadClock = std::chrono::steady_clock;
    const auto start = ReadClock::now();
    auto fence = std::make_shared<ReadFence>();
    auto drained = fence->drained.get_future().share();
    auto pinned = fence->pinned.get_future().share();
    auto resumed = fence->resumed.get_future().share();
    auto result = std::make_shared<CoreResult<PairedCut>>();
    lanes->pair([fence, pinned, stop](CoreStore *core, const PairProtocol::HistoryCall &peer) {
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
    (copy ? *lanes->copier : lanes->reader).submit([path = selected, owner = generationLease.lock(), fence,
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
                if (accounting == PairReadAccounting::WalGrowth) giveWay();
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
    }, [this, life = m_alive.token(), interest = entry.interest, result, fence, copy,
        reply = std::move(entry.reply)]
        (std::optional<CoreError> error) {
        fence->releasePin();
        if (!life.alive()) return;
        (copy ? copying : reading).reset();
        if (copy) lanes->copier->stop();
        if (!error && *result) updatePairedCut(**result);
        if (!life.alive()) return;
        if (interest.alive() && reply) {
            if (!error) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
        if (life.alive()) {
            drainPendingReads();
            scheduleHistoryIdleClose();
        }
    });
}

void DomainCoordinator::drainPendingReads()
{
    const auto life = m_alive.token();
    while (life.alive() && phase == Phase::Ready) {
        const auto free = std::ranges::find_if(pendingReads, [&](const PendingRead &entry) {
            return !(entry.accounting == PairReadAccounting::WalGrowth ? copying : reading);
        });
        if (free == pendingReads.end()) break;
        auto next = std::move(*free);
        pendingReads.erase(free);
        if (next.cancelled->load() || (next.hasRequester && !next.interest.alive())) {
            if (next.interest.alive() && next.reply)
                next.reply(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Paired read cancelled"}));
            continue;
        }
        startReadPair(std::move(next));
    }
}

void DomainCoordinator::flush(muzaiten::native::AliveToken requester, std::function<void(bool)> done)
{
    assertFrontend();
    const auto interest = resolveInterest(requester);
    if (phase != Phase::Ready) {
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [interest, done = std::move(done)]() {
            if (interest.alive() && done) done(false);
        });
        return;
    }
    auto remaining = std::make_shared<int>(2);
    auto success = std::make_shared<bool>(true);
    const auto acknowledge = [life = m_alive.token(), interest, remaining, success, done = std::move(done)](bool ok) {
        if (!life.alive()) return;
        *success &= ok;
        if (--*remaining == 0 && interest.alive() && done) done(*success);
    };
    ++runtimeEvents->batch;
    lanes->core.flush(acknowledge);
    lanes->history.flush(acknowledge);
}

void DomainCoordinator::backfillFileSummaries(muzaiten::native::AliveToken requester, unsigned limit,
    std::function<void(CoreResult<std::size_t>)> reply)
{
    assertFrontend();
    const auto interest = resolveInterest(requester);
    if (phase != Phase::Ready || limit == 0 || !fileSummaryBackfillNeeded) {
        if (reply) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(), [interest, reply = std::move(reply)]() {
                if (interest.alive()) reply(std::size_t{0});
            });
        }
        return;
    }
    if (pendingCore > 0) {
        if (reply) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(), [interest, reply = std::move(reply)]() {
                if (interest.alive()) reply(std::unexpected(CoreError{CoreErrorCode::Busy, "Core lane busy"}));
            });
        }
        return;
    }
    const auto self = m_alive.token();
    dispatch<std::size_t>(lanes->core, std::move(requester),
        [limit](CoreStore &store, const std::function<bool()> &cancelled) {
            auto res = store.backfillFileSummaries(limit, cancelled);
            if (!res || *res < limit) {
                store.shrinkMemory();
                AllocatorTuning::reclaimUnusedMemory();
            }
            return res;
        }, [this, self, limit, reply = std::move(reply)](CoreResult<std::size_t> result) mutable {
            if (self.alive() && result && *result < limit) fileSummaryBackfillNeeded = false;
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
    const bool historyIdle = pendingHistory == 0 && pendingEvents == 0 && !propagationQueued && !reading && !copying && !importing;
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
        if (done) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(), std::move(done));
        }
        return;
    }
    if (done) closeCallbacks.push_back(std::move(done));
    if (phase == Phase::Ready) {
        // A write can have committed before its frontend notification.
        // Queue the final drain behind every admitted call on both lanes.
        lanes->pair([](CoreStore *store, const PairProtocol::HistoryCall &peer) {
            if (store) (void) detail::storeResult([&] { PairProtocol::recover(*store, peer); });
        });
    }
    if (phase != Phase::Closing) stop(openingError);
}

void DomainCoordinator::stop(CoreError reason)
{
    historyIdleTimer.stop();
    walRetryTimer.stop();
    phase = Phase::Closing;
    openingCancelled->store(true);
    if (reading) reading->store(true);
    if (copying) copying->store(true);
    if (importing) importing->store(true);
    auto queued = std::exchange(pendingReads, {});
    for (auto &entry : queued) {
        entry.cancelled->store(true);
    }
    openingError = std::move(reason);
    stoppingLanes = lanes->copier ? 5 : 4;
    const auto stopped = [this, life = m_alive.token()] { if (life.alive()) laneStopped(); };
    lanes->core.stop(stopped);
    lanes->history.stop(stopped);
    lanes->reader.stop(stopped);
    lanes->stage.stop(stopped);
    if (lanes->copier) lanes->copier->stop(stopped);
    if (!destroying) {
        const auto life = m_alive.token();
        for (auto &entry : queued) {
            if (!life.alive()) break;
            if (entry.interest.alive() && entry.reply)
                entry.reply(std::unexpected(CoreError{CoreErrorCode::Cancelled, "Paired read cancelled"}));
        }
    }
}

void DomainCoordinator::laneStopped()
{
    if (--stoppingLanes != 0) return;
    phase = Phase::Closed;
    const auto guard = m_alive.token();
    auto callbacks = std::exchange(closeCallbacks, {});
    if (auto callback = std::exchange(opened, {})) callback(std::unexpected(openingError));
    for (auto &callback : callbacks)
        if (guard.alive() && callback) callback();
}

}
