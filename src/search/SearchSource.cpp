#include "search/SearchSource.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LocalCatalogue.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QScopeGuard>
#include <algorithm>
#include <stdexcept>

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
    std::optional<std::vector<std::string>> *outRoots)
{
    const auto revision = core.localCatalogueRevision();
    if (!revision) throw AsyncStoreRejection(Async::errorFromCore(revision.error(), QStringLiteral("search_index")));
    auto roots = configuredLocalRoots(profile, {});
    const auto mpdRevision = core.mpdCatalogueRevision();
    if (!mpdRevision) throw AsyncStoreRejection(Async::errorFromCore(mpdRevision.error(), QStringLiteral("search_index")));
    QByteArray scope;
    QDataStream stream(&scope, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << bool(roots) << *mpdRevision;
    if (roots) {
        std::ranges::sort(*roots);
        for (const auto &root : *roots) stream << QByteArray(root.data(), root.size());
    }
    CacheSignature signature = IndexCache::sourceSignature(QString::fromStdString(revision->writerOrigin),
        AppPaths::dataDir(path.profilePaths(), false), 0);
    signature.coreGeneration = QString::fromStdString(revision->localGeneration);
    signature.coreWriterOrigin = QString::fromStdString(revision->writerOrigin);
    signature.coreScopeDigest = QString::fromLatin1(QCryptographicHash::hash(scope, QCryptographicHash::Sha256).toHex());
    signature.catalogueRevision = revision->revision;
    if (outRoots) *outRoots = std::move(roots);
    return signature;
}
} // namespace

SelectedSearchSource::SelectedSearchSource(const Database &profile, const CorePath &path, Budgets budgets)
    : m_budgets(budgets)
{
    auto core = CoreStore::open(path);
    if (!core) throw AsyncStoreRejection(Async::errorFromCore(core.error(), QStringLiteral("search_index")));
    m_core = std::make_unique<CoreStore>(std::move(*core));
    m_signature = buildSelectedSignature(profile, path, *m_core, &m_roots);
}

SelectedSearchSource::~SelectedSearchSource() = default;

QVector<SearchRecord> SelectedSearchSource::read(const std::function<bool()> &cancelled) const
{
    auto browse = makeBrowseIndex(*m_core, {m_signature.coreGeneration.toStdString(),
        m_signature.coreWriterOrigin.toStdString(), m_signature.catalogueRevision}, m_roots, false, cancelled,
        m_budgets.browseMemoryBytes);
    QVector<SearchRecord> records, batch;
    QHash<QString, QString> pool;
    const auto foldBatch = [&] {
        foldRecordBatch(batch, &pool);
        records.append(std::move(batch));
        batch.clear();
    };
    for (const auto &album : browse.albums) {
        for (const auto &source : album.sources) {
            if (cancelled()) return {};
            const auto visited = m_core->visitLocalFile(QFile::encodeName(source.path).toStdString(),
                {source.file.toStdString(), source.version}, [&](const LocalDirectoryFile &file) {
                    if (file.pending || file.archive.empty()) return;
                    auto track = projectBrowseFile(file, source, album);
                    applyLocalRating(*m_core, track, track.localCatalogue->recording, cancelled);
                    const qsizetype observed = records.size() + batch.size() + 1;
                    if (observed > m_budgets.maxRecords)
                        throw AsyncStoreRejection(searchRecordBudgetError(m_budgets.maxRecords, observed));
                    batch.push_back(recordFromTrack(track));
                }, /*allowNewerVersion=*/true);
            if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), QStringLiteral("search_index")));
            if (batch.size() == 3000) foldBatch();
        }
    }
    if (!batch.isEmpty()) foldBatch();
    const auto mpd = m_core->visitMpdTracks([&](const Track &track) {
        if (cancelled()) return false;
        const qsizetype observed = records.size() + batch.size() + 1;
        if (observed > m_budgets.maxRecords)
            throw AsyncStoreRejection(searchRecordBudgetError(m_budgets.maxRecords, observed));
        auto record = recordFromTrack(track);
        record.source = TrackSource::Mpd;
        batch.push_back(std::move(record));
        if (batch.size() == 3000) foldBatch();
        return true;
    });
    if (!mpd) throw AsyncStoreRejection(Async::errorFromCore(mpd.error(), QStringLiteral("search_index")));
    if (cancelled()) return {};
    if (!batch.isEmpty()) foldBatch();
    return records;
}

QString scopedCachePath(const CorePath *path)
{
    if (!path) return IndexCache::defaultPath();
    return QDir(AppPaths::cacheDir(path->profilePaths(), true)).filePath(
        QStringLiteral("search-index-%1.cache").arg(QString::fromStdString(path->generationId().text())));
}

CacheSignature readSelectedSignature(const Database &profile, const CorePath &path, const CoreStore &core)
{
    return buildSelectedSignature(profile, path, core, nullptr);
}

CacheSignature liveSignature(Database &profile, const CorePath *path)
{
    if (!path) return IndexCache::currentSignature(profile);
    if (!profile.beginTransaction()) return {};
    const auto rollback = qScopeGuard([&profile] { profile.rollbackTransaction(); });
    try {
        return SelectedSearchSource(profile, *path).signature();
    } catch (const std::exception &) {
        return {};
    }
}

} // namespace Search
