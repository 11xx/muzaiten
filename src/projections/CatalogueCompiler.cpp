#include "projections/CatalogueCompiler.h"

#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "core/MetadataBlob.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CatalogueChanges.h"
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
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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

// Folds rows in batches on their way into a list of build tracks.
class TrackRows {
public:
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

    TrackRows(std::vector<CatalogueBuildTrack> &rows, std::ptrdiff_t limit)
        : out(rows)
        , maxRecords(limit)
    {
        batchRecords.reserve(batchSize);
        batchExtras.reserve(batchSize);
    }

    void checkLimit() const
    {
        const std::ptrdiff_t observed = static_cast<std::ptrdiff_t>(out.size() + batchRecords.size() + 1);
        if (observed > maxRecords) throw AsyncStoreRejection(searchRecordBudgetError(maxRecords, observed));
    }

    void add(Search::SearchRecord record, BatchExtra extra)
    {
        batchRecords.push_back(std::move(record));
        batchExtras.push_back(std::move(extra));
        if (batchRecords.size() == batchSize) flush();
    }

    void flush()
    {
        if (batchRecords.empty()) return;
        Search::foldRecordBatch(batchRecords, &pool);
        for (std::size_t i = 0; i < batchRecords.size(); ++i) {
            auto &ex = batchExtras[i];
            out.push_back({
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
    }

private:
    static constexpr std::size_t batchSize = 3000;
    std::vector<CatalogueBuildTrack> &out;
    std::ptrdiff_t maxRecords = 0;
    std::vector<Search::SearchRecord> batchRecords;
    std::vector<BatchExtra> batchExtras;
    std::unordered_map<std::string, std::string> pool;
};

// Personal state that the rows repeat.
struct PersonalRows {
    std::map<std::string, ActiveRating, std::less<>> ratings;
    CoreStore::ActiveRadioFlags flags;
    std::map<std::string, std::string, std::less<>> aliases;
    std::set<std::string, std::less<>> neverRadio, noLearn;

    // Reads the ratings of `subjects`, or every rating when there is no list.
    static PersonalRows read(const CoreStore &core, const std::vector<std::string> *subjects,
                              const std::function<bool()> &cancelled)
    {
        PersonalRows state;
        const auto install = require(core.installation());
        if (subjects) {
            for (std::size_t at = 0; at < subjects->size(); at += maxCoreViewPage) {
                const auto page = std::span(*subjects).subspan(at, std::min<std::size_t>(maxCoreViewPage, subjects->size() - at));
                auto active = require(core.activeRatings(install.listener, page, {}, {{}, cancelled}));
                for (std::size_t i = 0; i < page.size(); ++i) state.ratings.emplace(page[i], std::move(active[i]));
            }
        } else {
            state.ratings = require(core.allActiveRatings(install.listener, {}, {{}, cancelled}));
        }
        if (cancelled && cancelled()) return state;
        state.flags = require(core.allActiveRadioFlags(install.listener, {{}, cancelled}));
        if (cancelled && cancelled()) return state;
        state.aliases = require(core.allRecordingAliases(cancelled));
        state.neverRadio = state.expand(state.flags.neverRadio);
        state.noLearn = state.expand(state.flags.noLearn);
        return state;
    }

private:
    template<class T>
    static T require(CoreResult<T> result)
    {
        if (!result) throw AsyncStoreRejection(Async::errorFromCore(result.error(), "search_index"));
        return std::move(*result);
    }

    std::set<std::string, std::less<>> expand(const std::set<std::string, std::less<>> &raw) const
    {
        auto expanded = raw;
        if (aliases.empty()) return expanded;
        for (const std::string &subject : raw)
            if (const auto it = aliases.find(subject); it != aliases.end()) expanded.insert(it->second);
        return expanded;
    }
};

// Appends one row for each place that a browse index gives a file, in the
// order of localRowBefore.
void collectLocalRows(const CoreStore &core, const std::optional<std::vector<std::string>> &roots,
                      const std::vector<std::string> &excluded, const BrowseIndex &browse,
                      const PersonalRows &personal, std::vector<CatalogueBuildTrack> &tracks,
                      std::ptrdiff_t maxRecords, const std::function<bool()> &cancelled,
                      const std::vector<std::string> *files = nullptr)
{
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
    const auto first = static_cast<std::ptrdiff_t>(tracks.size());
    TrackRows rows(tracks, maxRecords);
    std::unordered_set<std::string_view> seen;
    const auto visitRow = [&](const CoreStore::LocalFileSummaryRow &row) {
        if (cancelled && cancelled()) return;
        const std::string fileIdStr(row.fileId);
        const auto matchIt = sourcesByFile.find(fileIdStr);
        if (matchIt == sourcesByFile.end()) return;
        seen.insert(matchIt->first);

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

        const bool contentPin = personal.flags.contentPin.contains(row.fileId);
        const bool multiMembership = matchIt->second.size() > 1;
        for (const auto &ref : matchIt->second) {
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIndex];
            if (row.placementVersion < source.version || displayPath != source.path) continue;
            if (!row.hasSummary && row.archive.empty()) continue;

            rows.checkLimit();

            Search::SearchRecord record;
            TrackRows::BatchExtra extra;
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
                const auto ratingIt = personal.ratings.find(identity.recording);
                if (ratingIt != personal.ratings.end() && ratingIt->second.state != PersonalState::Unobserved) {
                    extra.hasUserRating = ratingIt->second.state == PersonalState::Set
                        || ratingIt->second.state == PersonalState::Cleared;
                    record.rating0To100 = ratingIt->second.score
                        ? static_cast<int>(*ratingIt->second.score) : Rating::unset;
                }
            }
            if (!extra.hasUserRating && !identity.observedRecording.empty()
                && identity.observedRecording != identity.recording) {
                const auto ratingIt = personal.ratings.find(identity.observedRecording);
                if (ratingIt != personal.ratings.end() && ratingIt->second.state != PersonalState::Unobserved) {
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
                    if (!personal.aliases.empty()) {
                        if (const auto it = personal.aliases.find(*id);
                            it != personal.aliases.end() && expanded.contains(it->second)) {
                            return true;
                        }
                    }
                }
                return false;
            };
            extra.neverRadio = hasCanonicalFlag(personal.neverRadio);
            extra.noLearn = hasCanonicalFlag(personal.noLearn);
            extra.observedNeverRadio = !obsRecUtf8.empty() && personal.flags.neverRadio.contains(obsRecUtf8);
            extra.observedNoLearn = !obsRecUtf8.empty() && personal.flags.noLearn.contains(obsRecUtf8);

            record.localCatalogue = std::move(identity);
            rows.add(std::move(record), std::move(extra));
        }
    };
    const auto require = [](const CoreResult<void> &visited) {
        if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), "search_index"));
    };
    // The browse index holds exactly the files with a current capture, so only
    // the files without a stored summary need theirs.
    std::vector<std::string> rest;
    if (!files) {
        require(core.visitStoredFileSummaries([&](std::string_view file) { return sourcesByFile.contains(std::string(file)); },
            visitRow, cancelled));
        if (cancelled && cancelled()) return;
        for (const auto &[file, sources] : sourcesByFile)
            if (!seen.contains(file)) rest.push_back(file);
        files = &rest;
    }
    if (!files->empty()) require(core.visitLocalFileSummaries(roots, visitRow, cancelled, &excluded, files));
    if (cancelled && cancelled()) return;
    rows.flush();
    const auto added = std::ranges::subrange(tracks.begin() + first, tracks.end());
    if (!std::ranges::is_sorted(added, localRowBefore)) std::ranges::sort(added, localRowBefore);
}

CatalogueBuildBrowseAlbum buildAlbum(const std::string &albumKey, BrowseAlbum &alb)
{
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
    return dst;
}

CatalogueBuildBrowseArtist buildArtist(const std::string &artistKey, BrowseArtist &art)
{
    CatalogueBuildBrowseArtist dst;
    dst.key = artistKey;
    dst.display = std::move(art.display);
    dst.albumKeys.reserve(art.albums.size());
    for (const auto &[k, indices] : art.albums) {
        dst.albumKeys.push_back(k);
    }
    return dst;
}

struct RegistryEntry {
    std::shared_ptr<const CatalogueSnapshot> snapshot;
    std::shared_ptr<CatalogueDelta> delta;
    std::shared_ptr<std::mutex> refresh = std::make_shared<std::mutex>();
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

std::shared_ptr<const CatalogueSnapshot> CatalogueRegistry::latest(const std::string &cachePath)
{
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    const auto it = st.entries.find(cachePath);
    return it != st.entries.end() ? it->second.snapshot : nullptr;
}

void CatalogueRegistry::replaceCached(const std::string &cachePath,
                                      const std::shared_ptr<const CatalogueSnapshot> &expected,
                                      std::shared_ptr<const CatalogueSnapshot> snapshot)
{
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    if (const auto it = st.entries.find(cachePath); it != st.entries.end() && it->second.snapshot == expected)
        it->second.snapshot = std::move(snapshot);
}

std::shared_ptr<std::mutex> CatalogueRegistry::refreshLock(const std::string &cachePath)
{
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    return st.entries[cachePath].refresh;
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

struct CatalogueBuildTurn::State {
    std::mutex mutex;
    std::condition_variable freed;
    bool taken = false;
};

std::shared_ptr<CatalogueBuildTurn::State> CatalogueBuildTurn::stateFor(const std::string &cachePath)
{
    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<State>> states;
    std::scoped_lock lock(mutex);
    auto &state = states[cachePath];
    if (!state) state = std::make_shared<State>();
    return state;
}

CatalogueBuildTurn::CatalogueBuildTurn(std::shared_ptr<State> state) : m_state(std::move(state)) {}

CatalogueBuildTurn::~CatalogueBuildTurn()
{
    {
        std::scoped_lock lock(m_state->mutex);
        m_state->taken = false;
    }
    m_state->freed.notify_one();
}

std::unique_ptr<CatalogueBuildTurn> CatalogueBuildTurn::wait(const std::string &cachePath, const std::function<bool()> &cancelled)
{
    auto state = stateFor(cachePath);
    std::unique_lock lock(state->mutex);
    while (state->taken) {
        if (cancelled()) return nullptr;
        state->freed.wait_for(lock, std::chrono::milliseconds(50));
    }
    state->taken = true;
    return std::unique_ptr<CatalogueBuildTurn>(new CatalogueBuildTurn(state));
}

std::unique_ptr<CatalogueBuildTurn> CatalogueBuildTurn::take(const std::string &cachePath)
{
    auto state = stateFor(cachePath);
    std::scoped_lock lock(state->mutex);
    if (std::exchange(state->taken, true)) return nullptr;
    return std::unique_ptr<CatalogueBuildTurn>(new CatalogueBuildTurn(state));
}

namespace {

// Text left behind by patches before a full build is worth its cost.
constexpr std::size_t kPatchedPoolFloor = 16 * 1024 * 1024;

bool sameScope(const CatalogueSnapshot &snapshot, const Search::CacheSignature &signature)
{
    const auto &meta = snapshot.meta();
    return snapshot.hasBrowseSection()
        && meta.searchCacheFormatVersion == signature.formatVersion
        && meta.foldVersion == signature.foldVersion
        && meta.schemaVersion == signature.schemaVersion
        && snapshot.coreGeneration() == signature.coreGeneration
        && snapshot.coreWriterOrigin() == signature.coreWriterOrigin
        && snapshot.coreScopeDigest() == signature.coreScopeDigest;
}

// Reads the changed files again, together with the files they share an album
// with, and describes how the rows of the base change.
class CatalogueRefresh {
public:
    CatalogueRefresh(CoreStore &store, const CatalogueSnapshot &snapshot,
                     const std::optional<std::vector<std::string>> &selectedRoots,
                     const std::vector<std::string> &excludedDirectories, const std::function<bool()> &stop)
        : core(store), base(snapshot), roots(selectedRoots), excluded(excludedDirectories), cancelled(stop) {}

    std::optional<CataloguePatch> read(const std::vector<std::string> &changed, const Search::CacheSignature &signature)
    {
        CoreStore::ExcludedDirectoriesScope excludedScope(core, &excluded);
        const LocalCatalogueRevision revision{signature.coreGeneration, signature.coreWriterOrigin, signature.catalogueRevision};
        files.insert(changed.begin(), changed.end());
        // Each album is replaced as a whole. A file read for one album can
        // reach another, so repeat until the albums hold no other file.
        BrowseIndex browse;
        for (bool complete = false; !complete;) {
            includeAlbumsOfFiles();
            if (tooMany()) return std::nullopt;
            browse = browseFiles(revision, files);
            if (cancelled()) return std::nullopt;
            complete = true;
            for (const auto &[key, album] : browse.albums)
                if (const auto index = base.findBrowseAlbum(key); index && !albums.contains(*index)) complete = !includeAlbum(*index) && complete;
        }

        CataloguePatch patch;
        patch.catalogueRevision = signature.catalogueRevision;
        patch.files.assign(files.begin(), files.end());
        for (const auto index : albums) patch.removedAlbums.push_back(base.str(base.browseAlbums()[index].key));
        if (!readArtists(browse, revision, patch)) return std::nullopt;

        std::set<std::string> subjects;
        for (const auto &[key, album] : browse.albums)
            for (const auto &source : album.sources) {
                const auto identity = album.identity(source);
                for (const auto *id : {&identity.recording, &identity.observedRecording})
                    if (!id->empty()) subjects.insert(*id);
            }
        const std::vector<std::string> rated(subjects.begin(), subjects.end());
        const auto personal = PersonalRows::read(core, &rated, cancelled);
        if (cancelled()) return std::nullopt;
        collectLocalRows(core, roots, excluded, browse, personal, patch.tracks,
            std::numeric_limits<std::ptrdiff_t>::max(), cancelled, &patch.files);
        if (cancelled()) return std::nullopt;
        for (auto &[key, album] : browse.albums) patch.albums.push_back(buildAlbum(key, album));
        return patch;
    }

private:
    bool tooMany() const
    {
        return files.size() > CatalogueChangeLog::maxFiles && files.size() > base.trackCount() / 4;
    }

    BrowseIndex browseFiles(const LocalCatalogueRevision &revision, const std::set<std::string, std::less<>> &selected)
    {
        const std::vector<std::string> list(selected.begin(), selected.end());
        return makeBrowseIndex(core, revision, roots, /*showPlaceholders=*/false, cancelled,
            Search::SelectedSearchSource::Budgets{}.browseMemoryBytes, BrowseGroupMode::AlbumArtist, &list);
    }

    std::span<const PackedBrowseSource> sources(std::uint32_t album) const
    {
        const auto &row = base.browseAlbums()[album];
        const auto all = base.browseSources();
        if (row.sourcesOff > all.size() || row.sourcesLen > all.size() - row.sourcesOff) return {};
        return all.subspan(row.sourcesOff, row.sourcesLen);
    }

    std::span<const std::uint32_t> albumsOf(const PackedBrowseArtist &artist) const
    {
        const auto all = base.browseArtistAlbums();
        if (artist.albumsOff > all.size() || artist.albumsLen > all.size() - artist.albumsOff) return {};
        return all.subspan(artist.albumsOff, artist.albumsLen);
    }

    // True when the album adds files.
    bool includeAlbum(std::uint32_t index)
    {
        albums.insert(index);
        bool added = false;
        for (const auto &source : sources(index)) added |= files.insert(base.str(source.fileId)).second;
        return added;
    }

    void includeAlbumsOfFiles()
    {
        // Rows lead to the album of a file, unless some file has an album but
        // no row of its own.
        const auto rows = base.tracks();
        const auto local = std::ranges::partition_point(rows, [](const auto &row) { return !(row.flags & TrackFlagMpd); }) - rows.begin();
        if (static_cast<std::size_t>(local) == base.browseSources().size()) {
            for (std::vector<std::string> pending; ; ) {
                std::ranges::set_difference(files, seen, std::back_inserter(pending));
                if (pending.empty()) break;
                seen.insert(pending.begin(), pending.end());
                const auto paths = core.localFilePaths(pending);
                if (!paths) throw AsyncStoreRejection(Async::errorFromCore(paths.error(), "search_index"));
                pending.clear();
                for (const auto &path : *paths)
                    base.forEachTrackByPath(representablePath(path), [&](std::uint32_t row) {
                        if (!files.contains(base.string(rows[row].fileId))) return;
                        located.insert(base.str(rows[row].fileId));
                        if (const auto album = base.findBrowseAlbum(base.string(rows[row].albumKey)); album && !albums.contains(*album))
                            includeAlbum(*album);
                    });
            }
            // A moved file still has its album under the former path.
            if (std::ranges::includes(located, files)) return;
        }
        const auto count = static_cast<std::uint32_t>(base.browseAlbums().size());
        for (bool added = true; added;) {
            added = false;
            const std::unordered_set<std::string_view> wanted(files.begin(), files.end());
            std::vector<std::uint32_t> found;
            for (std::uint32_t index = 0; index < count; ++index)
                if (std::ranges::any_of(sources(index), [&](const auto &source) { return wanted.contains(base.string(source.fileId)); })
                    && !albums.contains(index)) found.push_back(index);
            for (const auto index : found) added |= includeAlbum(index);
        }
    }

    using FileKey = std::pair<std::string, std::string>;
    FileKey firstFile(std::uint32_t album) const
    {
        std::pair<std::string_view, std::string_view> first;
        for (const auto &source : sources(album)) {
            const std::pair key(base.string(source.path), base.string(source.fileId));
            if (first.second.empty() || key < first) first = key;
        }
        return {std::string(first.first), std::string(first.second)};
    }

    // The first file by path names an artist. When it can lie outside the
    // changed albums, those albums are read too but keep their rows.
    bool readArtists(BrowseIndex &browse, const LocalCatalogueRevision &revision, CataloguePatch &patch)
    {
        struct Pending {
            BrowseArtist artist;
            std::vector<std::pair<FileKey, std::uint32_t>> others; // descending
        };
        std::map<std::string, Pending> touched;
        for (auto &[key, artist] : browse.artists) touched[key].artist = artist;
        for (const auto &row : base.browseArtists())
            if (std::ranges::any_of(albumsOf(row), [&](auto album) { return albums.contains(album); })) touched[base.str(row.key)];
        for (auto &[key, pending] : touched) {
            const auto held = base.findBrowseArtist(key);
            if (!held) continue;
            for (const auto album : albumsOf(base.browseArtists()[*held]))
                if (!albums.contains(album) && album < base.browseAlbums().size())
                    pending.others.emplace_back(firstFile(album), album);
            std::ranges::sort(pending.others, std::greater<>());
        }
        for (;;) {
            std::set<std::string, std::less<>> selected;
            bool done = true;
            for (auto &[key, pending] : touched) {
                if (pending.others.empty()) continue;
                const auto &artist = pending.artist;
                const auto &[first, album] = pending.others.back();
                if (!artist.firstFile.empty() && FileKey(artist.firstPath, artist.firstFile) < first) {
                    pending.others.clear();
                    continue;
                }
                for (const auto &source : sources(album)) selected.insert(base.str(source.fileId));
                pending.others.pop_back();
                done = false;
            }
            if (done) break;
            const auto witnesses = browseFiles(revision, selected);
            if (cancelled()) return false;
            for (auto &[key, pending] : touched) {
                const auto found = witnesses.artists.find(key);
                if (found == witnesses.artists.end()) continue;
                const auto &seen = found->second;
                auto &artist = pending.artist;
                if (artist.firstFile.empty()
                    || std::tie(seen.firstPath, seen.firstFile) < std::tie(artist.firstPath, artist.firstFile)) {
                    artist.display = seen.display;
                    artist.firstPath = seen.firstPath;
                    artist.firstFile = seen.firstFile;
                }
            }
        }
        for (auto &[key, pending] : touched) {
            pending.artist.albums.clear();
            if (const auto found = browse.artists.find(key); found != browse.artists.end())
                pending.artist.albums = std::move(found->second.albums);
            patch.artists.push_back(buildArtist(key, pending.artist));
        }
        return true;
    }

    CoreStore &core;
    const CatalogueSnapshot &base;
    const std::optional<std::vector<std::string>> &roots;
    const std::vector<std::string> &excluded;
    const std::function<bool()> &cancelled;
    std::set<std::string, std::less<>> files, seen, located;
    std::set<std::uint32_t> albums;
};

// Paths of the patch that the base does not list with the same recording.
std::vector<std::string> replacedPaths(const CatalogueSnapshot &base, const CatalogueSnapshot &current, const CataloguePatch &patch)
{
    const auto recording = [](const CatalogueSnapshot &snapshot, std::uint32_t row) {
        const auto &track = snapshot.tracks()[row];
        return snapshot.string(track.observedRecording.empty() ? track.recording : track.observedRecording);
    };
    std::vector<std::string> out;
    for (const auto &changed : patch.tracks) {
        const auto &path = changed.record.path;
        const auto row = current.findFirstTrackByPath(path);
        bool same = false;
        if (row) base.forEachTrackByPath(path, [&](std::uint32_t before) { same |= recording(base, before) == recording(current, *row); });
        if (!same) out.push_back(path);
    }
    return out;
}

} // namespace

std::shared_ptr<const CatalogueSnapshot> currentCatalogue(const Database &profile, const CorePath &path, CoreStore &core,
                                                          const std::function<bool()> &cancelled, OpenFailure *failureOut,
                                                          std::optional<std::uint64_t> overlayBefore)
{
    const std::function<bool()> stop = [&cancelled] { return cancelled && cancelled(); };
    const auto cachePath = catalogueProjectionPath(path);
    Search::CacheSignature signature;
    std::optional<std::vector<std::string>> roots;
    const auto stamp = buildCatalogueStamp(profile, path, core, &signature, &roots);
    if (stamp.empty()) return nullptr;
    OpenFailure failure = OpenFailure::None;
    auto current = CatalogueRegistry::openCached(cachePath, stamp, {}, &failure);
    if (failureOut) *failureOut = failure;
    if (current || failure == OpenFailure::DisabledByEnv || failure == OpenFailure::NotRegularFile) return current;

    const auto refreshing = CatalogueRegistry::refreshLock(cachePath);
    const std::scoped_lock lock(*refreshing);
    if ((current = CatalogueRegistry::openCached(cachePath, stamp))) return current;
    auto base = CatalogueRegistry::latest(cachePath);
    if (!base || !sameScope(*base, signature)) base = CatalogueSnapshot::open(cachePath);
    if (!base || !sameScope(*base, signature)) return nullptr;
    const auto overlay = CatalogueRegistry::deltaFor(cachePath);
    const auto overlayNow = overlay->version();
    const auto changed = core.changedCatalogueFiles(base->meta().catalogueRevision, signature.catalogueRevision);
    if (!changed || !*changed) return nullptr;
    try {
        const auto excluded = profile.effectiveExcludedDirectories();
        auto patch = CatalogueRefresh(core, *base, roots, excluded, stop).read(**changed, signature);
        if (!patch) return nullptr;
        patch->stamp = stamp;
        current = CatalogueSnapshot::patched(base, *patch);
        // The rating of a former song does not pass to the one at its path.
        if (current && !overlay->isEmpty()) overlay->dropPathRatings(replacedPaths(*base, *current, *patch), overlayNow);
    } catch (const AsyncStoreRejection &) {
        // A full build reports what it cannot read.
        return nullptr;
    }
    // The changed files include those rated or flagged since the base, so the
    // rows hold what the overlay held before the snapshot began.
    if (current) CatalogueRegistry::publishCached(cachePath, current, overlayBefore, /*clearDelta=*/overlayBefore.has_value());
    return current;
}

PersistedCatalogue persistCatalogue(const std::string &cachePath)
{
    const auto snapshot = CatalogueRegistry::latest(cachePath);
    if (!snapshot || !snapshot->isPatched()) return PersistedCatalogue::Current;
    if (snapshot->patchedPoolBytes() > std::max(kPatchedPoolFloor, snapshot->totalBytes() / 4)) return PersistedCatalogue::NeedsBuild;
    if (!isPathMmapSafe(cachePath) || !snapshot->write(cachePath)) return PersistedCatalogue::Failed;
    auto mapped = CatalogueSnapshot::open(cachePath, snapshot->stamp());
    if (!mapped) return PersistedCatalogue::Failed;
    CatalogueRegistry::replaceCached(cachePath, snapshot, std::move(mapped));
    return PersistedCatalogue::Written;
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

    auto personal = PersonalRows::read(core, nullptr, isCancelled);
    if (isCancelled()) return out;
    std::size_t estimatedFiles = 0;
    for (const auto &[albumKey, album] : browse.albums) estimatedFiles += album.sources.size();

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

    collectLocalRows(core, roots, excluded, browse, personal, buildInput.tracks, budgets.maxRecords, isCancelled);
    if (isCancelled()) return out;
    personal = {};

    // Transfer BrowseIndex into CatalogueBuildInput before freeing it.
    buildInput.browseAlbums.reserve(browse.albums.size());
    for (auto &[albumKey, alb] : browse.albums) {
        if (isCancelled()) return out;
        buildInput.browseAlbums.push_back(buildAlbum(albumKey, alb));
    }
    buildInput.browseArtists.reserve(browse.artists.size());
    for (auto &[artistKey, art] : browse.artists) {
        if (isCancelled()) return out;
        buildInput.browseArtists.push_back(buildArtist(artistKey, art));
    }
    browse = {};

    TrackRows rows(buildInput.tracks, budgets.maxRecords);
    const auto mpd = core.visitMpdTracks([&](const CoreMpdTrack &row) {
        if (isCancelled()) return false;
        rows.checkLimit();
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
        TrackRows::BatchExtra extra;
        extra.originalDate = track.originalDate;
        extra.mbRecordingId = track.musicBrainz.recordingId;
        extra.mbReleaseGroupId = track.musicBrainz.releaseGroupId;
        extra.fileRating = track.rating0To100;
        extra.hasUserRating = track.hasUserRating;
        rows.add(std::move(record), std::move(extra));
        return true;
    });
    if (!mpd) throw AsyncStoreRejection(Async::errorFromCore(mpd.error(), "search_index"));
    if (isCancelled()) return out;
    rows.flush();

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

CatalogueCompileResult sharedCatalogueProjection(const Database &profile, const CorePath &path,
    const Search::SelectedSearchSource::Budgets &budgets, const std::function<bool()> &cancelled)
{
    const auto cachePath = catalogueProjectionPath(path);
    const auto turn = CatalogueBuildTurn::wait(cachePath, cancelled);
    if (!turn) return {};
    // Opened after the wait, so it reads the revision that was just published.
    auto core = CoreStore::open(path);
    if (!core) throw AsyncStoreRejection(Async::errorFromCore(core.error(), "search_index"));
    CatalogueCompileResult out;
    out.stamp = buildCatalogueStamp(profile, path, *core, &out.signature);
    if (!out.stamp.empty() && (out.snapshot = CatalogueRegistry::openCached(cachePath, out.stamp))) {
        out.ok = true;
        out.shared = true;
        return out;
    }
    return compileCatalogueProjection(profile, path, *core, budgets, cancelled);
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
