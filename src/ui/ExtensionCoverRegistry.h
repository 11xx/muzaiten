#pragma once

#include <QHash>
#include <QObject>
#include <QPixmap>
#include <QPointer>
#include <QString>
#include <QVector>

#include <algorithm>
#include <functional>

// UI-thread in-memory LRU thumbnail cache shared between ExtensionCatalogueView,
// Now Playing artwork delivery, QueueTable, and TrackTable so extension track
// rows reuse covers already decoded during browsing or playback (including
// across tracks sharing the same release/album key) without duplicate fetches.
class ExtensionCoverRegistry {
public:
    static ExtensionCoverRegistry &instance()
    {
        static ExtensionCoverRegistry registry;
        return registry;
    }

    static QString refKey(const QString &extensionId, const QString &artworkRef, const QString &connectionId = {})
    {
        if (extensionId.isEmpty() || artworkRef.isEmpty()) return {};
        return extensionId + QLatin1Char('|') + connectionId + QLatin1Char('|') + artworkRef;
    }

    static QString albumKey(const QString &extensionId, const QString &releaseKey, const QString &connectionId = {})
    {
        if (extensionId.isEmpty() || releaseKey.isEmpty()) return {};
        return extensionId + QLatin1Char('|') + connectionId + QStringLiteral("|alb|") + releaseKey;
    }

    void remember(const QString &mediaPath, const QString &extensionId,
                  const QString &artworkRef, const QPixmap &pixmap,
                  const QString &releaseKey = {}, const QString &connectionId = {})
    {
        if (pixmap.isNull()) return;
        const QString rk = refKey(extensionId, artworkRef, connectionId);
        const QString ak = albumKey(extensionId, releaseKey, connectionId);
        if (mediaPath.isEmpty() && rk.isEmpty() && ak.isEmpty()) return;

        const quint64 stamp = ++m_stamp;
        if (!mediaPath.isEmpty()) {
            m_byMediaPath.insert(connectionId + QLatin1Char('|') + mediaPath, {pixmap, extensionId, stamp});
            trimIfNeeded(m_byMediaPath);
        }
        if (!rk.isEmpty()) {
            m_byRefKey.insert(rk, {pixmap, extensionId, stamp});
            trimIfNeeded(m_byRefKey);
        }
        if (!ak.isEmpty()) {
            m_byAlbumKey.insert(ak, {pixmap, extensionId, stamp});
            trimIfNeeded(m_byAlbumKey);
        }

        // Notify live listeners (pruning destroyed QObjects).
        for (int i = static_cast<int>(m_listeners.size()) - 1; i >= 0; --i) {
            if (!m_listeners.at(i).owner) {
                m_listeners.removeAt(i);
            }
        }
        const auto snapshot = m_listeners;
        for (const Listener &listener : snapshot) {
            if (listener.owner && listener.callback) {
                listener.callback(mediaPath, rk, ak);
            }
        }
    }

    QPixmap lookup(const QString &mediaPath, const QString &extensionId,
                   const QString &artworkRef, const QString &releaseKey = {}, const QString &connectionId = {}) const
    {
        if (!mediaPath.isEmpty()) {
            const auto it = m_byMediaPath.find(connectionId + QLatin1Char('|') + mediaPath);
            if (it != m_byMediaPath.end() && !it.value().pixmap.isNull()) {
                it.value().lastUsed = ++m_stamp;
                return it.value().pixmap;
            }
        }
        const QString rk = refKey(extensionId, artworkRef, connectionId);
        if (!rk.isEmpty()) {
            const auto it = m_byRefKey.find(rk);
            if (it != m_byRefKey.end() && !it.value().pixmap.isNull()) {
                it.value().lastUsed = ++m_stamp;
                return it.value().pixmap;
            }
        }
        const QString ak = albumKey(extensionId, releaseKey, connectionId);
        if (!ak.isEmpty()) {
            const auto it = m_byAlbumKey.find(ak);
            if (it != m_byAlbumKey.end() && !it.value().pixmap.isNull()) {
                it.value().lastUsed = ++m_stamp;
                return it.value().pixmap;
            }
        }
        return {};
    }

    void subscribe(QObject *owner,
                   std::function<void(const QString &mediaPath, const QString &refKey, const QString &albumKey)> callback)
    {
        if (!owner || !callback) return;
        m_listeners.append({QPointer<QObject>(owner), std::move(callback)});
    }

    void clearExtension(const QString &extensionId)
    {
        if (extensionId.isEmpty()) return;
        const auto prune = [&](QHash<QString, Entry> &map) {
            for (auto it = map.begin(); it != map.end();) {
                if (it.value().extensionId == extensionId) it = map.erase(it);
                else ++it;
            }
        };
        prune(m_byMediaPath);
        prune(m_byRefKey);
        prune(m_byAlbumKey);
    }

    void clear()
    {
        m_byMediaPath.clear();
        m_byRefKey.clear();
        m_byAlbumKey.clear();
    }

private:
    static constexpr int kMaxEntries = 4000;
    static constexpr int kTrimTarget = 3000;

    struct Entry {
        QPixmap pixmap;
        QString extensionId;
        quint64 lastUsed = 0;
    };
    struct Listener {
        QPointer<QObject> owner;
        std::function<void(const QString &, const QString &, const QString &)> callback;
    };

    static void trimIfNeeded(QHash<QString, Entry> &map)
    {
        if (map.size() <= kMaxEntries) return;
        QVector<QPair<quint64, QString>> ages;
        ages.reserve(map.size());
        for (auto it = map.cbegin(); it != map.cend(); ++it) {
            ages.append({it.value().lastUsed, it.key()});
        }
        std::sort(ages.begin(), ages.end());
        const int drop = static_cast<int>(map.size()) - kTrimTarget;
        for (int i = 0; i < drop && i < ages.size(); ++i) {
            map.remove(ages.at(i).second);
        }
    }

    mutable quint64 m_stamp = 0;
    mutable QHash<QString, Entry> m_byMediaPath;
    mutable QHash<QString, Entry> m_byRefKey;
    mutable QHash<QString, Entry> m_byAlbumKey;
    QVector<Listener> m_listeners;
};
