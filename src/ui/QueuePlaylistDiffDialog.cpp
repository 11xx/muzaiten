#include "ui/QueuePlaylistDiffDialog.h"

#include "core/TrackDisplay.h"

#include <QCheckBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>

namespace {

constexpr int kHunkIdRole = Qt::UserRole + 1;

QString formatHunkLabel(const QueuePlaylistDiffHunk &hunk)
{
    const QString title = trackdisplay::title(hunk.track);
    const QString artist = trackdisplay::artist(hunk.track);
    const QString trackText = artist.isEmpty()
        ? title
        : QStringLiteral("%1 — %2").arg(title, artist);
    QString prefix;
    QString detail;
    switch (hunk.kind) {
    case QueuePlaylistDiffHunk::Kind::Added:
        prefix = QStringLiteral("+ ");
        detail = QStringLiteral(" (row %1)").arg(hunk.liveIndex + 1);
        break;
    case QueuePlaylistDiffHunk::Kind::Removed:
        prefix = QStringLiteral("- ");
        detail = QStringLiteral(" (was row %1)").arg(hunk.baseIndex + 1);
        break;
    case QueuePlaylistDiffHunk::Kind::Moved:
        prefix = QStringLiteral("↕ ");
        detail = QStringLiteral(" (#%1 → #%2)").arg(hunk.baseIndex + 1).arg(hunk.liveIndex + 1);
        break;
    }
    if (hunk.ephemeralDetour && !hunk.detourReason.isEmpty()) {
        detail += QStringLiteral(" [%1]").arg(hunk.detourReason);
    }
    return prefix + trackText + detail;
}

} // namespace

QueuePlaylistDiffDialog::QueuePlaylistDiffDialog(const Inputs &inputs, QWidget *parent)
    : QDialog(parent)
    , m_inputs(inputs)
{
    setWindowTitle(m_inputs.playlistName.isEmpty()
        ? QStringLiteral("Queue ↔ Playlist Diff")
        : QStringLiteral("Queue ↔ Playlist Diff — %1").arg(m_inputs.playlistName));
    resize(640, 440);

    auto *layout = new QVBoxLayout(this);
    layout->setSpacing(8);

    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setWordWrap(true);
    layout->addWidget(m_summaryLabel);

    auto *optionsRow = new QHBoxLayout;
    m_liveMirrorCheck = new QCheckBox(QStringLiteral("Live Mirror (auto-sync queue edits to playlist)"), this);
    m_liveMirrorCheck->setChecked(m_inputs.liveMirror);
    optionsRow->addWidget(m_liveMirrorCheck);
    optionsRow->addStretch(1);

    m_includeEphemeralCheck = new QCheckBox(this);
    connect(m_includeEphemeralCheck, &QCheckBox::toggled, this, &QueuePlaylistDiffDialog::rebuildDiffList);
    optionsRow->addWidget(m_includeEphemeralCheck);
    layout->addLayout(optionsRow);

    auto *selectRow = new QHBoxLayout;
    m_selectAllButton = new QPushButton(QStringLiteral("Select all"), this);
    m_selectNoneButton = new QPushButton(QStringLiteral("Select none"), this);
    selectRow->addWidget(m_selectAllButton);
    selectRow->addWidget(m_selectNoneButton);
    selectRow->addStretch(1);
    layout->addLayout(selectRow);

    m_hunkList = new QListWidget(this);
    layout->addWidget(m_hunkList, 1);

    connect(m_selectAllButton, &QPushButton::clicked, this, [this]() {
        for (int i = 0; i < m_hunkList->count(); ++i) {
            m_hunkList->item(i)->setCheckState(Qt::Checked);
        }
    });
    connect(m_selectNoneButton, &QPushButton::clicked, this, [this]() {
        for (int i = 0; i < m_hunkList->count(); ++i) {
            m_hunkList->item(i)->setCheckState(Qt::Unchecked);
        }
    });
    connect(m_hunkList, &QListWidget::itemChanged, this, [this](QListWidgetItem *) {
        updateActionStates();
    });

    auto *primaryButtons = new QHBoxLayout;
    m_applyButton = new QPushButton(QStringLiteral("Apply to Playlist"), this);
    m_applyButton->setDefault(true);
    m_revertButton = new QPushButton(QStringLiteral("Revert in Queue"), this);
    m_resetQueueButton = new QPushButton(QStringLiteral("Reset Queue to Playlist"), this);
    primaryButtons->addWidget(m_applyButton);
    primaryButtons->addWidget(m_revertButton);
    primaryButtons->addWidget(m_resetQueueButton);
    primaryButtons->addStretch(1);
    layout->addLayout(primaryButtons);

    auto *secondaryButtons = new QHBoxLayout;
    m_restoreRevisionButton = new QPushButton(QStringLiteral("Restore Revision…"), this);
    m_restoreRevisionButton->setEnabled(!m_inputs.revisions.isEmpty());
    m_forkButton = new QPushButton(QStringLiteral("Fork as New Playlist…"), this);
    m_pushRemoteButton = new QPushButton(QStringLiteral("Push to Remote…"), this);
    m_pushRemoteButton->setVisible(m_inputs.remotePushAvailable);
    auto *closeButton = new QPushButton(QStringLiteral("Close"), this);
    secondaryButtons->addWidget(m_restoreRevisionButton);
    secondaryButtons->addWidget(m_forkButton);
    secondaryButtons->addWidget(m_pushRemoteButton);
    secondaryButtons->addStretch(1);
    secondaryButtons->addWidget(closeButton);
    layout->addLayout(secondaryButtons);

    connect(m_applyButton, &QPushButton::clicked, this, [this]() {
        m_outcome = Outcome::ApplySelected;
        accept();
    });
    connect(m_revertButton, &QPushButton::clicked, this, [this]() {
        m_outcome = Outcome::RevertSelected;
        accept();
    });
    connect(m_resetQueueButton, &QPushButton::clicked, this, [this]() {
        m_outcome = Outcome::ResetQueueToPlaylist;
        accept();
    });
    connect(m_restoreRevisionButton, &QPushButton::clicked, this, [this]() {
        if (m_inputs.revisions.isEmpty()) return;
        QStringList labels;
        labels.reserve(m_inputs.revisions.size());
        for (int i = static_cast<int>(m_inputs.revisions.size()) - 1; i >= 0; --i) {
            const auto &rev = m_inputs.revisions.at(i);
            labels << QStringLiteral("%1 (%2 tracks)").arg(rev.label).arg(rev.tracks.size());
        }
        bool ok = false;
        const QString picked = QInputDialog::getItem(this, QStringLiteral("Restore earlier revision"),
                                                     QStringLiteral("Revision:"), labels, 0, false, &ok);
        if (!ok) return;
        const int reverseIdx = static_cast<int>(labels.indexOf(picked));
        if (reverseIdx < 0) return;
        m_selectedRevisionIndex = static_cast<int>(m_inputs.revisions.size()) - 1 - reverseIdx;
        m_outcome = Outcome::RestoreRevision;
        accept();
    });
    connect(m_forkButton, &QPushButton::clicked, this, [this]() {
        const QString suggestion = m_inputs.playlistName.isEmpty()
            ? QStringLiteral("Queue copy")
            : QStringLiteral("%1 (fork)").arg(m_inputs.playlistName);
        bool ok = false;
        const QString name = QInputDialog::getText(this, QStringLiteral("Fork as new playlist"),
                                                   QStringLiteral("New playlist name:"),
                                                   QLineEdit::Normal, suggestion, &ok).trimmed();
        if (!ok || name.isEmpty()) return;
        m_forkPlaylistName = name;
        m_outcome = Outcome::ForkAsNewPlaylist;
        accept();
    });
    connect(m_pushRemoteButton, &QPushButton::clicked, this, [this]() {
        m_outcome = Outcome::PushToRemote;
        accept();
    });
    connect(closeButton, &QPushButton::clicked, this, &QDialog::reject);

    rebuildDiffList();
}

QSet<int> QueuePlaylistDiffDialog::selectedHunkIds() const
{
    QSet<int> ids;
    for (int i = 0; i < m_hunkList->count(); ++i) {
        const QListWidgetItem *item = m_hunkList->item(i);
        if (item->checkState() == Qt::Checked) {
            ids.insert(item->data(kHunkIdRole).toInt());
        }
    }
    return ids;
}

bool QueuePlaylistDiffDialog::includeEphemeral() const
{
    return m_includeEphemeralCheck->isChecked();
}

bool QueuePlaylistDiffDialog::liveMirrorEnabled() const
{
    return m_liveMirrorCheck->isChecked();
}

void QueuePlaylistDiffDialog::rebuildDiffList()
{
    m_diff = computeQueuePlaylistDiff(m_inputs.baseTracks,
                                      m_inputs.liveTracks,
                                      m_inputs.ephemeralOccurrenceIds,
                                      m_inputs.playNextBegin,
                                      m_inputs.playNextEnd,
                                      m_includeEphemeralCheck->isChecked());

    m_includeEphemeralCheck->setVisible(m_diff.ephemeralCount > 0);
    m_includeEphemeralCheck->setText(
        m_diff.ephemeralCount == 1
            ? QStringLiteral("Include 1 Play Next / radio detour")
            : QStringLiteral("Include %1 Play Next / radio detours").arg(m_diff.ephemeralCount));

    const QString name = m_inputs.playlistName.isEmpty()
        ? QStringLiteral("backing playlist")
        : QStringLiteral("“%1”").arg(m_inputs.playlistName);
    if (m_diff.hasSubstantiveChanges()) {
        m_summaryLabel->setText(QStringLiteral("Pending changes against %1: %2")
                                    .arg(name, m_diff.compactSummary()));
    } else if (m_diff.ephemeralCount > 0) {
        m_summaryLabel->setText(QStringLiteral("In sync with %1 (%2 temporary detour%3 excluded by default).")
                                    .arg(name)
                                    .arg(m_diff.ephemeralCount)
                                    .arg(m_diff.ephemeralCount == 1 ? QString() : QStringLiteral("s")));
    } else {
        m_summaryLabel->setText(QStringLiteral("Live queue matches %1.").arg(name));
    }

    const QSignalBlocker blocker(m_hunkList);
    m_hunkList->clear();
    for (const QueuePlaylistDiffHunk &hunk : m_diff.hunks) {
        auto *item = new QListWidgetItem(formatHunkLabel(hunk), m_hunkList);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(hunk.ephemeralDetour ? Qt::Unchecked : Qt::Checked);
        item->setData(kHunkIdRole, hunk.id);
    }
    updateActionStates();
}

void QueuePlaylistDiffDialog::updateActionStates()
{
    const int selectedCount = static_cast<int>(selectedHunkIds().size());
    const int totalCount = m_hunkList->count();
    m_selectAllButton->setEnabled(totalCount > 0);
    m_selectNoneButton->setEnabled(selectedCount > 0);
    m_applyButton->setEnabled(selectedCount > 0);
    m_revertButton->setEnabled(selectedCount > 0);
    m_resetQueueButton->setEnabled(m_diff.hasSubstantiveChanges() || m_diff.ephemeralCount > 0);
    if (selectedCount > 0 && selectedCount == totalCount) {
        m_applyButton->setText(QStringLiteral("Apply All (%1)").arg(selectedCount));
    } else if (selectedCount > 0) {
        m_applyButton->setText(QStringLiteral("Apply Selected (%1)").arg(selectedCount));
    } else {
        m_applyButton->setText(QStringLiteral("Apply to Playlist"));
    }
}
