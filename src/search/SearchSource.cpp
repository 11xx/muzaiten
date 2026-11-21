#include "search/SearchSource.h"

#include "db/Database.h"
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

SelectedSearchSource::SelectedSearchSource(const Database &profile, const CorePath &path)
    : m_profile(profile)
{
    auto core = CoreStore::open(path);
    if (!core) throw std::runtime_error(core.error().detail);
    const auto revision = core->localCatalogueRevision();
    if (!revision) throw std::runtime_error(revision.error().detail);
    m_core = std::make_unique<CoreStore>(std::move(*core));
    m_roots = configuredLocalRoots(profile, {});
    m_mpdDirectory = profile.setting(QStringLiteral("mpd.musicDirectory"));
    QByteArray scope;
    QDataStream stream(&scope, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << bool(m_roots) << m_mpdDirectory;
    if (m_roots) {
        std::ranges::sort(*m_roots);
        for (const auto &root : *m_roots) stream << QByteArray(root.data(), root.size());
    }
    m_signature = IndexCache::currentSignature(profile, true);
    m_signature.coreGeneration = QString::fromStdString(revision->localGeneration);
    m_signature.coreWriterOrigin = QString::fromStdString(revision->writerOrigin);
    m_signature.coreScopeDigest = QString::fromLatin1(QCryptographicHash::hash(scope, QCryptographicHash::Sha256).toHex());
    m_signature.catalogueRevision = revision->revision;
}

SelectedSearchSource::~SelectedSearchSource() = default;

QVector<SearchRecord> SelectedSearchSource::read(const std::function<bool()> &cancelled) const
{
    auto browse = makeBrowseIndex(*m_core, {m_signature.coreGeneration.toStdString(),
        m_signature.coreWriterOrigin.toStdString(), m_signature.catalogueRevision}, m_roots, false, cancelled);
    QVector<SearchRecord> records, batch;
    QHash<QString, QString> pool;
    const auto foldBatch = [&] {
        foldRecordBatch(batch, &pool);
        records.append(std::move(batch));
        batch.clear();
    };
    for (const auto &artist : browse.artists) {
        for (const auto &album : artist.albums) {
            for (const auto &source : album.sources) {
                if (cancelled()) return {};
                const auto visited = m_core->visitLocalFile(QFile::encodeName(source.path).toStdString(),
                    {source.file.toStdString(), source.version}, [&](const LocalDirectoryFile &file) {
                        if (file.pending || file.archive.empty()) return;
                        auto track = projectBrowseFile(file, source, album.display);
                        applyLocalRating(*m_core, track, source.identity.recording, cancelled);
                        if (records.size() + batch.size() >= 300000)
                            throw std::runtime_error("The selected search index exceeds the record limit");
                        batch.push_back(recordFromTrack(track));
                    });
                if (!visited) throw std::runtime_error(visited.error().detail);
                if (batch.size() == 3000) foldBatch();
            }
        }
    }
    if (!batch.isEmpty()) foldBatch();
    auto mpd = m_profile.beginTrackSearchStream(true);
    while (!cancelled() && mpd->nextBatch(3000, batch)) {
        if (records.size() + batch.size() > 300000)
            throw std::runtime_error("The selected search index exceeds the record limit");
        if (!m_mpdDirectory.isEmpty()) {
            for (auto &record : batch) {
                if (QDir::isRelativePath(record.path))
                    record.path = QDir::cleanPath(QDir(m_mpdDirectory).filePath(record.path));
                record.normPath = Fold::foldSegments(record.path);
            }
        }
        records.append(std::move(batch));
    }
    if (!mpd->lastError().isEmpty()) throw std::runtime_error(mpd->lastError().toStdString());
    return records;
}

QString scopedCachePath(const CorePath *path)
{
    if (!path) return IndexCache::defaultPath();
    return QDir(AppPaths::cacheDir(path->profilePaths(), true)).filePath(
        QStringLiteral("search-index-%1.cache").arg(QString::fromStdString(path->generationId().text())));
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
