#include "playback/DirectDeviceResolver.h"

DirectDeviceResolver::DirectDeviceResolver(QObject *parent)
    : QObject(parent)
{
    m_watching = m_watcher.addPath(QStringLiteral("/dev/snd"));
    m_settle.setSingleShot(true);
    m_settle.setInterval(1500);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &DirectDeviceResolver::handleDeviceNodesChanged);
    connect(&m_settle, &QTimer::timeout, this, [this]() {
        invalidate();
        emit cardsChanged();
    });
}

AudioDeviceControl::DirectTarget DirectDeviceResolver::resolve(const QString &stableId,
                                                               const QString &savedDevice)
{
    using Status = AudioDeviceControl::DirectTarget::Status;
    if (stableId.isEmpty())
        return AudioDeviceControl::resolveDirect(stableId, savedDevice);
    const quint64 revision = AudioDeviceControl::snapshotRevision();
    if (revision != m_graphRevision) {
        m_cache.clear();
        m_graphRevision = revision;
    }
    const auto now = std::chrono::steady_clock::now();
    if (const auto entry = m_cache.constFind(stableId); entry != m_cache.cend() && now < entry->expires)
        return entry->target;
    const auto target = AudioDeviceControl::resolveDirect(stableId, savedDevice);
    const auto expires = m_watching && target.status == Status::Resolved
        ? std::chrono::steady_clock::time_point::max() : now + std::chrono::milliseconds(1500);
    m_cache.insert(stableId, Entry{target, expires});
    return target;
}

void DirectDeviceResolver::handleDeviceNodesChanged()
{
    invalidate();
    m_settle.start();
}

void DirectDeviceResolver::invalidate()
{
    AudioDeviceControl::invalidateSnapshot();
    m_graphRevision = AudioDeviceControl::snapshotRevision();
    m_cache.clear();
}
