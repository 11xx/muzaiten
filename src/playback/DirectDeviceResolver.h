#pragma once

#include "playback/AudioDeviceControl.h"

#include <QObject>
#include <QSocketNotifier>
#include <QTimer>

// Resolves the direct card right before it is used. Card numbers change only
// when a sound card appears or disappears. A found card is reused until then;
// an absent one is looked for again at every use, since PipeWire may register
// it after the device node appears.
class DirectDeviceResolver final : public QObject {
    Q_OBJECT

public:
    explicit DirectDeviceResolver(QObject *parent = nullptr);
    ~DirectDeviceResolver() override;

    AudioDeviceControl::DirectTarget resolve(const QString &stableId, const QString &savedDevice);
    // Forget the reused answer.
    void invalidate();

signals:
    // A sound card appeared or went away, after PipeWire had a moment to
    // register the change.
    void cardsChanged();

private:
    void handleInotifyReadable();
    void handleDeviceNodesChanged();

    int m_inotifyFd = -1;
    int m_watchDescriptor = -1;
    QSocketNotifier *m_notifier = nullptr;
    QTimer m_settle;
    bool m_watching = false;
    QString m_cachedId;
    AudioDeviceControl::DirectTarget m_cached;
};
