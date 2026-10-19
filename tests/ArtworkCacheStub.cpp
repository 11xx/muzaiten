#include "scanner/ArtworkCache.h"

#include <utility>

ArtworkCache::ArtworkCache(QString dbPath, QObject *parent)
    : QObject(parent),
      m_dbPath(std::move(dbPath))
{
}

ArtworkCache::ArtworkCache(QString dbPath, ArtworkRetentionLimits limits, QObject *parent)
    : QObject(parent),
      m_dbPath(std::move(dbPath)),
      m_limits(limits)
{
}

ArtworkCache::~ArtworkCache() = default;

void ArtworkCache::requestArtwork(const QString &, const QString &, const QString &, int, quint64)
{
}

void ArtworkCache::setBudgetInputs(const ArtworkBudgetInputs &)
{
}

void ArtworkCache::requestUsage()
{
}

void ArtworkCache::initialize()
{
}

void ArtworkCache::reportStatus()
{
}

void ArtworkCache::shutdown()
{
}

void ArtworkCache::releaseCacheMemory()
{
}

void ArtworkCache::handleRequest(const QString &, const QString &, const QString &, int, quint64)
{
}
