#pragma once

#include "playback/AudioDeviceControl.h"

#include <QFileSystemWatcher>
#include <QHash>

#include <chrono>
#include <QObject>
#include <QTimer>

// Resolves the direct card right before it is used. Card numbers change only
// when a sound card appears or disappears. Device-node and graph changes
// invalidate resolved cards; misses expire to allow delayed registration.
class DirectDeviceResolver final : public QObject {
    Q_OBJECT

public:
    explicit DirectDeviceResolver(QObject *parent = nullptr);

    AudioDeviceControl::DirectTarget resolve(const QString &stableId, const QString &savedDevice);
    // Forget the reused answer.
    void invalidate();

signals:
    // A sound card appeared or went away, after PipeWire had a moment to
    // register the change.
    void cardsChanged();

private:
    void handleDeviceNodesChanged();

    QFileSystemWatcher m_watcher;
    QTimer m_settle;
    bool m_watching = false;
    struct Entry {
        AudioDeviceControl::DirectTarget target;
        std::chrono::steady_clock::time_point expires;
    };
    QHash<QString, Entry> m_cache;
    quint64 m_graphRevision = 0;
};
