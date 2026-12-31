#include "scanner/RatingTagSyncWorker.h"

#include "core/MediaRef.h"
#include "db/Database.h"
#include "fs/LinkRoot.h"
#include "native/Crypto.h"
#include "scanner/TagRating.h"
#include "scanner/TagRatingWriter.h"
#include "scanner/TagReader.h"

#include <utility>

RatingTagSyncWorker::RatingTagSyncWorker(StoreFile databasePath, RatingTagSyncRequest request)
    : m_databasePath(std::move(databasePath))
    , m_request(std::move(request))
{
}

void RatingTagSyncWorker::cancel()
{
    m_cancel = true;
}

void RatingTagSyncWorker::run()
{
    RatingTagSyncSummary summary;
    Database database("rating-sync-" + muzaiten::native::randomUuidV4());
    if (!database.open(m_databasePath.path())) {
        finished(summary, database.lastError());
        return;
    }

    const int total = static_cast<int>(m_request.tracks.size());
    const PathResolver resolver(m_request.linkRoots);
    const TagRatingWriter writer;
    const TagReader reader;

    for (const Track &track : std::as_const(m_request.tracks)) {
        if (m_cancel.load(std::memory_order_acquire)) {
            break;
        }

        ++summary.checked;
        progress(summary.checked, total, track.path);

        if (isExtensionMedia(track.path)) continue;

        const int desired = track.effectiveRating0To100;
        if (desired < 0) {
            continue;
        }
        const auto current = database.trackRatingSnapshot(track.path);
        if (!current.found || (current.hasUserRating && current.userRating0To100 != desired)
            || (!current.hasUserRating && m_request.scope == RatingTagSyncRequest::Scope::PendingWrites)) {
            continue;
        }

        const PathResolution writePath = resolver.resolveLocalPath(track.path, PathUse::Write);
        if (writePath.preferredPath.empty()) {
            database.recordRatingWriteFailure(track.path, desired, "blocked_no_writable_path",
                                              writePath.failureReason);
            ++summary.noWritablePath;
            continue;
        }

        const TagRatingWriteResult write = writer.writeRating(writePath.preferredPath, desired);
        if (write.ok) {
            const Track reread = reader.read(writePath.preferredPath);
            if (reread.rating0To100 != Rating::normalized0To100(desired)) {
                database.recordRatingWriteFailure(track.path, desired, "failed",
                                                  "File changed during rating write");
                ++summary.failed;
                continue;
            }
            if (!database.updateScannedTrackRating(track.path, reread.rating0To100, reread.ratingSource, reread.fileSize, reread.fileMtime)
                || !database.clearPendingTrackRatingWrite(track.path, desired)) {
                ++summary.failed;
                continue;
            }
            ++summary.written;
            // The user rating is now persisted in the file and reconciled in the
            // DB, so the effective rating equals the just-written value. Report it
            // so the UI can patch the row without a full reload.
            summary.updates.push_back({track.path, reread.rating0To100});
            continue;
        }

        database.recordRatingWriteFailure(track.path, desired, "failed", write.error);
        ++summary.failed;
    }

    finished(summary, {});
}
