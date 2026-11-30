#pragma once

#include <QHash>
#include <QObject>
#include <QPixmap>
#include <QPointer>
#include <QString>
#include <QVector>

#include <functional>

// UI-thread in-memory thumbnail cache shared between ExtensionCatalogueView,
// Now Playing artwork delivery, QueueTable, and TrackTable so extension track
// rows reuse covers already decoded during browsing or playback without
// duplicate fetches.
class ExtensionCoverRegistry {
public:
    static ExtensionCoverRegistry &instance()
    {
        static ExtensionCoverRegistry registry;
        return registry;
    }

    static QString refKey(const QString &extensionId, const QString &artworkRef)
    {
        if (extensionId.isEmpty() || artworkRef.isEmpty()) return {};
        return extensionId + QLatin1Char('|') + artworkRef;
    }

    void remember(const QString &mediaPath, const QString &extensionId,
                  const QString &artworkRef, const QPixmap &pixmap)
    {
        if (pixmap.isNull()) return;
        const QString rk = refKey(extensionId, artworkRef);
        if (mediaPath.isEmpty() && rk.isEmpty()) return;

        if (m_byMediaPath.size() >= kMaxEntries) m_byMediaPath.clear();
        if (m_byRefKey.size() >= kMaxEntries) m_byRefKey.clear();

        if (!mediaPath.isEmpty()) m_byMediaPath.insert(mediaPath, pixmap);
        if (!rk.isEmpty()) m_byRefKey.insert(rk, pixmap);

        // Notify live listeners (pruning destroyed QObjects).
        for (int i = static_cast<int>(m_listeners.size()) - 1; i >= 0; --i) {
            if (!m_listeners.at(i).owner) {
                m_listeners.removeAt(i);
            }
        }
        const auto snapshot = m_listeners;
        for (const Listener &listener : snapshot) {
            if (listener.owner && listener.callback) {
                listener.callback(mediaPath, rk);
            }
        }
    }

    QPixmap lookup(const QString &mediaPath, const QString &extensionId,
                   const QString &artworkRef) const
    {
        if (!mediaPath.isEmpty()) {
            const auto it = m_byMediaPath.constFind(mediaPath);
            if (it != m_byMediaPath.cend() && !it.value().isNull()) return it.value();
        }
        const QString rk = refKey(extensionId, artworkRef);
        if (!rk.isEmpty()) {
            const auto it = m_byRefKey.constFind(rk);
            if (it != m_byRefKey.cend() && !it.value().isNull()) return it.value();
        }
        return {};
    }

    void subscribe(QObject *owner, std::function<void(const QString &mediaPath, const QString &refKey)> callback)
    {
        if (!owner || !callback) return;
        m_listeners.append({QPointer<QObject>(owner), std::move(callback)});
    }

    void clear()
    {
        m_byMediaPath.clear();
        m_byRefKey.clear();
    }

private:
    static constexpr int kMaxEntries = 600;
    struct Listener {
        QPointer<QObject> owner;
        std::function<void(const QString &, const QString &)> callback;
    };

    QHash<QString, QPixmap> m_byMediaPath;
    QHash<QString, QPixmap> m_byRefKey;
    QVector<Listener> m_listeners;
};
