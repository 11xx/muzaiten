#include "projections/CatalogueCompiler.h"

#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "core/MetadataBlob.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/LibraryScanner.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace muzaiten::projections {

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

std::vector<std::string> splitUnitSeparated(std::string_view raw)
{
    std::vector<std::string> out;
    if (raw.empty()) return out;
    std::size_t pos = 0;
    while (pos <= raw.size()) {
        const std::size_t next = raw.find('\x1F', pos);
        const std::size_t end = next == std::string_view::npos ? raw.size() : next;
        if (end > pos) {
            out.emplace_back(raw.data() + pos, end - pos);
        }
        if (next == std::string_view::npos) break;
        pos = next + 1;
    }
    return out;
}

struct RegistryEntry {
    std::shared_ptr<const CatalogueSnapshot> snapshot;
    std::shared_ptr<CatalogueDelta> delta;
};

struct RegistryState {
    std::mutex mutex;
    std::unordered_map<std::string, RegistryEntry> entries;
};

RegistryState &registryState()
{
    static RegistryState state;
    return state;
}

} // namespace

std::string catalogueProjectionPath(const CorePath &path)
{
    const std::string cacheDir = AppPaths::cacheDir(path.profilePaths(), true);
    const std::filesystem::path dest = std::filesystem::path(cacheDir)
        / "projections"
        / ("catalogue-" + path.generationId().text() + ".idx");
    return dest.string();
}

std::string catalogueStampFromSignature(const Search::CacheSignature &signature)
{
    if (!signature.valid() || signature.coreGeneration.empty()) return {};
    std::string stamp;
    stamp.reserve(256);
    stamp.append("cat1|f=");
    stamp.append(std::to_string(signature.formatVersion));
    stamp.append("|fold=");
    stamp.append(std::to_string(signature.foldVersion));
    stamp.append("|sch=");
    stamp.append(std::to_string(signature.schemaVersion));
    stamp.append("|gen=");
    stamp.append(signature.coreGeneration);
    stamp.append("|orig=");
    stamp.append(signature.coreWriterOrigin);
    stamp.append("|scope=");
    stamp.append(signature.coreScopeDigest);
    stamp.append("|rev=");
    stamp.append(std::to_string(signature.catalogueRevision));
    return stamp;
}

std::string buildCatalogueStamp(const Database &profile,
                                const CorePath &path,
                                const CoreStore &core,
                                Search::CacheSignature *signatureOut,
                                std::optional<std::vector<std::string>> *rootsOut,
                                std::string *mpdRevisionOut)
{
    const auto revision = core.localCatalogueRevision();
    if (!revision) throw AsyncStoreRejection(Async::errorFromCore(revision.error(), "search_index"));
    auto roots = configuredLocalRoots(profile, {});
    const auto mpdRevision = core.mpdCatalogueRevision();
    if (!mpdRevision) throw AsyncStoreRejection(Async::errorFromCore(mpdRevision.error(), "search_index"));
    const auto excluded = profile.effectiveExcludedDirectories();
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
    Search::CacheSignature sig = Search::IndexCache::sourceSignature(
        revision->writerOrigin, AppPaths::dataDir(path.profilePaths(), false), 0);
    sig.coreGeneration = revision->localGeneration;
    sig.coreWriterOrigin = revision->writerOrigin;
    sig.coreScopeDigest = muzaiten::native::sha256Hex(scope.bytes());
    sig.catalogueRevision = revision->revision;
    if (mpdRevisionOut) *mpdRevisionOut = *mpdRevision;
    if (rootsOut) *rootsOut = std::move(roots);
    if (signatureOut) *signatureOut = sig;
    return catalogueStampFromSignature(sig);
}

std::shared_ptr<const CatalogueSnapshot> CatalogueRegistry::openCached(const std::string &cachePath,
                                                                       std::string_view expectedStamp,
                                                                       OpenOptions options,
                                                                       OpenFailure *failureOut)
{
    if (cachePath.empty()) {
        if (failureOut) *failureOut = OpenFailure::NotFound;
        return nullptr;
    }
    if (!expectedStamp.empty() && !options.verifyPayloadChecksum && !options.forceRejectFilesystem) {
        auto &st = registryState();
        std::scoped_lock lock(st.mutex);
        if (const auto it = st.entries.find(cachePath); it != st.entries.end() && it->second.snapshot) {
            if (it->second.snapshot->stamp() == expectedStamp) {
                if (failureOut) *failureOut = OpenFailure::None;
                return it->second.snapshot;
            }
        }
    }

    auto opened = CatalogueSnapshot::open(cachePath, expectedStamp, options, failureOut);
    if (opened && !expectedStamp.empty()) {
        auto &st = registryState();
        std::scoped_lock lock(st.mutex);
        auto &entry = st.entries[cachePath];
        entry.snapshot = opened;
        if (!entry.delta) entry.delta = std::make_shared<CatalogueDelta>();
    }
    return opened;
}

void CatalogueRegistry::publishCached(const std::string &cachePath,
                                      std::shared_ptr<const CatalogueSnapshot> snapshot,
                                      std::optional<std::uint64_t> clearDeltaIfVersion,
                                      bool clearDelta)
{
    if (cachePath.empty()) return;
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    auto &entry = st.entries[cachePath];
    entry.snapshot = std::move(snapshot);
    if (!entry.delta) entry.delta = std::make_shared<CatalogueDelta>();
    else if (clearDelta) {
        if (clearDeltaIfVersion) entry.delta->clearIfVersion(*clearDeltaIfVersion);
        else entry.delta->clear();
    }
}

void CatalogueRegistry::invalidate(const std::string &cachePath)
{
    if (cachePath.empty()) return;
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    if (const auto it = st.entries.find(cachePath); it != st.entries.end()) {
        it->second.snapshot.reset();
        if (it->second.delta) it->second.delta->clear();
    }
}

std::shared_ptr<CatalogueDelta> CatalogueRegistry::deltaFor(const std::string &cachePath)
{
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    auto &entry = st.entries[cachePath];
    if (!entry.delta) entry.delta = std::make_shared<CatalogueDelta>();
    return entry.delta;
}

CatalogueCompileResult compileCatalogueProjection(
    const Database &profile,
    const CorePath &path,
    const Search::SelectedSearchSource::Budgets &budgets,
    const std::function<bool()> &cancelled,
    bool writeProjectionFile)
{
    auto core = CoreStore::open(path);
    if (!core) throw AsyncStoreRejection(Async::errorFromCore(core.error(), "search_index"));
    return compileCatalogueProjection(profile, path, *core, budgets, cancelled, writeProjectionFile);
}

CatalogueCompileResult compileCatalogueProjection(
    const Database &profile,
    const CorePath &path,
    CoreStore &core,
    const Search::SelectedSearchSource::Budgets &budgets,
    const std::function<bool()> &cancelled,
    bool writeProjectionFile,
    const LocalCatalogue::BrowseIndex *preparedBrowse,
    std::optional<std::string_view> preparedExcludedKey,
    std::optional<std::uint64_t> ratingsReadAt)
{
    const std::function<bool()> isCancelled = [&cancelled] { return cancelled && cancelled(); };
    CatalogueCompileResult out;
    const std::string destPath = catalogueProjectionPath(path);
    const std::uint64_t deltaVersionBefore = ratingsReadAt
        ? *ratingsReadAt : CatalogueRegistry::deltaFor(destPath)->version();

    const auto excluded = profile.effectiveExcludedDirectories();
    const std::string excludedKey = muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(excluded);
    std::optional<std::vector<std::string>> roots;
    std::string mpdRevision;
    out.stamp = buildCatalogueStamp(profile, path, core, &out.signature, &roots, &mpdRevision);
    if (isCancelled()) return out;

    const domain::LocalCatalogueRevision revision{out.signature.coreGeneration,
        out.signature.coreWriterOrigin, out.signature.catalogueRevision};
    // A background build may have waited behind writes since the foreground read.
    // Never attach the new snapshot's stamp to old rows or a different root selection.
    if (preparedBrowse && (preparedBrowse->revision != revision || preparedBrowse->roots != roots
        || preparedBrowse->showPlaceholders || preparedBrowse->groupMode != BrowseGroupMode::AlbumArtist
        || (preparedExcludedKey.has_value() && *preparedExcludedKey != excludedKey)))
        return out;
    LocalCatalogue::BrowseIndex browse;
    if (preparedBrowse) {
        browse = *preparedBrowse;
    } else {
        CoreStore::ExcludedDirectoriesScope excludedScope(core, &excluded);
        browse = makeBrowseIndex(core, revision,
            roots, /*showPlaceholders=*/false, isCancelled, budgets.browseMemoryBytes, BrowseGroupMode::AlbumArtist);
    }
    if (isCancelled()) return out;

    const auto install = core.installation();
    if (!install) throw AsyncStoreRejection(Async::errorFromCore(install.error(), "search_index"));
    auto activeRatings = core.allActiveRatings(install->listener, {}, {{}, isCancelled});
    if (!activeRatings) throw AsyncStoreRejection(Async::errorFromCore(activeRatings.error(), "search_index"));
    if (isCancelled()) return out;

    auto activeFlags = core.allActiveRadioFlags(install->listener, {{}, isCancelled});
    if (!activeFlags) throw AsyncStoreRejection(Async::errorFromCore(activeFlags.error(), "search_index"));
    if (isCancelled()) return out;

    auto recordingAliases = core.allRecordingAliases(isCancelled);
    if (!recordingAliases) throw AsyncStoreRejection(Async::errorFromCore(recordingAliases.error(), "search_index"));
    if (isCancelled()) return out;

    const auto expandFlagSet = [&](const std::set<std::string, std::less<>> &raw) {
        std::set<std::string, std::less<>> expanded = raw;
        if (!recordingAliases->empty()) {
            for (const std::string &subject : raw) {
                if (const auto it = recordingAliases->find(subject); it != recordingAliases->end()) {
                    expanded.insert(it->second);
                }
            }
        }
        return expanded;
    };
    const auto expandedNeverRadio = expandFlagSet(activeFlags->neverRadio);
    const auto expandedNoLearn = expandFlagSet(activeFlags->noLearn);

    struct BrowseRef {
        const BrowseAlbum *album = nullptr;
        std::size_t sourceIndex = 0;
    };
    std::unordered_map<std::string, std::vector<BrowseRef>> sourcesByFile;
    std::size_t estimatedFiles = 0;
    for (const auto &[albumKey, album] : browse.albums) estimatedFiles += album.sources.size();
    sourcesByFile.reserve(estimatedFiles);
    for (const auto &[albumKey, album] : browse.albums) {
        for (std::size_t idx = 0; idx < album.sources.size(); ++idx) {
            sourcesByFile[album.sources[idx].file].push_back({&album, idx});
        }
    }

    CatalogueBuildInput buildInput;
    buildInput.searchCacheFormatVersion = out.signature.formatVersion;
    buildInput.foldVersion = out.signature.foldVersion;
    buildInput.schemaVersion = out.signature.schemaVersion;
    buildInput.catalogueRevision = out.signature.catalogueRevision;
    buildInput.coreGeneration = out.signature.coreGeneration;
    buildInput.coreWriterOrigin = out.signature.coreWriterOrigin;
    buildInput.coreScopeDigest = out.signature.coreScopeDigest;
    buildInput.mpdRevision = std::move(mpdRevision);
    buildInput.hasBrowseSection = true;

    const std::size_t reserveCount = std::min<std::size_t>(
        estimatedFiles, static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, budgets.maxRecords)));
    buildInput.tracks.reserve(reserveCount);

    std::vector<Search::SearchRecord> batchRecords;
    struct BatchExtra {
        std::string originalDate;
        std::string fileTitle;
        std::string fileAlbumArtist;
        std::string fileAlbumTitle;
        std::string fileDate;
        std::string fileOriginalDate;
        int fileTrackNumber = 0;
        int fileDiscNumber = 0;
        std::string mbRecordingId;
        std::string mbReleaseGroupId;
        std::vector<std::string> foldedGenres;
        std::vector<std::string> mediaTags;
        int fileRating = Rating::unset;
        bool hasUserRating = false;
        bool hasRadioSummary = false;
        bool neverRadio = false;
        bool noLearn = false;
        bool contentPin = false;
        bool supportedAudio = false;
        bool hasScanError = false;
        bool multiMembership = false;
        bool observedNeverRadio = false;
        bool observedNoLearn = false;
    };
    std::vector<BatchExtra> batchExtras;
    batchRecords.reserve(3000);
    batchExtras.reserve(3000);

    std::unordered_map<std::string, std::string> pool;
    const auto flushBatch = [&] {
        if (batchRecords.empty()) return;
        Search::foldRecordBatch(batchRecords, &pool);
        for (std::size_t i = 0; i < batchRecords.size(); ++i) {
            auto &ex = batchExtras[i];
            buildInput.tracks.push_back({
                std::move(batchRecords[i]),
                std::move(ex.originalDate),
                std::move(ex.fileTitle),
                std::move(ex.fileAlbumArtist),
                std::move(ex.fileAlbumTitle),
                std::move(ex.fileDate),
                std::move(ex.fileOriginalDate),
                ex.fileTrackNumber,
                ex.fileDiscNumber,
                std::move(ex.mbRecordingId),
                std::move(ex.mbReleaseGroupId),
                std::move(ex.foldedGenres),
                std::move(ex.mediaTags),
                ex.fileRating,
                ex.hasUserRating,
                ex.hasRadioSummary,
                ex.neverRadio,
                ex.noLearn,
                ex.contentPin,
                ex.supportedAudio,
                /*bridged=*/false,
                /*pending=*/false,
                ex.hasScanError,
                ex.multiMembership,
                ex.observedNeverRadio,
                ex.observedNoLearn,
            });
        }
        batchRecords.clear();
        batchExtras.clear();
    };

    const auto visited = core.visitLocalFileSummaries(roots, [&](const CoreStore::LocalFileSummaryRow &row) {
        if (isCancelled()) return;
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
        const bool supportedAudio = LibraryScanner::isSupportedAudioFile(displayPath);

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

        const bool contentPin = activeFlags->contentPin.contains(row.fileId);
        const bool multiMembership = matchIt->second.size() > 1;
        for (const auto &ref : matchIt->second) {
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIndex];
            if (row.placementVersion < source.version || displayPath != source.path) continue;
            if (!row.hasSummary && row.archive.empty()) continue;

            const std::ptrdiff_t observed = static_cast<std::ptrdiff_t>(buildInput.tracks.size() + batchRecords.size() + 1);
            if (observed > budgets.maxRecords)
                throw AsyncStoreRejection(searchRecordBudgetError(budgets.maxRecords, observed));

            Search::SearchRecord record;
            BatchExtra extra;
            extra.supportedAudio = supportedAudio;
            extra.contentPin = contentPin;
            extra.multiMembership = multiMembership;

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
                extra.originalDate = row.originalDate;
                extra.fileTitle = record.title;
                extra.fileAlbumArtist = row.albumArtistName;
                extra.fileAlbumTitle = row.albumTitle;
                extra.fileDate = record.date;
                extra.fileOriginalDate = extra.originalDate;
                extra.fileTrackNumber = row.trackNumber;
                extra.fileDiscNumber = row.discNumber;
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
                if (row.hasRadioSummary) {
                    extra.hasRadioSummary = true;
                    extra.foldedGenres = splitUnitSeparated(row.genres);
                    extra.mediaTags = splitUnitSeparated(row.mediaTags);
                    extra.mbRecordingId = row.mbRecordingId;
                    extra.mbReleaseGroupId = row.mbReleaseGroupId;
                } else if (!row.archive.empty()) {
                    ensureFallback();
                    extra.hasRadioSummary = true;
                    extra.foldedGenres = fallbackSummary.foldedGenres;
                    extra.mediaTags = fallbackSummary.mediaTags;
                    extra.mbRecordingId = fallbackSummary.mbRecordingId;
                    extra.mbReleaseGroupId = fallbackSummary.mbReleaseGroupId;
                }
            } else {
                ensureFallback();
                record.title = fallbackSummary.title;
                record.artistName = fallbackSummary.artistName;
                record.date = fallbackSummary.date;
                extra.originalDate = fallbackSummary.originalDate;
                extra.fileTitle = record.title;
                extra.fileAlbumArtist = fallbackSummary.albumArtistName;
                extra.fileAlbumTitle = fallbackSummary.albumTitle;
                extra.fileDate = record.date;
                extra.fileOriginalDate = extra.originalDate;
                extra.fileTrackNumber = fallbackSummary.trackNumber;
                extra.fileDiscNumber = fallbackSummary.discNumber;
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
                extra.hasRadioSummary = true;
                extra.foldedGenres = fallbackSummary.foldedGenres;
                extra.mediaTags = fallbackSummary.mediaTags;
                extra.mbRecordingId = fallbackSummary.mbRecordingId;
                extra.mbReleaseGroupId = fallbackSummary.mbReleaseGroupId;
            }

            auto identity = album.identity(source);
            record.albumArtistName = album.display.albumArtistName;
            record.albumTitle = album.display.title;
            if (!album.display.date.empty()) record.date = album.display.date;
            if (!album.display.originalDate.empty()) extra.originalDate = album.display.originalDate;
            if (source.position > 0) record.trackNumber = source.position;
            if (source.medium > 0) record.discNumber = source.medium;
            if (!source.title.empty()) record.title = source.title;
            if (record.title.empty()) record.title = record.filename;

            extra.fileRating = fileRating;
            record.rating0To100 = fileRating;
            if (!identity.recording.empty()) {
                const auto ratingIt = activeRatings->find(identity.recording);
                if (ratingIt != activeRatings->end() && ratingIt->second.state != PersonalState::Unobserved) {
                    extra.hasUserRating = ratingIt->second.state == PersonalState::Set
                        || ratingIt->second.state == PersonalState::Cleared;
                    record.rating0To100 = ratingIt->second.score
                        ? static_cast<int>(*ratingIt->second.score) : Rating::unset;
                }
            }
            if (!extra.hasUserRating && !identity.observedRecording.empty()
                && identity.observedRecording != identity.recording) {
                const auto ratingIt = activeRatings->find(identity.observedRecording);
                if (ratingIt != activeRatings->end() && ratingIt->second.state != PersonalState::Unobserved) {
                    extra.hasUserRating = ratingIt->second.state == PersonalState::Set
                        || ratingIt->second.state == PersonalState::Cleared;
                    record.rating0To100 = ratingIt->second.score
                        ? static_cast<int>(*ratingIt->second.score) : Rating::unset;
                }
            }

            const std::string &obsRecUtf8 = identity.observedRecording;
            const std::string &recUtf8 = identity.recording;
            const std::string &canonUtf8 = identity.canonicalRecording;
            const auto hasCanonicalFlag = [&](const std::set<std::string, std::less<>> &expanded) {
                if (expanded.empty()) return false;
                for (const std::string *id : {&obsRecUtf8, &recUtf8, &canonUtf8}) {
                    if (id->empty()) continue;
                    if (expanded.contains(*id)) return true;
                    if (!recordingAliases->empty()) {
                        if (const auto it = recordingAliases->find(*id);
                            it != recordingAliases->end() && expanded.contains(it->second)) {
                            return true;
                        }
                    }
                }
                return false;
            };
            extra.neverRadio = hasCanonicalFlag(expandedNeverRadio);
            extra.noLearn = hasCanonicalFlag(expandedNoLearn);
            extra.observedNeverRadio = !obsRecUtf8.empty() && activeFlags->neverRadio.contains(obsRecUtf8);
            extra.observedNoLearn = !obsRecUtf8.empty() && activeFlags->noLearn.contains(obsRecUtf8);

            record.localCatalogue = std::move(identity);
            batchRecords.push_back(std::move(record));
            batchExtras.push_back(std::move(extra));
            if (batchRecords.size() == 3000) flushBatch();
        }
    }, cancelled, &excluded);
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), "search_index"));
    if (isCancelled()) return out;
    flushBatch();

    sourcesByFile.clear();
    activeRatings->clear();

    // Transfer BrowseIndex into CatalogueBuildInput before freeing it.
    buildInput.browseAlbums.reserve(browse.albums.size());
    for (auto &[albumKey, alb] : browse.albums) {
        if (isCancelled()) return out;
        CatalogueBuildBrowseAlbum dst;
        dst.key = albumKey;
        dst.display = std::move(alb.display);
        dst.artistKey = std::move(alb.artistKey);
        dst.commonAlbumArtists = std::move(alb.commonAlbumArtists);
        dst.sources.reserve(alb.sources.size());
        for (auto &src : alb.sources) {
            dst.sources.push_back({
                std::move(src.path),
                std::move(src.file),
                std::move(src.slot),
                std::move(src.title),
                std::move(src.evidence),
                src.version,
                src.medium,
                src.position,
            });
        }
        buildInput.browseAlbums.push_back(std::move(dst));
    }
    buildInput.browseArtists.reserve(browse.artists.size());
    for (auto &[artistKey, art] : browse.artists) {
        if (isCancelled()) return out;
        CatalogueBuildBrowseArtist dst;
        dst.key = artistKey;
        dst.display = std::move(art.display);
        dst.albumKeys.reserve(art.albums.size());
        for (const auto &[k, indices] : art.albums) {
            dst.albumKeys.push_back(k);
        }
        buildInput.browseArtists.push_back(std::move(dst));
    }
    browse = {};

    const auto mpd = core.visitMpdTracks([&](const CoreMpdTrack &row) {
        if (isCancelled()) return false;
        const std::ptrdiff_t observed = static_cast<std::ptrdiff_t>(buildInput.tracks.size() + batchRecords.size() + 1);
        if (observed > budgets.maxRecords)
            throw AsyncStoreRejection(searchRecordBudgetError(budgets.maxRecords, observed));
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
        auto record = Search::recordFromTrack(track);
        record.source = Search::TrackSource::Mpd;
        BatchExtra extra;
        extra.originalDate = track.originalDate;
        extra.mbRecordingId = track.musicBrainz.recordingId;
        extra.mbReleaseGroupId = track.musicBrainz.releaseGroupId;
        extra.fileRating = track.rating0To100;
        extra.hasUserRating = track.hasUserRating;
        batchRecords.push_back(std::move(record));
        batchExtras.push_back(std::move(extra));
        if (batchRecords.size() == 3000) flushBatch();
        return true;
    });
    if (!mpd) throw AsyncStoreRejection(Async::errorFromCore(mpd.error(), "search_index"));
    if (isCancelled()) return out;
    flushBatch();

    if (writeProjectionFile && !out.stamp.empty() && isPathMmapSafe(destPath)) {
        if (writeCatalogueProjection(destPath, out.stamp, buildInput, cancelled)) {
            auto mapped = CatalogueSnapshot::open(destPath, out.stamp);
            if (mapped) {
                CatalogueRegistry::publishCached(destPath, mapped, deltaVersionBefore);
                out.snapshot = std::move(mapped);
                out.ok = true;
                buildInput = {};
                AllocatorTuning::reclaimUnusedMemory();
                return out;
            }
        }
    }

    if (isCancelled()) return out;
    out.fallbackRecords.reserve(buildInput.tracks.size());
    for (auto &tr : buildInput.tracks) {
        out.fallbackRecords.push_back(std::move(tr.record));
    }
    buildInput = {};
    out.ok = true;
    AllocatorTuning::reclaimUnusedMemory();
    return out;
}

BrowseAlbum browseAlbumFromSnapshot(const CatalogueSnapshot &snapshot, std::uint32_t albumIndex)
{
    BrowseAlbum out;
    const auto albums = snapshot.browseAlbums();
    if (albumIndex >= albums.size()) return out;
    const PackedBrowseAlbum &src = albums[albumIndex];
    out.display = snapshot.materializeBrowseAlbum(albumIndex);
    out.artistKey = snapshot.str(src.artistKey);
    const auto commonRefs = snapshot.stringRefSlice(src.commonArtistsOff, src.commonArtistsLen);
    out.commonAlbumArtists.reserve(commonRefs.size());
    for (const StringRef ref : commonRefs) out.commonAlbumArtists.push_back(snapshot.str(ref));

    const auto allSources = snapshot.browseSources();
    if (src.sourcesLen > 0 && src.sourcesOff <= allSources.size()
        && src.sourcesLen <= allSources.size() - src.sourcesOff) {
        out.sources.reserve(src.sourcesLen);
        for (std::uint32_t i = 0; i < src.sourcesLen; ++i) {
            const PackedBrowseSource &pbs = allSources[src.sourcesOff + i];
            out.sources.push_back({
                snapshot.str(pbs.path),
                snapshot.str(pbs.fileId),
                snapshot.str(pbs.slot),
                pbs.version,
                pbs.medium,
                pbs.position,
                snapshot.str(pbs.title),
                snapshot.blob(pbs.evidence),
            });
        }
    }
    return out;
}

} // namespace muzaiten::projections
