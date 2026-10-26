#include "ui/PlaybackProfileDialog.h"

#include "playback/AudioDeviceControl.h"
#include "runtime/CoreClient.h"

#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <optional>

namespace {

// Item roles of the unavailable entry for an absent direct identity. Its
// Qt::UserRole data stays empty so findData() on a hw path never lands on it.
constexpr int kAbsentIdentityRole = Qt::UserRole + 1;
constexpr int kAbsentDeviceRole = Qt::UserRole + 2;
constexpr int kDeviceIdentityRole = Qt::UserRole + 3;

// Parse /proc/asound/cards and return {display label, hw:N} pairs.
QVector<QPair<QString, QString>> enumerateAlsaCards()
{
    QVector<QPair<QString, QString>> cards;
    QFile f(QStringLiteral("/proc/asound/cards"));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return cards;

    // Lines of interest look like:
    //  " 0 [Pro            ]: USB-Audio - FiiO K5 Pro"
    static const QRegularExpression re(
        QStringLiteral(R"(^\s*(\d+)\s+\[.*?\]\s*:\s*\S+\s+-\s+(.+)$)"));

    const QString text = QString::fromLocal8Bit(f.readAll());
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        const QRegularExpressionMatch m = re.match(line);
        if (!m.hasMatch())
            continue;
        const QString index = m.captured(1).trimmed();
        const QString name  = m.captured(2).trimmed();
        const QString hw    = QStringLiteral("hw:%1").arg(index);
        cards.append({QStringLiteral("%1 (%2)").arg(name, hw), hw});
    }
    return cards;
}

} // namespace

PlaybackProfileDialog::PlaybackProfileDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Playback output"));

    auto *layout = new QVBoxLayout(this);

    // --- The two modes, both visible side by side ---------------------------
    // Each is a checkable group box: ticking one unchecks the other (so its
    // contents grey out), and exactly one is always active. This shows the full
    // configuration of both modes at a glance instead of swapping a single form.
    auto *modesRow = new QHBoxLayout;

    m_sharedGroup = new QGroupBox(QStringLiteral("Shared"), this);
    m_sharedGroup->setCheckable(true);
    m_sharedGroup->setToolTip(
        QStringLiteral("Mix with other apps through PipeWire/PulseAudio."));
    auto *sharedForm = new QFormLayout(m_sharedGroup);
    // Output names can be long; let the choosers take the group's width.
    sharedForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_sink = new QComboBox(m_sharedGroup);
    m_sink->addItem(QStringLiteral("Auto"),       QStringLiteral("auto"));
    m_sink->addItem(QStringLiteral("PipeWire"),   QStringLiteral("pipewire"));
    m_sink->addItem(QStringLiteral("PulseAudio"), QStringLiteral("pulse"));
    m_sink->addItem(QStringLiteral("ALSA"),       QStringLiteral("alsa"));
    m_sink->setToolTip(QStringLiteral("How muzaiten talks to the sound server. Auto uses PipeWire's "
                                      "GStreamer plugin when it is installed and this build can follow "
                                      "PipeWire streams, otherwise PulseAudio."));
    sharedForm->addRow(QStringLiteral("Transport"), m_sink);

    // Where shared audio goes: left to the system, or a preferred endpoint
    // (physical or virtual) that is kept while it is missing.
    m_endpointCombo = new QComboBox(m_sharedGroup);
    m_endpointCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_endpointCombo->setMinimumContentsLength(24);
    m_endpointCombo->addItem(QStringLiteral("System managed"), QString());
    m_endpointCombo->setItemData(0,
                                 QStringLiteral("The system chooses: its default output, or wherever "
                                                "muzaiten was last moved in a mixer."),
                                 Qt::ToolTipRole);
    sharedForm->addRow(QStringLiteral("Output"), m_endpointCombo);

    m_endpointFallback = new QCheckBox(QStringLiteral("Play through the system output while it is missing"),
                                       m_sharedGroup);
    m_endpointFallback->setToolTip(
        QStringLiteral("Off: playback pauses at its position and resumes when the chosen output returns. "
                       "On: playback continues on the system-managed output until then."));
    sharedForm->addRow(QString(), m_endpointFallback);

    connect(m_sink, &QComboBox::currentIndexChanged, this, [this]() { refreshEndpointControls(); requestSharedEndpoints(m_sink->currentData().toString()); });
    connect(m_endpointCombo, &QComboBox::currentIndexChanged, this, [this]() { refreshEndpointControls(); });

    m_softwareVolume = new QCheckBox(QStringLiteral("App controls volume"), m_sharedGroup);
    m_softwareVolume->setToolTip(
        QStringLiteral("When off, the volume slider has no effect and the DAC/hardware controls level."));
    sharedForm->addRow(QString(), m_softwareVolume);

    m_allowResample = new QCheckBox(QStringLiteral("Allow resampling"), m_sharedGroup);
    m_allowResample->setToolTip(
        QStringLiteral("Allow GStreamer to convert sample rates. Normally off; PipeWire handles rate "
                       "negotiation. For DSD, off keeps native bit-perfect output; on decodes DSD to PCM."));
    sharedForm->addRow(QString(), m_allowResample);

    m_releaseSinkOnPause = new QCheckBox(QStringLiteral("Release output device on pause"), m_sharedGroup);
    m_releaseSinkOnPause->setToolTip(
        QStringLiteral("Free the audio device immediately on pause so other apps can use it. "
                       "Resume seeks back to the paused position."));
    sharedForm->addRow(QString(), m_releaseSinkOnPause);

    modesRow->addWidget(m_sharedGroup, 1);

    m_bitPerfectGroup = new QGroupBox(QStringLiteral("Bit-perfect"), this);
    m_bitPerfectGroup->setCheckable(true);
    m_bitPerfectGroup->setToolTip(
        QStringLiteral("Open a chosen ALSA device directly for unmodified, exclusive output."));
    auto *bpForm = new QFormLayout(m_bitPerfectGroup);

    m_deviceCombo = new QComboBox(m_bitPerfectGroup);
    m_deviceCombo->setEditable(true);
    m_deviceCombo->setInsertPolicy(QComboBox::NoInsert);
    m_deviceCombo->setPlaceholderText(QStringLiteral("hw:0"));
    bpForm->addRow(QStringLiteral("Device"), m_deviceCombo);

    // A card PipeWire holds cannot be opened directly, so offer a one-click
    // takeover (and release) here rather than reaching for an external script.
    m_deviceStatus = new QLabel(m_bitPerfectGroup);
    m_deviceStatus->setWordWrap(true);
    m_deviceAction = new QPushButton(m_bitPerfectGroup);
    m_deviceAction->setAutoDefault(false);
    auto *deviceStatusRow = new QHBoxLayout;
    deviceStatusRow->setContentsMargins(0, 0, 0, 0);
    deviceStatusRow->addWidget(m_deviceStatus, 1);
    deviceStatusRow->addWidget(m_deviceAction, 0);
    bpForm->addRow(QString(), deviceStatusRow);

    connect(m_deviceCombo, &QComboBox::currentTextChanged, this, [this]() {
        ++m_selectionRevision;
        refreshDeviceStatus();
    });
    connect(m_deviceAction, &QPushButton::clicked, this, [this]() {
        toggleSelectedDeviceTakeover();
    });

    // Auto-release of an exclusively-held card lives in the bit-perfect frame
    // (it is the "exclusive output" concern). Off by default — a takeover is
    // deliberate. It still governs a shared-mode DSD takeover at runtime even
    // while this control is greyed out in shared mode.
    m_autoReleaseDevice = new QCheckBox(QStringLiteral("Auto-release the device after"), m_bitPerfectGroup);
    m_autoReleaseDevice->setToolTip(
        QStringLiteral("When muzaiten holds a card exclusively (bit-perfect, or a DSD device takeover), "
                       "hand it back to PipeWire automatically after playback stays paused or stopped for "
                       "this long. Off by default; otherwise it stays held until you release it via "
                       "Playback → Release device."));
    m_autoReleaseTimeout = new QSpinBox(m_bitPerfectGroup);
    m_autoReleaseTimeout->setRange(1, 600);
    m_autoReleaseTimeout->setSuffix(QStringLiteral(" s"));
    m_autoReleaseTimeout->setValue(15);
    m_autoReleaseTimeout->setEnabled(false);
    connect(m_autoReleaseDevice, &QCheckBox::toggled, m_autoReleaseTimeout, &QWidget::setEnabled);
    auto *autoReleaseRow = new QHBoxLayout;
    autoReleaseRow->setContentsMargins(0, 0, 0, 0);
    autoReleaseRow->addWidget(m_autoReleaseDevice);
    autoReleaseRow->addWidget(m_autoReleaseTimeout);
    autoReleaseRow->addStretch(1);
    bpForm->addRow(QString(), autoReleaseRow);

    modesRow->addWidget(m_bitPerfectGroup, 1);
    layout->addLayout(modesRow);

    // What the output is doing right now, across both modes.
    m_outputStatus = new QLabel(this);
    m_outputStatus->setWordWrap(true);
    m_outputStatus->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_outputStatus->setForegroundRole(QPalette::PlaceholderText);
    layout->addWidget(m_outputStatus);

    // Seed the initial active mode before wiring exclusivity, so the toggled
    // handlers only fire on real user/setProfile changes.
    m_sharedGroup->setChecked(true);
    m_bitPerfectGroup->setChecked(false);
    connect(m_sharedGroup, &QGroupBox::toggled, this, [this](bool on) {
        if (on) {
            QSignalBlocker block(m_bitPerfectGroup);
            m_bitPerfectGroup->setChecked(false);
        } else if (!m_bitPerfectGroup->isChecked()) {
            QSignalBlocker block(m_sharedGroup);  // never leave both off
            m_sharedGroup->setChecked(true);
        }
        // Re-evaluate the device status/action for the new active mode (Qt has
        // just greyed/un-greyed the bit-perfect group's children).
        refreshDeviceStatus();
    });
    connect(m_bitPerfectGroup, &QGroupBox::toggled, this, [this](bool on) {
        if (on) {
            QSignalBlocker block(m_sharedGroup);
            m_sharedGroup->setChecked(false);
        } else if (!m_sharedGroup->isChecked()) {
            QSignalBlocker block(m_bitPerfectGroup);
            m_bitPerfectGroup->setChecked(true);
        }
        refreshDeviceStatus();
    });

    // --- Cross-mode options (apply regardless of the active mode) ------------
    auto *bottomForm = new QFormLayout;

    // Disk read-ahead: warm the page cache ahead of the playhead.
    const QString readAheadHelp =
        QStringLiteral("Keeps roughly this much of the upcoming track warm in the OS page "
                       "cache (RAM) ahead of the playhead, so reads from slow disks or "
                       "network mounts don't stutter. Uses reclaimable cache, not extra app "
                       "memory; the system's own read-ahead still applies when Off.");
    m_readAheadMb = new QSpinBox(this);
    m_readAheadMb->setRange(0, 1024);
    m_readAheadMb->setSingleStep(16);
    m_readAheadMb->setSuffix(QStringLiteral(" MB"));
    m_readAheadMb->setSpecialValueText(QStringLiteral("Off"));
    m_readAheadMb->setToolTip(readAheadHelp);

    auto *readAheadInfo = new QToolButton(this);
    readAheadInfo->setAutoRaise(true);
    readAheadInfo->setIcon(style()->standardIcon(QStyle::SP_MessageBoxInformation));
    readAheadInfo->setToolTip(readAheadHelp);
    readAheadInfo->setFocusPolicy(Qt::NoFocus);
    readAheadInfo->setAccessibleName(QStringLiteral("Disk read-ahead help"));

    auto *readAheadRow = new QHBoxLayout;
    readAheadRow->setContentsMargins(0, 0, 0, 0);
    readAheadRow->addWidget(m_readAheadMb);
    readAheadRow->addWidget(readAheadInfo);
    readAheadRow->addStretch(1);
    bottomForm->addRow(QStringLiteral("Disk read-ahead"), readAheadRow);

    layout->addLayout(bottomForm);

    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(m_buttons);

    layout->activate();
    setMinimumSize(sizeHint());

    // Surface the initially-selected device's state (greyed, since shared is the
    // default active mode) so a held card is visible/releasable from the start.
    refreshDeviceStatus();
}

bool PlaybackProfileDialog::bitPerfectActive() const
{
    return m_bitPerfectGroup->isChecked();
}

void PlaybackProfileDialog::setModeActive(bool bitPerfect)
{
    // Check the desired group; its toggled handler unchecks (greys out) the other
    // and refreshes device status when bit-perfect becomes active.
    if (bitPerfect) {
        m_bitPerfectGroup->setChecked(true);
    } else {
        m_sharedGroup->setChecked(true);
    }
}

void PlaybackProfileDialog::populateDevices()
{
    const SelectedDevice current = selectedDevice();
    const QSignalBlocker blocker(m_deviceCombo);
    m_deviceCombo->clear();
    for (const auto &[label, hw] : m_alsaCards) {
        const auto device = cachedDevice({}, hw);
        const bool busy = device && device->heldByPipeWire();
        m_deviceCombo->addItem(busy ? QStringLiteral("%1 (busy)").arg(label) : label, hw);
        const int row = m_deviceCombo->count() - 1;
        if (device) m_deviceCombo->setItemData(row, device->stableId, kDeviceIdentityRole);
        if (busy) {
            m_deviceCombo->setItemData(row, QColor(Qt::red), Qt::ForegroundRole);
            m_deviceCombo->setItemData(row, QStringLiteral("Held by PipeWire; take over to play bit-perfect to it"), Qt::ToolTipRole);
        }
    }
    if (!m_absentDeviceId.isEmpty()) addAbsentDeviceEntry();
    int selectedRow = -1;
    if (!current.stableId.isEmpty()) {
        selectedRow = m_deviceCombo->findData(current.stableId, kDeviceIdentityRole);
        if (selectedRow < 0) selectedRow = m_deviceCombo->findData(current.stableId, kAbsentIdentityRole);
    } else if (!current.hwPath.isEmpty()) selectedRow = m_deviceCombo->findData(current.hwPath);
    if (selectedRow >= 0) m_deviceCombo->setCurrentIndex(selectedRow);
    else if (!current.hwPath.isEmpty()) m_deviceCombo->setCurrentText(current.hwPath);
}

void PlaybackProfileDialog::addAbsentDeviceEntry()
{
    for (int row = m_deviceCombo->count() - 1; row >= 0; --row) {
        if (!m_deviceCombo->itemData(row, kAbsentIdentityRole).toString().isEmpty()) {
            m_deviceCombo->removeItem(row);
        }
    }
    const QString label = m_absentDeviceLabel.isEmpty() ? m_absentDeviceId : m_absentDeviceLabel;
    m_deviceCombo->addItem(QStringLiteral("%1 (unavailable)").arg(label), QString());
    const int row = m_deviceCombo->count() - 1;
    m_deviceCombo->setItemData(row, m_absentDeviceId, kAbsentIdentityRole);
    m_deviceCombo->setItemData(row, m_absentDeviceHw, kAbsentDeviceRole);
    m_deviceCombo->setItemData(row, QStringLiteral("Not connected. muzaiten waits for this device rather than "
                                                   "open another card that now has its number."),
                               Qt::ToolTipRole);
}

PlaybackProfileDialog::SelectedDevice PlaybackProfileDialog::selectedDevice() const
{
    const int row = m_deviceCombo->currentIndex();
    if (row < 0 || m_deviceCombo->currentText() != m_deviceCombo->itemText(row))
        return {m_deviceCombo->currentText().trimmed(), {}};
    const QString absentIdentity = m_deviceCombo->itemData(row, kAbsentIdentityRole).toString();
    if (!absentIdentity.isEmpty())
        return {m_deviceCombo->itemData(row, kAbsentDeviceRole).toString(), absentIdentity};
    return {m_deviceCombo->currentData().toString(), m_deviceCombo->itemData(row, kDeviceIdentityRole).toString()};
}

QString PlaybackProfileDialog::releasedDeviceHw() const
{
    return selectedDevice().hwPath == m_releasedDeviceHw ? m_releasedDeviceHw : QString();
}

int PlaybackProfileDialog::releasedSinkNodeId() const
{
    return releasedDeviceHw().isEmpty() ? -1 : m_releasedSinkNodeId;
}

void PlaybackProfileDialog::refreshDeviceStatus()
{
    // Runs in either mode: the selected device's state is informative even while
    // bit-perfect is toggled off (its controls greyed). `active` gates the
    // colour and which action stays usable.
    const bool active = bitPerfectActive();
    if (m_devicesLoading && !m_devicesLoaded) {
        m_deviceStatus->setText(QStringLiteral("Loading audio devices..."));
        m_deviceStatus->setStyleSheet(QString());
        m_deviceAction->setVisible(false);
        return;
    }
    if (!m_deviceError.isEmpty()) {
        m_deviceStatus->setText(m_deviceError);
        m_deviceStatus->setStyleSheet(QString());
        m_deviceAction->setVisible(bool(m_client));
        m_deviceAction->setText(QStringLiteral("Retry"));
        m_deviceAction->setToolTip(QStringLiteral("Load the current audio devices again."));
        m_deviceAction->setEnabled(m_client && !m_devicesLoading && !m_deviceActionPending);
        return;
    }
    if (!m_toolingAvailable) {
        m_deviceStatus->clear();
        m_deviceAction->setVisible(false);
        return;
    }

    const SelectedDevice selected = selectedDevice();
    const std::optional<AudioDeviceControl::DeviceState> dev =
        cachedDevice(selected.stableId, selected.hwPath);

    if (!dev) {
        // An absent remembered device, a manual hw: string with no matching
        // PipeWire card, or nothing selected: nothing to take over.
        m_deviceStatus->setText(selected.stableId.isEmpty()
                                    ? QStringLiteral("PipeWire does not manage this device.")
                                    : QStringLiteral("Not connected; playback waits for it."));
        m_deviceStatus->setStyleSheet(QString());
        m_deviceStatus->setEnabled(active);
        m_deviceAction->setVisible(false);
        return;
    }

    m_deviceAction->setVisible(true);
    const bool held = dev->heldByPipeWire();
    if (held) {
        m_deviceStatus->setText(
            QStringLiteral("⚠ Busy: PipeWire is holding this device; direct playback will fail."));
        m_deviceStatus->setStyleSheet(active ? QStringLiteral("color: #c0392b;") : QString());
        m_deviceAction->setText(QStringLiteral("Take over"));
        m_deviceAction->setToolTip(
            QStringLiteral("Free %1 from PipeWire so muzaiten can open it directly.")
                .arg(dev->description));
    } else {
        m_deviceStatus->setText(QStringLiteral("✓ Free for direct (bit-perfect) playback."));
        m_deviceStatus->setStyleSheet(active ? QStringLiteral("color: #27ae60;") : QString());
        m_deviceAction->setText(QStringLiteral("Release"));
        m_deviceAction->setToolTip(
            QStringLiteral("Hand %1 back to PipeWire for shared use by other apps.")
                .arg(dev->description));
    }

    // When bit-perfect is off the whole group is greyed by Qt; still show the
    // device's state (greyed), and keep only "Release" clickable so a held card
    // can be handed back without first enabling bit-perfect. A "Take over" stays
    // disabled there — taking a card over only makes sense for bit-perfect.
    m_deviceStatus->setEnabled(active);
    m_deviceAction->setEnabled(m_client && !m_devicesLoading && !m_deviceActionPending && (active || !held));
}

void PlaybackProfileDialog::toggleSelectedDeviceTakeover()
{
    if (!m_client || m_deviceActionPending || m_devicesLoading) return;
    if (!m_deviceError.isEmpty()) { loadDevices(); return; }
    const SelectedDevice selected = selectedDevice();
    if (!cachedDevice(selected.stableId, selected.hwPath)) return;
    m_deviceActionPending = true;
    m_deviceAction->setEnabled(false);
    m_buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
    const quint64 clientRevision = m_clientRevision;
    const quint64 actionRevision = ++m_actionRevision;
    const quint64 selectionRevision = m_selectionRevision;
    struct Reply { bool ok = false; bool releasing = false; QString hw; int oldNode = -1; QString error; };
    m_client->queryValue(this, [selected](AppCore &) {
        Reply reply;
        const auto graph = AudioDeviceControl::snapshot();
        const auto current = AudioDeviceControl::findSelected(graph, selected.stableId, selected.hwPath);
        if (!current) { reply.error = QStringLiteral("The selected device is unavailable."); return reply; }
        reply.hw = current->hwPath;
        reply.releasing = !current->heldByPipeWire();
        reply.oldNode = reply.releasing ? AudioDeviceControl::sinkNodeId(graph, reply.hw) : -1;
        reply.ok = reply.releasing ? AudioDeviceControl::release(*current, -1, &reply.error)
                                  : AudioDeviceControl::takeOver(*current, &reply.error);
        return reply;
    }, [this, clientRevision, actionRevision, selectionRevision](Async::Result<Reply> result) {
        if (clientRevision != m_clientRevision || actionRevision != m_actionRevision) return;
        m_deviceActionPending = false;
        m_buttons->button(QDialogButtonBox::Ok)->setEnabled(true);
        if (!result.ok() || !result.value->ok) {
            if (selectionRevision == m_selectionRevision) {
                const QString error = result.ok() ? result.value->error : result.error.message;
                refreshDeviceStatus();
                m_deviceStatus->setText(error.isEmpty() ? QStringLiteral("The device action failed.") : error);
            } else loadDevices();
            return;
        }
        m_releasedDeviceHw = result.value->releasing ? result.value->hw : QString();
        m_releasedSinkNodeId = result.value->releasing ? result.value->oldNode : -1;
        loadDevices();
    });
}

void PlaybackProfileDialog::setProfile(const PlaybackProfile &profile)
{
    // Seed the shared sub-form from the remembered shared selections so they are
    // restored even when the active mode is bit-perfect (where they were pinned).
    // Empty remembered sink defaults to "Auto", never "ALSA".
    const QString sharedSink = profile.sharedSink.isEmpty()
        ? QStringLiteral("auto") : profile.sharedSink;
    const int sinkIndex = m_sink->findData(sharedSink);
    m_sink->setCurrentIndex(sinkIndex >= 0 ? sinkIndex : 0);
    m_softwareVolume->setChecked(profile.sharedSoftwareVolume);
    m_allowResample->setChecked(profile.sharedAllowResample);
    m_releaseSinkOnPause->setChecked(profile.sharedReleaseSinkOnPause);
    selectEndpoint(profile.sharedEndpoint, profile.sharedEndpointLabel);
    m_endpointFallback->setChecked(profile.sharedEndpointFallback);
    refreshEndpointControls();

    // Direct device: the live hw:N of the remembered stable id (the stored
    // index may have drifted). An absent identity is listed as unavailable
    // and selected, never replaced by the card that now has its old number.
    m_savedDevice = profile.device;
    m_savedDeviceId = profile.deviceId;
    m_savedDeviceLabel = profile.deviceLabel;
    ++m_selectionRevision;
    m_absentDeviceId.clear();
    m_absentDeviceHw = profile.device;
    m_absentDeviceLabel = profile.deviceLabel;
    QString device = profile.device;
    if (!profile.deviceId.isEmpty()) {
        if (const auto dev = cachedDevice(profile.deviceId, {});
            dev && !dev->hwPath.isEmpty()) {
            device = dev->hwPath;
        } else {
            m_absentDeviceId = profile.deviceId;
            addAbsentDeviceEntry();
            m_deviceCombo->setCurrentIndex(m_deviceCombo->count() - 1);
            device.clear();
        }
    }
    if (!device.isEmpty()) {
        const int devIndex = m_deviceCombo->findData(device);
        if (devIndex >= 0)
            m_deviceCombo->setCurrentIndex(devIndex);
        else
            m_deviceCombo->setCurrentText(device);
    }

    m_readAheadMb->setValue(std::clamp(profile.readAheadMb, 0, 1024));

    m_autoReleaseDevice->setChecked(profile.autoReleaseExclusiveDevice);
    m_autoReleaseTimeout->setValue(std::clamp(profile.autoReleaseTimeoutSec, 1, 600));
    m_autoReleaseTimeout->setEnabled(profile.autoReleaseExclusiveDevice);

    setModeActive(profile.mode == QStringLiteral("bit-perfect"));
    // setModeActive is a no-op (no toggled signal) when the target mode already
    // matches the construction default, so refresh explicitly to reflect the
    // loaded device's live state and action button.
    refreshDeviceStatus();
}

PlaybackProfile PlaybackProfileDialog::profile() const
{
    PlaybackProfile p;
    p.backend = QStringLiteral("gstreamer");
    p.mode    = bitPerfectActive() ? QStringLiteral("bit-perfect") : QStringLiteral("shared");
    p.replayGain = false;

    // Capture both sub-forms unconditionally so each mode's selection survives
    // while the other is active. The hidden widgets keep the values seeded in
    // setProfile, so reading them here is correct in either mode.
    p.sharedSink                = m_sink->currentData().toString();
    p.sharedSoftwareVolume      = m_softwareVolume->isChecked();
    p.sharedAllowResample       = m_allowResample->isChecked();
    p.sharedReleaseSinkOnPause  = m_releaseSinkOnPause->isChecked();
    p.sharedEndpoint            = m_endpointCombo->currentData().toString();
    p.sharedEndpointLabel       = p.sharedEndpoint.isEmpty()
        ? QString() : m_endpointCombo->currentData(Qt::UserRole + 1).toString();
    p.sharedEndpointFallback    = m_endpointFallback->isChecked();

    // Prefer the item data (hw:N); fall back to the edited text for manual entries.
    const SelectedDevice selected = selectedDevice();
    const QString device = selected.hwPath;
    // Persist the device's stable id (independent of the volatile hw:N) so it can
    // be re-resolved later regardless of which mode is active now.
    if (!selected.stableId.isEmpty()) {
        p.deviceId = selected.stableId;
        if (const auto live = cachedDevice(selected.stableId, device)) p.deviceLabel = live->description;
        else if (selected.stableId == m_savedDeviceId) p.deviceLabel = m_savedDeviceLabel;
        else p.deviceLabel = m_absentDeviceLabel;
    } else if (!device.isEmpty()) {
        if (const auto dev = cachedDevice({}, device);
            dev && !dev->stableId.isEmpty()) {
            p.deviceId = dev->stableId;
            p.deviceLabel = dev->description;
        } else if (device == m_savedDevice && (!m_devicesLoaded || !m_toolingAvailable)) {
            // The identity cannot be checked right now; an unchanged choice
            // keeps it rather than turning into a manual entry.
            p.deviceId = m_savedDeviceId;
            p.deviceLabel = m_savedDeviceLabel;
        }
    }

    if (p.mode == QStringLiteral("bit-perfect")) {
        p.sink   = QStringLiteral("alsa");
        p.device = device;
        p.softwareVolume = false;
        p.allowResample  = false;
        p.releaseSinkOnPause = true; // mandatory in bit-perfect
    } else {
        p.sink           = p.sharedSink;
        p.device.clear();
        p.softwareVolume     = p.sharedSoftwareVolume;
        p.allowResample      = p.sharedAllowResample;
        p.releaseSinkOnPause = p.sharedReleaseSinkOnPause;
    }
    p.readAheadMb = m_readAheadMb->value();
    p.autoReleaseExclusiveDevice = m_autoReleaseDevice->isChecked();
    p.autoReleaseTimeoutSec = m_autoReleaseTimeout->value();

    return p;
}

void PlaybackProfileDialog::setSharedEndpoints(const QVector<OutputEndpoint> &endpoints, bool supported)
{
    m_endpointsSupported = supported;
    const QString selected = m_endpointCombo->currentData().toString();
    const QString selectedLabel = m_endpointCombo->currentData(Qt::UserRole + 1).toString();
    const QSignalBlocker blocker(m_endpointCombo);
    while (m_endpointCombo->count() > 1) {
        m_endpointCombo->removeItem(1);
    }
    for (const OutputEndpoint &endpoint : endpoints) {
        const QString label = endpoint.label.isEmpty() ? endpoint.name : endpoint.label;
        m_endpointCombo->addItem(label, endpoint.name);
        const int row = m_endpointCombo->count() - 1;
        m_endpointCombo->setItemData(row, label, Qt::UserRole + 1);
        m_endpointCombo->setItemData(row, endpoint.name, Qt::ToolTipRole);
    }
    selectEndpoint(selected, selectedLabel);
    refreshEndpointControls();
}

void PlaybackProfileDialog::selectEndpoint(const QString &name, const QString &label)
{
    const QSignalBlocker blocker(m_endpointCombo);
    if (name.isEmpty()) {
        m_endpointCombo->setCurrentIndex(0);
        return;
    }
    int row = m_endpointCombo->findData(name);
    if (row < 0) {
        // A preference survives the endpoint's absence; show it rather than
        // silently replacing it with whatever happens to be present.
        const QString shown = label.isEmpty() ? name : label;
        m_endpointCombo->addItem(QStringLiteral("%1 (unavailable)").arg(shown), name);
        row = m_endpointCombo->count() - 1;
        m_endpointCombo->setItemData(row, shown, Qt::UserRole + 1);
        m_endpointCombo->setItemData(row, QStringLiteral("%1 is not present right now").arg(name),
                                     Qt::ToolTipRole);
    }
    m_endpointCombo->setCurrentIndex(row);
}

void PlaybackProfileDialog::refreshEndpointControls()
{
    const bool transportRoutes = !m_endpointsLoading && m_endpointsSupported && m_sink->currentData().toString() != QStringLiteral("alsa");
    m_endpointCombo->setEnabled(transportRoutes);
    m_endpointCombo->setToolTip(m_endpointsLoading ? QStringLiteral("Loading outputs...") : transportRoutes
                                    ? QString()
                                    : (m_endpointsSupported
                                           ? QStringLiteral("The ALSA transport cannot choose an output.")
                                           : QStringLiteral("This playback backend cannot choose an output.")));
    m_endpointFallback->setEnabled(transportRoutes && !m_endpointCombo->currentData().toString().isEmpty());
}

void PlaybackProfileDialog::setOutputStatus(const OutputStatus &status)
{
    const auto named = [](const QString &label, const QString &name) {
        return label.isEmpty() ? name : label;
    };
    QStringList lines;
    if (status.route == OutputStatus::Route::Direct) {
        lines << QStringLiteral("Playing directly to an ALSA device.");
    } else {
        QString transport = QStringLiteral("Using %1").arg(status.transport.isEmpty()
                                                               ? QStringLiteral("no transport")
                                                               : status.transport);
        if (!status.transportNote.isEmpty()) {
            transport += QStringLiteral(" (%1)").arg(status.transportNote);
        }
        lines << transport + QLatin1Char('.');
        const QString preferred = named(status.preferredLabel, status.preferredEndpoint);
        switch (status.route) {
        case OutputStatus::Route::Waiting:
            lines << QStringLiteral("Waiting for %1 to return.").arg(preferred);
            break;
        case OutputStatus::Route::Fallback:
            lines << QStringLiteral("%1 is missing; playing through the system output.").arg(preferred);
            break;
        case OutputStatus::Route::Unsupported:
            lines << QStringLiteral("This transport cannot choose an output; the system decides.");
            break;
        default:
            break;
        }
        if (!status.currentEndpoint.isEmpty()) {
            lines << QStringLiteral("Now playing to %1.").arg(named(status.currentLabel, status.currentEndpoint));
        }
    }
    m_outputStatus->setText(lines.join(QLatin1Char(' ')));
}

std::optional<AudioDeviceControl::DeviceState> PlaybackProfileDialog::cachedDevice(const QString &stableId, const QString &hw) const
{
    for (const auto &device : m_devices) {
        if ((!stableId.isEmpty() && device.stableId == stableId) || (stableId.isEmpty() && device.hwPath == hw)) return device;
    }
    return std::nullopt;
}

void PlaybackProfileDialog::setCoreClient(CoreClient *client)
{
    disconnect(m_statusConnection);
    disconnect(m_clientDestroyedConnection);
    ++m_clientRevision; ++m_devicesRevision; ++m_endpointsRevision; ++m_actionRevision;
    m_client = client;
    m_deviceActionPending = false;
    m_buttons->button(QDialogButtonBox::Ok)->setEnabled(true);
    m_devicesLoading = false; m_endpointsLoading = false;
    m_devicesLoaded = false;
    m_devices.clear(); m_alsaCards.clear(); m_deviceError.clear();
    if (!client) {
        m_endpointsSupported = false;
        m_deviceError = QStringLiteral("Playback runtime is unavailable.");
        refreshDeviceStatus(); refreshEndpointControls();
        return;
    }
    m_endpointsSupported = client->backend()->supportsSharedEndpoint();
    const quint64 clientRevision = m_clientRevision;
    m_statusConnection = connect(client->backend(), &BackendClient::outputStatusChanged, this, [this, clientRevision] {
        if (m_client && clientRevision == m_clientRevision) setOutputStatus(m_client->backend()->outputStatus());
    });
    m_clientDestroyedConnection = connect(client, &QObject::destroyed, this, [this, clientRevision] {
        if (clientRevision == m_clientRevision) setCoreClient(nullptr);
    });
    setOutputStatus(client->backend()->outputStatus());
    loadDevices();
    requestSharedEndpoints(m_sink->currentData().toString());
}

void PlaybackProfileDialog::loadDevices()
{
    if (!m_client) return;
    struct Snapshot { QVector<AudioDeviceControl::DeviceState> devices; QVector<QPair<QString, QString>> cards; bool available = false; };
    const quint64 revision = ++m_devicesRevision;
    const quint64 clientRevision = m_clientRevision;
    m_devicesLoading = true;
    m_deviceError.clear();
    refreshDeviceStatus();
    m_client->queryValue(this, [](AppCore &) {
        Snapshot snapshot;
        snapshot.devices = AudioDeviceControl::enumerate();
        snapshot.cards = enumerateAlsaCards();
        snapshot.available = AudioDeviceControl::toolingAvailable();
        return snapshot;
    }, [this, revision, clientRevision](Async::Result<Snapshot> result) {
        if (revision != m_devicesRevision || clientRevision != m_clientRevision) return;
        m_devicesLoading = false;
        if (!result.ok()) {
            m_deviceError = result.error.message.isEmpty() ? QStringLiteral("Audio devices could not be loaded.") : result.error.message;
            refreshDeviceStatus();
            return;
        }
        const SelectedDevice selected = selectedDevice();
        const auto previous = cachedDevice(selected.stableId, selected.hwPath);
        m_devices = std::move(result.value->devices);
        m_alsaCards = std::move(result.value->cards);
        m_toolingAvailable = result.value->available;
        m_devicesLoaded = true;
        if (!m_absentDeviceId.isEmpty() && cachedDevice(m_absentDeviceId, {})) m_absentDeviceId.clear();
        if (!selected.stableId.isEmpty() && !cachedDevice(selected.stableId, {})) {
            m_absentDeviceId = selected.stableId;
            m_absentDeviceHw = selected.hwPath;
            m_absentDeviceLabel = previous ? previous->description : m_savedDeviceLabel;
        }
        populateDevices();
        refreshDeviceStatus();
    });
}

void PlaybackProfileDialog::requestSharedEndpoints(const QString &sink)
{
    if (!m_client) return;
    const quint64 revision = ++m_endpointsRevision;
    const quint64 clientRevision = m_clientRevision;
    m_endpointsLoading = true;
    refreshEndpointControls();
    m_client->backend()->sharedEndpoints(sink, this, [this, revision, clientRevision, sink](Async::Result<QVector<OutputEndpoint>> result) {
        if (revision != m_endpointsRevision || clientRevision != m_clientRevision || !m_client) return;
        m_endpointsLoading = false;
        if (sink != m_sink->currentData().toString()) { refreshEndpointControls(); return; }
        if (!result.ok()) {
            m_outputStatus->setText(result.error.message.isEmpty() ? QStringLiteral("Outputs could not be loaded.") : result.error.message);
            refreshEndpointControls();
            return;
        }
        setSharedEndpoints(*result.value, m_client->backend()->supportsSharedEndpoint());
    });
}
