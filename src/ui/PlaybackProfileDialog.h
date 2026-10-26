#pragma once

#include "playback/PlaybackBackend.h"
#include "playback/AudioDeviceControl.h"
#include "playback/PlaybackTypes.h"

#include <QDialog>
#include <QPointer>

class CoreClient;
class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;

class PlaybackProfileDialog final : public QDialog {
    Q_OBJECT

public:
    explicit PlaybackProfileDialog(QWidget *parent = nullptr);

    void setCoreClient(CoreClient *client);
    void requestSharedEndpoints(const QString &sink);

    // Shared endpoints to offer, and whether the backend can route to one at
    // all. Call before setProfile() so the saved choice can be matched.
    void setSharedEndpoints(const QVector<OutputEndpoint> &endpoints, bool supported);
    // Live description of what the output is doing; may change while open.
    void setOutputStatus(const OutputStatus &status);
    void setProfile(const PlaybackProfile &profile);
    PlaybackProfile profile() const;
    QString releasedDeviceHw() const;
    int releasedSinkNodeId() const;

private:
    // The two modes are mutually-exclusive checkable group boxes: activating one
    // unchecks (and so greys out) the other, with exactly one always active.
    bool bitPerfectActive() const;
    void setModeActive(bool bitPerfect);
    // Repopulate the device combo, colouring cards PipeWire is currently
    // holding so a busy device is visible at a glance.
    void populateDevices();
    // Refresh the takeover status line/button for the selected device.
    void refreshDeviceStatus();
    // Take over (free) or release the selected card via AudioDeviceControl.
    void toggleSelectedDeviceTakeover();
    // Stable identity names a known card; hwPath is its current or last known number.
    struct SelectedDevice {
        QString hwPath;
        QString stableId;
    };
    SelectedDevice selectedDevice() const;
    // List the saved, absent direct identity as an unavailable entry.
    void addAbsentDeviceEntry();
    // Select |name| in the output list, adding it as unavailable if absent.
    void selectEndpoint(const QString &name, const QString &label);
    void refreshEndpointControls();

    void loadDevices();
    std::optional<AudioDeviceControl::DeviceState> cachedDevice(const QString &stableId, const QString &hw) const;
    QPointer<CoreClient> m_client;
    QMetaObject::Connection m_statusConnection;
    QMetaObject::Connection m_clientDestroyedConnection;
    QVector<AudioDeviceControl::DeviceState> m_devices;
    QVector<QPair<QString, QString>> m_alsaCards;
    bool m_toolingAvailable = false;
    bool m_devicesLoaded = false;
    bool m_devicesLoading = false;
    bool m_endpointsLoading = false;
    QString m_deviceError;
    bool m_deviceActionPending = false;
    quint64 m_clientRevision = 0;
    quint64 m_selectionRevision = 0;
    quint64 m_actionRevision = 0;
    quint64 m_devicesRevision = 0;
    quint64 m_endpointsRevision = 0;
    QDialogButtonBox *m_buttons = nullptr;
    QGroupBox *m_sharedGroup = nullptr;
    QGroupBox *m_bitPerfectGroup = nullptr;
    QComboBox *m_sink = nullptr;
    QComboBox *m_endpointCombo = nullptr;
    QCheckBox *m_endpointFallback = nullptr;
    QLabel *m_outputStatus = nullptr;
    bool m_endpointsSupported = true;
    QComboBox *m_deviceCombo = nullptr;
    QLabel *m_deviceStatus = nullptr;
    QPushButton *m_deviceAction = nullptr;
    QCheckBox *m_softwareVolume = nullptr;
    QCheckBox *m_allowResample = nullptr;
    QCheckBox *m_releaseSinkOnPause = nullptr;
    QCheckBox *m_autoReleaseDevice = nullptr;
    QSpinBox *m_autoReleaseTimeout = nullptr;
    QSpinBox *m_readAheadMb = nullptr;
    QString m_releasedDeviceHw;
    int m_releasedSinkNodeId = -1;
    // The direct selection the dialog opened with.
    QString m_savedDevice;
    QString m_savedDeviceId;
    QString m_savedDeviceLabel;
    // Set while that identity's card is absent.
    QString m_absentDeviceId;
    QString m_absentDeviceHw;
    QString m_absentDeviceLabel;
};
