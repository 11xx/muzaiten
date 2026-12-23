#include "search/SearchSource.h"
#include "core/AllocatorTuning.h"

#include "core/MetadataBlob.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/ScopeGuard.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/DirectoryExclusion.h"

#include <QHash>
#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <vector>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace Search {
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
CacheSignature buildSelectedSignature(const Database &profile, const CorePath &path, const CoreStore &core,
    std::optional<std::vector<std::string>> *outRoots,
    std::vector<std::string> *outExcluded = nullptr)
{
    const auto revision = core.localCatalogueRevision();
    if (!revision) throw AsyncStoreRejection(Async::errorFromCore(revision.error(), QStringLiteral("search_index")));
    auto roots = configuredLocalRoots(profile, {});
    const auto mpdRevision = core.mpdCatalogueRevision();
    if (!mpdRevision) throw AsyncStoreRejection(Async::errorFromCore(mpdRevision.error(), QStringLiteral("search_index")));
    auto excluded = profile.effectiveExcludedDirectories();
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
    CacheSignature signature = IndexCache::sourceSignature(QString::fromStdString(revision->writerOrigin),
        QString::fromStdString(AppPaths::dataDir(path.profilePaths(), false)), 0);
    signature.coreGeneration = QString::fromStdString(revision->localGeneration);
    signature.coreWriterOrigin = QString::fromStdString(revision->writerOrigin);
    signature.coreScopeDigest = QString::fromStdString(muzaiten::native::sha256Hex(scope.bytes()));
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
    if (!core) throw AsyncStoreRejection(Async::errorFromCore(core.error(), QStringLiteral("search_index")));
    m_core = std::make_unique<CoreStore>(std::move(*core));
    m_signature = buildSelectedSignature(profile, path, *m_core, &m_roots, &m_excludedDirectories);
}

SelectedSearchSource::~SelectedSearchSource() = default;

QVector<SearchRecord> SelectedSearchSource::read(const std::function<bool()> &cancelled) const
{
    LocalCatalogue::BrowseIndex browse;
    {
        CoreStore::ExcludedDirectoriesScope excludedScope(*m_core, &m_excludedDirectories);
        browse = makeBrowseIndex(*m_core, {m_signature.coreGeneration.toStdString(),
            m_signature.coreWriterOrigin.toStdString(), m_signature.catalogueRevision}, m_roots, false, cancelled,
            m_budgets.browseMemoryBytes);
    }
    if (cancelled()) return {};

    const auto install = m_core->installation();
    if (!install) throw AsyncStoreRejection(Async::errorFromCore(install.error(), QStringLiteral("search_index")));
    auto activeRatings = m_core->allActiveRatings(install->listener, {}, {{}, cancelled});
    if (!activeRatings) throw AsyncStoreRejection(Async::errorFromCore(activeRatings.error(), QStringLiteral("search_index")));
    if (cancelled()) return {};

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

    QVector<SearchRecord> records, batch;
    records.reserve(std::min<qsizetype>(estimatedFiles, m_budgets.maxRecords));
    batch.reserve(3000);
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
    const auto foldBatch = [&] {
        foldRecordBatch(batch, &pool);
        records.append(std::move(batch));
        batch.clear();
    };

    const auto visited = m_core->visitLocalFileSummaries(m_roots, [&](const CoreStore::LocalFileSummaryRow &row) {
        if (cancelled()) return;
        const QByteArray fileKey(row.fileId.data(), static_cast<qsizetype>(row.fileId.size()));
        const auto matchIt = sourcesByFile.constFind(fileKey);
        if (matchIt == sourcesByFile.cend()) return;

        const QString displayPath = representablePath(row.path);
        if (displayPath.isEmpty()) return;
        const qsizetype lastSlash = displayPath.lastIndexOf(u'/');
        const QString filename = lastSlash >= 0 ? displayPath.mid(lastSlash + 1) : displayPath;
        const qsizetype lastDot = filename.lastIndexOf(u'.');
        const QString suffix = lastDot > 0 ? filename.mid(lastDot + 1).toLower() : QString{};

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
        for (const auto &ref : matchIt.value()) {
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIndex];
            if (row.placementVersion < source.version || displayPath != source.path) continue;
            if (!row.hasSummary && row.archive.empty()) continue;

            const qsizetype observed = records.size() + batch.size() + 1;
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
                record.title = fromUtf8(row.title);
                record.artistName = intern(fromUtf8(row.artistName));
                record.date = intern(fromUtf8(row.date));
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
            } else {
                ensureFallback();
                record.title = fromUtf8(fallbackSummary.title);
                record.artistName = intern(fromUtf8(fallbackSummary.artistName));
                record.date = intern(fromUtf8(fallbackSummary.date));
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
            }

            auto identity = album.identity(source);
            identity.artistKey = intern(identity.artistKey);
            identity.albumKey = intern(identity.albumKey);
            identity.release = intern(identity.release);
            for (QString &artistId : identity.albumArtists) artistId = intern(artistId);
            record.albumArtistName = intern(album.display.albumArtistName);
            record.albumTitle = intern(album.display.title);
            if (!album.display.date.isEmpty()) record.date = intern(album.display.date);
            if (source.position > 0) record.trackNumber = source.position;
            if (source.medium > 0) record.discNumber = source.medium;
            if (!source.title.isEmpty()) record.title = source.title;
            if (record.title.isEmpty()) record.title = record.filename;

            record.rating0To100 = fileRating;
            if (!identity.recording.isEmpty()) {
                const auto ratingIt = activeRatings->find(identity.recording.toStdString());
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
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), QStringLiteral("search_index")));
    if (cancelled()) return {};
    if (!batch.isEmpty()) foldBatch();

    sourcesByFile.clear();
    browse = {};
    activeRatings->clear();

    const auto mpd = m_core->visitMpdTracks([&](const CoreMpdTrack &row) {
        if (cancelled()) return false;
        const qsizetype observed = records.size() + batch.size() + 1;
        if (observed > m_budgets.maxRecords)
            throw AsyncStoreRejection(searchRecordBudgetError(m_budgets.maxRecords, observed));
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
        auto record = recordFromTrack(track);
        record.source = TrackSource::Mpd;
        batch.push_back(std::move(record));
        if (batch.size() == 3000) foldBatch();
        return true;
    });
    if (!mpd) throw AsyncStoreRejection(Async::errorFromCore(mpd.error(), QStringLiteral("search_index")));
    if (cancelled()) return {};
    if (!batch.isEmpty()) foldBatch();
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
    return records;
}

QString scopedCachePath(const CorePath *path)
{
    if (!path) return IndexCache::defaultPath();
    const std::filesystem::path p = std::filesystem::path(AppPaths::cacheDir(path->profilePaths(), true))
        / ("search-index-" + path->generationId().text() + ".cache");
    const std::string s = p.string();
    return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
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

} // namespace Search
