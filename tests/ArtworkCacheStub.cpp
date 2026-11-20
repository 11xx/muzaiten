#include "scanner/ArtworkCache.h"

#include <utility>

ArtworkCacheWorker::ArtworkCacheWorker(QString dbPath, QObject *parent)
    : QObject(parent), m_dbPath(std::move(dbPath)) {}
ArtworkCacheWorker::ArtworkCacheWorker(QString dbPath, ArtworkRetentionLimits limits, QObject *parent)
    : QObject(parent), m_dbPath(std::move(dbPath)), m_limits(limits) {}
ArtworkCacheWorker::~ArtworkCacheWorker() = default;
void ArtworkCacheWorker::requestArtwork(const QString &, const QString &, const QString &, int, quint64) {}
void ArtworkCacheWorker::setBudgetInputs(const ArtworkBudgetInputs &) {}
void ArtworkCacheWorker::requestUsage() {}
void ArtworkCacheWorker::initialize() {}
void ArtworkCacheWorker::reportStatus() {}
void ArtworkCacheWorker::shutdown() {}
void ArtworkCacheWorker::releaseCacheMemory() {}
void ArtworkCacheWorker::handleRequest(const QString &, const QString &, const QString &, int, quint64) {}
void ArtworkCacheWorker::beginShutdown() { emit stopped(); }

// View-only fixtures resolve no art and retire without creating a worker.
ArtworkCache::ArtworkCache(QString, QObject *parent) : QObject(parent) {}
ArtworkCache::ArtworkCache(QString, ArtworkRetentionLimits, QObject *parent) : QObject(parent) {}
ArtworkCache::~ArtworkCache() = default;
void ArtworkCache::requestArtwork(const QString &, const QString &, const QString &, int, quint64) {}
void ArtworkCache::lookupExtensionRendition(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &)
{
    emit extensionRenditionReady(route, token, {});
}
void ArtworkCache::storeExtensionRendition(const ExtensionArtwork::CacheKey &, const QImage &) {}
void ArtworkCache::setBudgetInputs(const ArtworkBudgetInputs &) {}
void ArtworkCache::requestUsage() {}
void ArtworkCache::reportStatus() {}
void ArtworkCache::releaseCacheMemory() {}
void ArtworkCache::beginShutdown()
{
    if (!m_stopping.exchange(true)) emit stopped();
}
