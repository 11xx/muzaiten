#include "search/SearchSource.h"

#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "core/MetadataBlob.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/DirectoryExclusion.h"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace Search {
using namespace muzaiten::domain;
using namespace LocalCatalogue;

namespace {
Async::Error searchRecordBudgetError(std::ptrdiff_t limit, std::ptrdiff_t observed)
{
    Async::Error err;
    err.kind = Async::ErrorKind::BudgetRefused;
    err.code = Async::errorKindCode(err.kind);
    err.operation = "search_index";
    err.resourceKind = "records";
    err.unit = "tracks";
    err.budget = static_cast<std::int64_t>(limit);
    err.observed = static_cast<std::int64_t>(observed);
    err.message = "The selected search index exceeds the record limit";
    return err;
}
CacheSignature buildSelectedSignature(const Database &profile, const CorePath &path, const CoreStore &core,
    std::optional<std::vector<std::string>> *outRoots,
    std::vector<std::string> *outExcluded = nullptr)
{
    const auto revision = core.localCatalogueRevision();
    if (!revision) throw AsyncStoreRejection(Async::errorFromCore(revision.error(), "search_index"));
    auto roots = configuredLocalRoots(profile, {});
    const auto mpdRevision = core.mpdCatalogueRevision();
    if (!mpdRevision) throw AsyncStoreRejection(Async::errorFromCore(mpdRevision.error(), "search_index"));
    auto excluded = profile.effectiveExcludedDirectories();
    const std::string excludedKey = muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(excluded);
    muzaiten::native::BinaryWriter scope;
    scope.writeU8(roots ? 1u : 0u);
    {
        scope.writeBe32(static_cast<std::uint32_t>(mpdRevision->size()));
        scope.writeBytes(mpdRevision->data(), mpdRevision->size());
    }
    if (roots) {
        std::ranges::sort(*roots);
        scope.writeBe32(static_cast<std::uint32_t>(roots->size()));
        for (const auto &root : *roots) {
            scope.writeBe32(static_cast<std::uint32_t>(root.size()));
            scope.writeBytes(root);
        }
    }
    scope.writeBe32(static_cast<std::uint32_t>(excludedKey.size()));
    scope.writeBytes(excludedKey);
    CacheSignature signature = IndexCache::sourceSignature(
        revision->writerOrigin, AppPaths::dataDir(path.profilePaths(), false), 0);
    signature.coreGeneration = revision->localGeneration;
    signature.coreWriterOrigin = revision->writerOrigin;
    signature.coreScopeDigest = muzaiten::native::sha256Hex(scope.bytes());
    signature.catalogueRevision = revision->revision;
    if (outRoots) *outRoots = std::move(roots);
    if (outExcluded) *outExcluded = std::move(excluded);
    return signature;
}
} // namespace

SelectedSearchSource::SelectedSearchSource(const Database &profile, const CorePath &path, Budgets budgets)
    : m_budgets(budgets)
{
    auto core = CoreStore::open(path);
    if (!core) throw AsyncStoreRejection(Async::errorFromCore(core.error(), "search_index"));
    m_core = std::make_unique<CoreStore>(std::move(*core));
    m_signature = buildSelectedSignature(profile, path, *m_core, &m_roots, &m_excludedDirectories);
}

SelectedSearchSource::~SelectedSearchSource() = default;

std::vector<SearchRecord> SelectedSearchSource::read(const std::function<bool()> &cancelled) const
{
    LocalCatalogue::BrowseIndex browse;
    {
        CoreStore::ExcludedDirectoriesScope excludedScope(*m_core, &m_excludedDirectories);
        browse = makeBrowseIndex(*m_core, {m_signature.coreGeneration,
            m_signature.coreWriterOrigin, m_signature.catalogueRevision}, m_roots, false, cancelled,
            m_budgets.browseMemoryBytes);
    }
    if (cancelled()) return {};

    const auto install = m_core->installation();
    if (!install) throw AsyncStoreRejection(Async::errorFromCore(install.error(), "search_index"));
    auto activeRatings = m_core->allActiveRatings(install->listener, {}, {{}, cancelled});
    if (!activeRatings) throw AsyncStoreRejection(Async::errorFromCore(activeRatings.error(), "search_index"));
    if (cancelled()) return {};

    struct BrowseRef {
        const BrowseAlbum *album = nullptr;
        std::size_t sourceIndex = 0;
    };
    std::unordered_map<std::string, std::vector<BrowseRef>> sourcesByFile;
    std::size_t estimatedFiles = 0;
    for (const auto &[k, album] : browse.albums) estimatedFiles += album.sources.size();
    sourcesByFile.reserve(estimatedFiles);
    for (const auto &[k, album] : browse.albums) {
        for (std::size_t idx = 0; idx < album.sources.size(); ++idx) {
            sourcesByFile[album.sources[idx].file].push_back({&album, idx});
        }
    }

    std::vector<SearchRecord> records, batch;
    records.reserve(std::min<std::size_t>(
        estimatedFiles, static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, m_budgets.maxRecords))));
    batch.reserve(3000);
    std::unordered_map<std::string, std::string> pool;
    const auto foldBatch = [&] {
        foldRecordBatch(batch, &pool);
        records.insert(records.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
        batch.clear();
    };

    const auto visited = m_core->visitLocalFileSummaries(m_roots, [&](const CoreStore::LocalFileSummaryRow &row) {
        if (cancelled()) return;
        const std::string fileIdStr(row.fileId);
        const auto matchIt = sourcesByFile.find(fileIdStr);
        if (matchIt == sourcesByFile.end()) return;

        const std::string displayPath = representablePath(row.path);
        if (displayPath.empty()) return;
        const std::size_t lastSlash = displayPath.rfind('/');
        const std::string filename = lastSlash != std::string::npos ? displayPath.substr(lastSlash + 1) : displayPath;
        const std::size_t lastDot = filename.rfind('.');
        const std::string suffix = lastDot != std::string::npos && lastDot > 0
            ? muzaiten::native::toLowerAscii(std::string_view(filename).substr(lastDot + 1))
            : std::string{};

        MetadataBlob::CapturedSummary fallbackSummary;
        bool decodedFallback = false;
        const auto ensureFallback = [&] {
            if (decodedFallback) return;
            constexpr std::int64_t maxCaptureBytes = 256 * 1024;
            auto decoded = MetadataBlob::decodeChecked(
                std::span<const std::uint8_t>(row.archive.data(), row.archive.size()),
                row.archiveSize, maxCaptureBytes);
            if (!decoded) {
                Async::Error err;
                err.kind = Async::ErrorKind::MalformedData;
                err.code = Async::errorKindCode(err.kind);
                err.operation = "project_local_file";
                err.resourceKind = "metadata_capture";
                err.message = "Invalid local file capture";
                throw AsyncStoreRejection(std::move(err));
            }
            fallbackSummary = MetadataBlob::summarizeCaptured(*decoded, filename);
            decodedFallback = true;
        };

        for (const auto &ref : matchIt->second) {
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIndex];
            if (row.placementVersion < source.version || displayPath != source.path) continue;
            if (!row.hasSummary && row.archive.empty()) continue;

            const std::ptrdiff_t observed = static_cast<std::ptrdiff_t>(records.size() + batch.size() + 1);
            if (observed > m_budgets.maxRecords)
                throw AsyncStoreRejection(searchRecordBudgetError(m_budgets.maxRecords, observed));

            SearchRecord record;
            record.path = source.path;
            record.filename = filename;
            record.fileSize = row.signature.size;
            record.fileMtime = row.signature.mtimeSeconds;
            record.durationMs = row.durationMs;
            record.localFile = LocalFileIdentity{fileIdStr, row.placementVersion, row.observed, false};

            int fileRating = Rating::unset;
            if (row.hasSummary) {
                record.title = row.title;
                record.artistName = row.artistName;
                record.date = row.date;
                record.titleSort = row.titleSort;
                record.artistSort = row.artistSort;
                record.albumArtistSort = row.albumArtistSort;
                record.albumSort = row.albumSort;
                record.trackNumber = row.trackNumber;
                record.discNumber = row.discNumber;
                record.sampleRateHz = row.sampleRateHz;
                record.bitrateKbps = row.bitrateKbps;
                record.channels = row.channels;
                record.bitDepth = row.bitDepth;
                record.codec = row.codec.empty() ? suffix : row.codec;
                fileRating = row.fileRating;
            } else {
                ensureFallback();
                record.title = fallbackSummary.title;
                record.artistName = fallbackSummary.artistName;
                record.date = fallbackSummary.date;
                record.titleSort = fallbackSummary.titleSort;
                record.artistSort = fallbackSummary.artistSort;
                record.albumArtistSort = fallbackSummary.albumArtistSort;
                record.albumSort = fallbackSummary.albumSort;
                record.trackNumber = fallbackSummary.trackNumber;
                record.discNumber = fallbackSummary.discNumber;
                record.sampleRateHz = fallbackSummary.sampleRateHz;
                record.bitrateKbps = fallbackSummary.bitrateKbps;
                record.channels = fallbackSummary.channels;
                record.bitDepth = fallbackSummary.bitDepth;
                record.codec = fallbackSummary.codec.empty() ? suffix : fallbackSummary.codec;
                fileRating = fallbackSummary.rating0To100;
            }

            auto identity = album.identity(source);
            record.albumArtistName = album.display.albumArtistName;
            record.albumTitle = album.display.title;
            if (!album.display.date.empty()) record.date = album.display.date;
            if (source.position > 0) record.trackNumber = source.position;
            if (source.medium > 0) record.discNumber = source.medium;
            if (!source.title.empty()) record.title = source.title;
            if (record.title.empty()) record.title = record.filename;

            record.rating0To100 = fileRating;
            if (!identity.recording.empty()) {
                const auto ratingIt = activeRatings->find(identity.recording);
                if (ratingIt != activeRatings->end() && ratingIt->second.state != PersonalState::Unobserved) {
                    record.rating0To100 = ratingIt->second.score
                        ? static_cast<int>(*ratingIt->second.score) : Rating::unset;
                }
            }
            record.localCatalogue = std::move(identity);
            batch.push_back(std::move(record));
            if (batch.size() == 3000) foldBatch();
        }
    }, cancelled, &m_excludedDirectories);
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), "search_index"));
    if (cancelled()) return {};
    if (!batch.empty()) foldBatch();

    sourcesByFile.clear();
    browse = {};
    activeRatings->clear();

    const auto mpd = m_core->visitMpdTracks([&](const CoreMpdTrack &row) {
        if (cancelled()) return false;
        const std::ptrdiff_t observed = static_cast<std::ptrdiff_t>(records.size() + batch.size() + 1);
        if (observed > m_budgets.maxRecords)
            throw AsyncStoreRejection(searchRecordBudgetError(m_budgets.maxRecords, observed));
        Track track;
        track.path = row.path;
        track.parentDir = row.parentDir;
        track.filename = row.filename;
        track.title = row.title;
        track.artistName = row.artistName;
        track.albumArtistName = row.albumArtistName;
        track.albumTitle = row.albumTitle;
        track.trackNumber = row.trackNumber;
        track.discNumber = row.discNumber;
        track.durationMs = row.durationMs;
        track.date = row.date;
        track.musicBrainz.artistId = row.mbArtistId;
        track.musicBrainz.albumArtistId = row.mbAlbumArtistId;
        track.musicBrainz.releaseId = row.mbReleaseId;
        track.musicBrainz.recordingId = row.mbRecordingId;
        track.musicBrainz.trackId = row.mbTrackId;
        auto record = recordFromTrack(track);
        record.source = TrackSource::Mpd;
        batch.push_back(std::move(record));
        if (batch.size() == 3000) foldBatch();
        return true;
    });
    if (!mpd) throw AsyncStoreRejection(Async::errorFromCore(mpd.error(), "search_index"));
    if (cancelled()) return {};
    if (!batch.empty()) foldBatch();
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
    return records;
}

std::string scopedCachePath(const CorePath *path)
{
    if (!path) return IndexCache::defaultPath();
    const std::filesystem::path p = std::filesystem::path(AppPaths::cacheDir(path->profilePaths(), true))
        / ("search-index-" + path->generationId().text() + ".cache");
    return p.string();
}

CacheSignature readSelectedSignature(const Database &profile, const CorePath &path, const CoreStore &core)
{
    return buildSelectedSignature(profile, path, core, nullptr);
}

CacheSignature liveSignature(Database &profile, const CorePath *path)
{
    if (!path) return IndexCache::currentSignature(profile);
    if (!profile.beginTransaction()) return {};
    const auto rollback = muzaiten::native::makeScopeGuard([&profile] { profile.rollbackTransaction(); });
    try {
        return SelectedSearchSource(profile, *path).signature();
    } catch (const std::exception &) {
        return {};
    }
}

StoredRatings readStoredRatings(const CoreStore &core, const std::function<bool()> &cancelled)
{
    const auto install = core.installation();
    if (!install) throw AsyncStoreRejection(Async::errorFromCore(install.error(), "search_index"));
    const auto active = core.allActiveRatings(install->listener, {}, {{}, cancelled});
    if (!active) throw AsyncStoreRejection(Async::errorFromCore(active.error(), "search_index"));
    StoredRatings out;
    for (const auto &[recording, rating] : *active) {
        if (rating.state != PersonalState::Set && rating.state != PersonalState::Cleared) continue;
        out.emplace(recording, rating.score ? static_cast<int>(*rating.score) : Rating::unset);
    }
    return out;
}

} // namespace Search
