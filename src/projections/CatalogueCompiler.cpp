#include "projections/CatalogueCompiler.h"

#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "core/MetadataBlob.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/LibraryScanner.h"
#include "search/SearchRecord.h"

#include <QHash>

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <unordered_map>

namespace muzaiten::projections {

using namespace muzaiten::domain;
using namespace LocalCatalogue;

namespace {

Async::Error searchRecordBudgetError(qsizetype limit, qsizetype observed)
{
    Async::Error err;
    err.kind = Async::ErrorKind::BudgetRefused;
    err.code = Async::errorKindCode(err.kind);
    err.operation = QStringLiteral("search_index");
    err.resourceKind = QStringLiteral("records");
    err.unit = QStringLiteral("tracks");
    err.budget = static_cast<qint64>(limit);
    err.observed = static_cast<qint64>(observed);
    err.message = QStringLiteral("The selected search index exceeds the record limit");
    return err;
}

QStringList splitUnitSeparated(std::string_view raw)
{
    QStringList out;
    if (raw.empty()) return out;
    std::size_t pos = 0;
    while (pos <= raw.size()) {
        const std::size_t next = raw.find('\x1F', pos);
        const std::size_t end = next == std::string_view::npos ? raw.size() : next;
        if (end > pos) {
            out.push_back(QString::fromUtf8(raw.data() + pos, static_cast<qsizetype>(end - pos)));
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

std::string pathKey(const QString &cachePath)
{
    const QByteArray utf8 = cachePath.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

} // namespace

QString catalogueProjectionPath(const CorePath &path)
{
    const QString cacheDir = QString::fromStdString(AppPaths::cacheDir(path.profilePaths(), true));
    const std::filesystem::path dest = std::filesystem::path(pathKey(cacheDir))
        / "projections"
        / ("catalogue-" + path.generationId().text() + ".idx");
    const std::string s = dest.string();
    return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
}

std::string catalogueStampFromSignature(const Search::CacheSignature &signature)
{
    if (!signature.valid() || signature.coreGeneration.isEmpty()) return {};
    std::string stamp;
    stamp.reserve(256);
    stamp.append("cat1|f=");
    stamp.append(std::to_string(signature.formatVersion));
    stamp.append("|fold=");
    stamp.append(std::to_string(signature.foldVersion));
    stamp.append("|sch=");
    stamp.append(std::to_string(signature.schemaVersion));
    stamp.append("|gen=");
    stamp.append(signature.coreGeneration.toStdString());
    stamp.append("|orig=");
    stamp.append(signature.coreWriterOrigin.toStdString());
    stamp.append("|scope=");
    stamp.append(signature.coreScopeDigest.toStdString());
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
    if (!revision) throw AsyncStoreRejection(Async::errorFromCore(revision.error(), QStringLiteral("search_index")));
    auto roots = configuredLocalRoots(profile, {});
    const auto mpdRevision = core.mpdCatalogueRevision();
    if (!mpdRevision) throw AsyncStoreRejection(Async::errorFromCore(mpdRevision.error(), QStringLiteral("search_index")));
    const auto excluded = profile.effectiveExcludedDirectories();
    const std::string excludedKey = muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(excluded);
    muzaiten::native::BinaryWriter scope;
    scope.writeU8(roots ? 1u : 0u);
    {
        scope.writeBe32(static_cast<uint32_t>(mpdRevision->size()));
        scope.writeBytes(mpdRevision->data(), mpdRevision->size());
    }
    if (roots) {
        std::ranges::sort(*roots);
        scope.writeBe32(static_cast<uint32_t>(roots->size()));
        for (const auto &root : *roots) {
            scope.writeBe32(static_cast<uint32_t>(root.size()));
            scope.writeBytes(root);
        }
    }
    scope.writeBe32(static_cast<uint32_t>(excludedKey.size()));
    scope.writeBytes(excludedKey);
    Search::CacheSignature sig = Search::IndexCache::sourceSignature(
        QString::fromStdString(revision->writerOrigin),
        QString::fromStdString(AppPaths::dataDir(path.profilePaths(), false)), 0);
    sig.coreGeneration = QString::fromStdString(revision->localGeneration);
    sig.coreWriterOrigin = QString::fromStdString(revision->writerOrigin);
    sig.coreScopeDigest = QString::fromStdString(muzaiten::native::sha256Hex(scope.bytes()));
    sig.catalogueRevision = revision->revision;
    if (mpdRevisionOut) *mpdRevisionOut = *mpdRevision;
    if (rootsOut) *rootsOut = std::move(roots);
    if (signatureOut) *signatureOut = sig;
    return catalogueStampFromSignature(sig);
}

std::shared_ptr<const CatalogueSnapshot> CatalogueRegistry::openCached(const QString &cachePath,
                                                                       std::string_view expectedStamp,
                                                                       OpenOptions options,
                                                                       OpenFailure *failureOut)
{
    if (cachePath.isEmpty()) {
        if (failureOut) *failureOut = OpenFailure::NotFound;
        return nullptr;
    }
    const std::string key = pathKey(cachePath);
    if (!expectedStamp.empty() && !options.verifyPayloadChecksum && !options.forceRejectFilesystem) {
        auto &st = registryState();
        std::scoped_lock lock(st.mutex);
        if (const auto it = st.entries.find(key); it != st.entries.end() && it->second.snapshot) {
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
        auto &entry = st.entries[key];
        entry.snapshot = opened;
        if (!entry.delta) entry.delta = std::make_shared<CatalogueDelta>();
    }
    return opened;
}

void CatalogueRegistry::publishCached(const QString &cachePath,
                                      std::shared_ptr<const CatalogueSnapshot> snapshot,
                                      std::optional<std::uint64_t> clearDeltaIfVersion,
                                      bool clearDelta)
{
    if (cachePath.isEmpty()) return;
    const std::string key = pathKey(cachePath);
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    auto &entry = st.entries[key];
    entry.snapshot = std::move(snapshot);
    if (!entry.delta) entry.delta = std::make_shared<CatalogueDelta>();
    else if (clearDelta) {
        if (clearDeltaIfVersion) entry.delta->clearIfVersion(*clearDeltaIfVersion);
        else entry.delta->clear();
    }
}

void CatalogueRegistry::invalidate(const QString &cachePath)
{
    if (cachePath.isEmpty()) return;
    const std::string key = pathKey(cachePath);
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    if (const auto it = st.entries.find(key); it != st.entries.end()) {
        it->second.snapshot.reset();
        if (it->second.delta) it->second.delta->clear();
    }
}

std::shared_ptr<CatalogueDelta> CatalogueRegistry::deltaFor(const QString &cachePath)
{
    const std::string key = pathKey(cachePath);
    auto &st = registryState();
    std::scoped_lock lock(st.mutex);
    auto &entry = st.entries[key];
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
    if (!core) throw AsyncStoreRejection(Async::errorFromCore(core.error(), QStringLiteral("search_index")));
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
    std::optional<std::string_view> preparedExcludedKey)
{
    const std::function<bool()> isCancelled = [&cancelled] { return cancelled && cancelled(); };
    CatalogueCompileResult out;
    const QString destPath = catalogueProjectionPath(path);
    const std::uint64_t deltaVersionBefore = CatalogueRegistry::deltaFor(destPath)->version();

    const auto excluded = profile.effectiveExcludedDirectories();
    const std::string excludedKey = muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(excluded);
    std::optional<std::vector<std::string>> roots;
    std::string mpdRevision;
    out.stamp = buildCatalogueStamp(profile, path, core, &out.signature, &roots, &mpdRevision);
    if (isCancelled()) return out;

    const domain::LocalCatalogueRevision revision{out.signature.coreGeneration.toStdString(),
        out.signature.coreWriterOrigin.toStdString(), out.signature.catalogueRevision};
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
    if (!install) throw AsyncStoreRejection(Async::errorFromCore(install.error(), QStringLiteral("search_index")));
    auto activeRatings = core.allActiveRatings(install->listener, {}, {{}, isCancelled});
    if (!activeRatings) throw AsyncStoreRejection(Async::errorFromCore(activeRatings.error(), QStringLiteral("search_index")));
    if (isCancelled()) return out;

    auto activeFlags = core.allActiveRadioFlags(install->listener, {{}, isCancelled});
    if (!activeFlags) throw AsyncStoreRejection(Async::errorFromCore(activeFlags.error(), QStringLiteral("search_index")));
    if (isCancelled()) return out;

    auto recordingAliases = core.allRecordingAliases(isCancelled);
    if (!recordingAliases) throw AsyncStoreRejection(Async::errorFromCore(recordingAliases.error(), QStringLiteral("search_index")));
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
        qsizetype sourceIndex = 0;
    };
    QHash<QByteArray, std::vector<BrowseRef>> sourcesByFile;
    qsizetype estimatedFiles = 0;
    for (const auto &album : browse.albums) estimatedFiles += album.sources.size();
    sourcesByFile.reserve(estimatedFiles);
    for (auto it = browse.albums.cbegin(); it != browse.albums.cend(); ++it) {
        const auto &album = it.value();
        for (qsizetype idx = 0; idx < album.sources.size(); ++idx) {
            sourcesByFile[album.sources[idx].file].push_back({&album, idx});
        }
    }

    CatalogueBuildInput buildInput;
    buildInput.searchCacheFormatVersion = out.signature.formatVersion;
    buildInput.foldVersion = out.signature.foldVersion;
    buildInput.schemaVersion = out.signature.schemaVersion;
    buildInput.catalogueRevision = out.signature.catalogueRevision;
    buildInput.coreGeneration = out.signature.coreGeneration.toStdString();
    buildInput.coreWriterOrigin = out.signature.coreWriterOrigin.toStdString();
    buildInput.coreScopeDigest = out.signature.coreScopeDigest.toStdString();
    buildInput.mpdRevision = std::move(mpdRevision);
    buildInput.hasBrowseSection = true;

    const std::size_t reserveCount = static_cast<std::size_t>(std::min<qsizetype>(estimatedFiles, budgets.maxRecords));
    buildInput.tracks.reserve(reserveCount);

    QVector<Search::SearchRecord> batchRecords;
    struct BatchExtra {
        QString originalDate;
        QString fileTitle;
        QString fileAlbumArtist;
        QString fileAlbumTitle;
        QString fileDate;
        QString fileOriginalDate;
        int fileTrackNumber = 0;
        int fileDiscNumber = 0;
        QString mbRecordingId;
        QString mbReleaseGroupId;
        QStringList foldedGenres;
        QStringList mediaTags;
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

    QHash<QString, QString> pool;
    const auto intern = [&pool](const QString &value) -> QString {
        if (value.isEmpty()) return value;
        const auto it = pool.constFind(value);
        if (it != pool.constEnd()) return it.value();
        pool.insert(value, value);
        return value;
    };
    const auto fromUtf8 = [](std::string_view value) {
        return value.empty() ? QString{} : QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
    };
    const auto flushBatch = [&] {
        if (batchRecords.isEmpty()) return;
        Search::foldRecordBatch(batchRecords, &pool);
        for (qsizetype i = 0; i < batchRecords.size(); ++i) {
            auto &ex = batchExtras[static_cast<std::size_t>(i)];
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
        const QByteArray fileKey(row.fileId.data(), static_cast<qsizetype>(row.fileId.size()));
        const auto matchIt = sourcesByFile.constFind(fileKey);
        if (matchIt == sourcesByFile.cend()) return;

        const QString displayPath = representablePath(row.path);
        if (displayPath.isEmpty()) return;
        const qsizetype lastSlash = displayPath.lastIndexOf(u'/');
        const QString filename = lastSlash >= 0 ? displayPath.mid(lastSlash + 1) : displayPath;
        const qsizetype lastDot = filename.lastIndexOf(u'.');
        const QString suffix = lastDot > 0 ? filename.mid(lastDot + 1).toLower() : QString{};
        const bool supportedAudio = LibraryScanner::isSupportedAudioFile(displayPath);

        MetadataBlob::CapturedSummary fallbackSummary;
        bool decodedFallback = false;
        const auto ensureFallback = [&] {
            if (decodedFallback) return;
            constexpr qint64 maxCaptureBytes = 256 * 1024;
            auto decoded = MetadataBlob::decodeChecked(
                std::span<const std::uint8_t>(row.archive.data(), row.archive.size()),
                row.archiveSize, maxCaptureBytes);
            if (!decoded) {
                Async::Error err;
                err.kind = Async::ErrorKind::MalformedData;
                err.code = Async::errorKindCode(err.kind);
                err.operation = QStringLiteral("project_local_file");
                err.resourceKind = QStringLiteral("metadata_capture");
                err.message = QStringLiteral("Invalid local file capture");
                throw AsyncStoreRejection(std::move(err));
            }
            fallbackSummary = MetadataBlob::summarizeCaptured(*decoded, filename.toStdString());
            decodedFallback = true;
        };

        const QString fileIdStr = fromUtf8(row.fileId);
        const bool contentPin = activeFlags->contentPin.contains(row.fileId);
        const bool multiMembership = matchIt.value().size() > 1;
        for (const auto &ref : matchIt.value()) {
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIndex];
            if (row.placementVersion < source.version || displayPath != source.path) continue;
            if (!row.hasSummary && row.archive.empty()) continue;

            const qsizetype observed = static_cast<qsizetype>(buildInput.tracks.size()) + batchRecords.size() + 1;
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
                record.title = fromUtf8(row.title);
                record.artistName = intern(fromUtf8(row.artistName));
                record.date = intern(fromUtf8(row.date));
                extra.originalDate = intern(fromUtf8(row.originalDate));
                extra.fileTitle = record.title;
                extra.fileAlbumArtist = intern(fromUtf8(row.albumArtistName));
                extra.fileAlbumTitle = intern(fromUtf8(row.albumTitle));
                extra.fileDate = record.date;
                extra.fileOriginalDate = extra.originalDate;
                extra.fileTrackNumber = row.trackNumber;
                extra.fileDiscNumber = row.discNumber;
                record.titleSort = fromUtf8(row.titleSort);
                record.artistSort = fromUtf8(row.artistSort);
                record.albumArtistSort = fromUtf8(row.albumArtistSort);
                record.albumSort = fromUtf8(row.albumSort);
                record.trackNumber = row.trackNumber;
                record.discNumber = row.discNumber;
                record.sampleRateHz = row.sampleRateHz;
                record.bitrateKbps = row.bitrateKbps;
                record.channels = row.channels;
                record.bitDepth = row.bitDepth;
                const QString capturedCodec = fromUtf8(row.codec);
                record.codec = intern(capturedCodec.isEmpty() ? suffix : capturedCodec);
                fileRating = row.fileRating;
                if (row.hasRadioSummary) {
                    extra.hasRadioSummary = true;
                    extra.foldedGenres = splitUnitSeparated(row.genres);
                    extra.mediaTags = splitUnitSeparated(row.mediaTags);
                    extra.mbRecordingId = fromUtf8(row.mbRecordingId);
                    extra.mbReleaseGroupId = fromUtf8(row.mbReleaseGroupId);
                } else if (!row.archive.empty()) {
                    ensureFallback();
                    extra.hasRadioSummary = true;
                    extra.foldedGenres.clear();
                    for (const auto &g : fallbackSummary.foldedGenres) extra.foldedGenres.push_back(fromUtf8(g));
                    extra.mediaTags.clear();
                    for (const auto &m : fallbackSummary.mediaTags) extra.mediaTags.push_back(fromUtf8(m));
                    extra.mbRecordingId = fromUtf8(fallbackSummary.mbRecordingId);
                    extra.mbReleaseGroupId = fromUtf8(fallbackSummary.mbReleaseGroupId);
                }
            } else {
                ensureFallback();
                record.title = fromUtf8(fallbackSummary.title);
                record.artistName = intern(fromUtf8(fallbackSummary.artistName));
                record.date = intern(fromUtf8(fallbackSummary.date));
                extra.originalDate = intern(fromUtf8(fallbackSummary.originalDate));
                extra.fileTitle = record.title;
                extra.fileAlbumArtist = intern(fromUtf8(fallbackSummary.albumArtistName));
                extra.fileAlbumTitle = intern(fromUtf8(fallbackSummary.albumTitle));
                extra.fileDate = record.date;
                extra.fileOriginalDate = extra.originalDate;
                extra.fileTrackNumber = fallbackSummary.trackNumber;
                extra.fileDiscNumber = fallbackSummary.discNumber;
                record.titleSort = fromUtf8(fallbackSummary.titleSort);
                record.artistSort = fromUtf8(fallbackSummary.artistSort);
                record.albumArtistSort = fromUtf8(fallbackSummary.albumArtistSort);
                record.albumSort = fromUtf8(fallbackSummary.albumSort);
                record.trackNumber = fallbackSummary.trackNumber;
                record.discNumber = fallbackSummary.discNumber;
                record.sampleRateHz = fallbackSummary.sampleRateHz;
                record.bitrateKbps = fallbackSummary.bitrateKbps;
                record.channels = fallbackSummary.channels;
                record.bitDepth = fallbackSummary.bitDepth;
                record.codec = intern(fallbackSummary.codec.empty() ? suffix : fromUtf8(fallbackSummary.codec));
                fileRating = fallbackSummary.rating0To100;
                extra.hasRadioSummary = true;
                extra.foldedGenres.clear();
                for (const auto &g : fallbackSummary.foldedGenres) extra.foldedGenres.push_back(fromUtf8(g));
                extra.mediaTags.clear();
                for (const auto &m : fallbackSummary.mediaTags) extra.mediaTags.push_back(fromUtf8(m));
                extra.mbRecordingId = fromUtf8(fallbackSummary.mbRecordingId);
                extra.mbReleaseGroupId = fromUtf8(fallbackSummary.mbReleaseGroupId);
            }

            auto identity = album.identity(source);
            identity.artistKey = intern(identity.artistKey);
            identity.albumKey = intern(identity.albumKey);
            identity.release = intern(identity.release);
            for (QString &artistId : identity.albumArtists) artistId = intern(artistId);
            record.albumArtistName = intern(album.display.albumArtistName);
            record.albumTitle = intern(album.display.title);
            if (!album.display.date.isEmpty()) record.date = intern(album.display.date);
            if (!album.display.originalDate.isEmpty()) extra.originalDate = intern(album.display.originalDate);
            if (source.position > 0) record.trackNumber = source.position;
            if (source.medium > 0) record.discNumber = source.medium;
            if (!source.title.isEmpty()) record.title = source.title;
            if (record.title.isEmpty()) record.title = record.filename;

            extra.fileRating = fileRating;
            record.rating0To100 = fileRating;
            if (!identity.recording.isEmpty()) {
                const std::string recKey = identity.recording.toStdString();
                const auto ratingIt = activeRatings->find(recKey);
                if (ratingIt != activeRatings->end() && ratingIt->second.state != PersonalState::Unobserved) {
                    extra.hasUserRating = ratingIt->second.state == PersonalState::Set
                        || ratingIt->second.state == PersonalState::Cleared;
                    record.rating0To100 = ratingIt->second.score
                        ? static_cast<int>(*ratingIt->second.score) : Rating::unset;
                }
            }
            if (!extra.hasUserRating && !identity.observedRecording.isEmpty()
                && identity.observedRecording != identity.recording) {
                const std::string obsKey = identity.observedRecording.toStdString();
                const auto ratingIt = activeRatings->find(obsKey);
                if (ratingIt != activeRatings->end() && ratingIt->second.state != PersonalState::Unobserved) {
                    extra.hasUserRating = ratingIt->second.state == PersonalState::Set
                        || ratingIt->second.state == PersonalState::Cleared;
                    record.rating0To100 = ratingIt->second.score
                        ? static_cast<int>(*ratingIt->second.score) : Rating::unset;
                }
            }

            const std::string obsRecUtf8 = identity.observedRecording.toStdString();
            const std::string recUtf8 = identity.recording.toStdString();
            const std::string canonUtf8 = identity.canonicalRecording.toStdString();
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
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), QStringLiteral("search_index")));
    if (isCancelled()) return out;
    flushBatch();

    sourcesByFile.clear();
    activeRatings->clear();

    // Transfer BrowseIndex into CatalogueBuildInput before freeing it.
    buildInput.browseAlbums.reserve(static_cast<std::size_t>(browse.albums.size()));
    for (auto it = browse.albums.begin(); it != browse.albums.end(); ++it) {
        if (isCancelled()) return out;
        auto &alb = it.value();
        CatalogueBuildBrowseAlbum dst;
        dst.key = it.key();
        dst.display = std::move(alb.display);
        dst.artistKey = std::move(alb.artistKey);
        dst.commonAlbumArtists = std::move(alb.commonAlbumArtists);
        dst.sources.reserve(static_cast<std::size_t>(alb.sources.size()));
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
    buildInput.browseArtists.reserve(static_cast<std::size_t>(browse.artists.size()));
    for (auto it = browse.artists.begin(); it != browse.artists.end(); ++it) {
        if (isCancelled()) return out;
        auto &art = it.value();
        CatalogueBuildBrowseArtist dst;
        dst.key = it.key();
        dst.display = std::move(art.display);
        dst.albumKeys.reserve(art.albums.size());
        for (auto ait = art.albums.cbegin(); ait != art.albums.cend(); ++ait) {
            dst.albumKeys.push_back(ait.key());
        }
        buildInput.browseArtists.push_back(std::move(dst));
    }
    browse = {};

    const auto mpd = core.visitMpdTracks([&](const CoreMpdTrack &row) {
        if (isCancelled()) return false;
        const qsizetype observed = static_cast<qsizetype>(buildInput.tracks.size()) + batchRecords.size() + 1;
        if (observed > budgets.maxRecords)
            throw AsyncStoreRejection(searchRecordBudgetError(budgets.maxRecords, observed));
        Track track;
        track.path = fromUtf8(row.path);
        track.parentDir = fromUtf8(row.parentDir);
        track.filename = fromUtf8(row.filename);
        track.title = fromUtf8(row.title);
        track.artistName = fromUtf8(row.artistName);
        track.albumArtistName = fromUtf8(row.albumArtistName);
        track.albumTitle = fromUtf8(row.albumTitle);
        track.trackNumber = row.trackNumber;
        track.discNumber = row.discNumber;
        track.durationMs = row.durationMs;
        track.date = fromUtf8(row.date);
        track.musicBrainz.artistId = fromUtf8(row.mbArtistId);
        track.musicBrainz.albumArtistId = fromUtf8(row.mbAlbumArtistId);
        track.musicBrainz.releaseId = fromUtf8(row.mbReleaseId);
        track.musicBrainz.recordingId = fromUtf8(row.mbRecordingId);
        track.musicBrainz.trackId = fromUtf8(row.mbTrackId);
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
    if (!mpd) throw AsyncStoreRejection(Async::errorFromCore(mpd.error(), QStringLiteral("search_index")));
    if (isCancelled()) return out;
    flushBatch();

    if (writeProjectionFile && !out.stamp.empty() && isPathMmapSafe(destPath.toStdString())) {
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
    out.fallbackRecords.reserve(static_cast<qsizetype>(buildInput.tracks.size()));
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
    out.artistKey = snapshot.qstring(src.artistKey);
    const auto commonRefs = snapshot.stringRefSlice(src.commonArtistsOff, src.commonArtistsLen);
    out.commonAlbumArtists.reserve(static_cast<qsizetype>(commonRefs.size()));
    for (const StringRef ref : commonRefs) out.commonAlbumArtists.push_back(snapshot.qstring(ref));

    const auto allSources = snapshot.browseSources();
    if (src.sourcesLen > 0 && src.sourcesOff <= allSources.size()
        && src.sourcesLen <= allSources.size() - src.sourcesOff) {
        out.sources.reserve(static_cast<qsizetype>(src.sourcesLen));
        for (std::uint32_t i = 0; i < src.sourcesLen; ++i) {
            const PackedBrowseSource &pbs = allSources[src.sourcesOff + i];
            const std::string_view fileSv = snapshot.string(pbs.fileId);
            const std::string_view slotSv = snapshot.string(pbs.slot);
            out.sources.push_back({
                snapshot.qstring(pbs.path),
                QByteArray(fileSv.data(), static_cast<qsizetype>(fileSv.size())),
                QByteArray(slotSv.data(), static_cast<qsizetype>(slotSv.size())),
                pbs.version,
                pbs.medium,
                pbs.position,
                snapshot.qstring(pbs.title),
                snapshot.blob(pbs.evidence),
            });
        }
    }
    return out;
}

} // namespace muzaiten::projections
