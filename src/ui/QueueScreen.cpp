#include "ui/QueueScreen.h"

#include "ui/QueueTable.h"

#include <QCheckBox>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>

#include <utility>

QueueScreen::QueueScreen(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(4);

    m_playlistDiffBar = new QWidget(this);
    m_playlistDiffBar->setObjectName(QStringLiteral("QueuePlaylistDiffBar"));
    auto *diffLayout = new QHBoxLayout(m_playlistDiffBar);
    diffLayout->setContentsMargins(6, 2, 6, 2);
    diffLayout->setSpacing(8);
    m_playlistDiffLabel = new QLabel(m_playlistDiffBar);
    diffLayout->addWidget(m_playlistDiffLabel, 1);
    m_reviewDiffButton = new QPushButton(QStringLiteral("Review Diff…"), m_playlistDiffBar);
    diffLayout->addWidget(m_reviewDiffButton);
    m_liveMirrorCheck = new QCheckBox(QStringLiteral("Live Mirror"), m_playlistDiffBar);
    m_liveMirrorCheck->setToolTip(QStringLiteral("Automatically sync queue edits back to the backing playlist"));
    diffLayout->addWidget(m_liveMirrorCheck);
    m_playlistDiffBar->setVisible(false);
    layout->addWidget(m_playlistDiffBar);

    connect(m_reviewDiffButton, &QPushButton::clicked, this, &QueueScreen::reviewPlaylistDiffRequested);
    connect(m_liveMirrorCheck, &QCheckBox::toggled, this, &QueueScreen::playlistLiveMirrorToggled);

    m_radioTunerBar = new QWidget(this);
    m_radioTunerBar->setObjectName(QStringLiteral("QueueExtensionRadioBar"));
    auto *radioLayout = new QHBoxLayout(m_radioTunerBar);
    radioLayout->setContentsMargins(6, 2, 6, 2);
    radioLayout->setSpacing(6);
    m_radioTunerTitle = new QLabel(m_radioTunerBar);
    radioLayout->addWidget(m_radioTunerTitle);
    m_radioChipsLayout = new QHBoxLayout;
    m_radioChipsLayout->setContentsMargins(0, 0, 0, 0);
    m_radioChipsLayout->setSpacing(4);
    radioLayout->addLayout(m_radioChipsLayout);
    radioLayout->addStretch(1);
    m_radioMoreButton = new QPushButton(QStringLiteral("Load more"), m_radioTunerBar);
    radioLayout->addWidget(m_radioMoreButton);
    m_radioDismissButton = new QPushButton(QStringLiteral("×"), m_radioTunerBar);
    m_radioDismissButton->setFixedWidth(24);
    m_radioDismissButton->setToolTip(QStringLiteral("Dismiss extension radio tuner"));
    radioLayout->addWidget(m_radioDismissButton);
    m_radioTunerBar->setVisible(false);
    layout->addWidget(m_radioTunerBar);

    connect(m_radioMoreButton, &QPushButton::clicked, this, &QueueScreen::extensionRadioNextRequested);
    connect(m_radioDismissButton, &QPushButton::clicked, this, &QueueScreen::extensionRadioDismissed);

    m_table = new QueueTable(QueueTablePreset::FullScreen, this);
    m_table->setTableBorders(panelAllBorders());
    layout->addWidget(m_table, 1);

    connect(m_table, &QueueTable::queueCommandRequested, this, &QueueScreen::queueCommandRequested);
    connect(m_table, &QueueTable::trackActivated, this, &QueueScreen::queueTrackActivated);
    connect(m_table, &QueueTable::trackRatingChanged, this, &QueueScreen::queueTrackRatingChanged);
    connect(m_table, &QueueTable::rowsMoveRequested, this, &QueueScreen::queueRowsMoveRequested);
    connect(m_table, &QueueTable::rowsRemoveRequested, this, &QueueScreen::queueRowsRemoveRequested);
    connect(m_table, &QueueTable::removeAllMissingTracksRequested, this, &QueueScreen::removeAllMissingTracksRequested);
    connect(m_table, &QueueTable::clearRequested, this, &QueueScreen::queueClearRequested);
    connect(m_table, &QueueTable::clearPlayNextPriorityRequested, this, &QueueScreen::clearPlayNextPriorityRequested);
    connect(m_table, &QueueTable::saveQueueAsRequested, this, &QueueScreen::saveQueueAsRequested);
    connect(m_table, &QueueTable::restorePreviousQueueRequested, this, &QueueScreen::restorePreviousQueueRequested);
    connect(m_table, &QueueTable::refreshRadioPicksBelowRequested,
            this, &QueueScreen::refreshRadioPicksBelowRequested);
    connect(m_table, &QueueTable::unlinkFromPlaylistRequested, this, &QueueScreen::unlinkQueueFromPlaylistRequested);
    connect(m_table, &QueueTable::findFileRequested, this, &QueueScreen::findFileRequested);
    connect(m_table, &QueueTable::addToPlaylistRequested, this, &QueueScreen::addToPlaylistRequested);
    connect(m_table, &QueueTable::propertiesRequested, this, &QueueScreen::propertiesRequested);
    connect(m_table, &QueueTable::startRadioRequested, this, &QueueScreen::startRadioRequested);
    connect(m_table, &QueueTable::startExtensionRadioRequested, this, &QueueScreen::startExtensionRadioRequested);
    connect(m_table, &QueueTable::extensionTrackFeedbackRequested, this, &QueueScreen::extensionTrackFeedbackRequested);
    connect(m_table, &QueueTable::openExtensionAlbumRequested, this, &QueueScreen::openExtensionAlbumRequested);
    connect(m_table, &QueueTable::openExtensionArtistRequested, this, &QueueScreen::openExtensionArtistRequested);
    connect(m_table, &QueueTable::trackFlagChanged, this, &QueueScreen::trackFlagChanged);
    connect(m_table, &QueueTable::trackLibraryRequested, this, &QueueScreen::trackLibraryRequested);
    connect(m_table, &QueueTable::viewSettingsChanged, this, &QueueScreen::viewSettingsChanged);
    connect(m_table, &QueueTable::annotationRetryRequested, this, &QueueScreen::annotationRetryRequested);
    connect(m_table, &QueueTable::loadMoreRequested, this, &QueueScreen::loadMoreRequested);
    connect(m_table, &QueueTable::autoplayToggled, this, &QueueScreen::autoplayToggled);
    connect(m_table, &QueueTable::nearBottomReached, this, &QueueScreen::nearBottomReached);
}

void QueueScreen::setQueueStore(QueueStore *store)
{
    m_table->setQueueStore(store);
}

void QueueScreen::setArtworkCache(ArtworkCache *cache)
{
    m_table->setArtworkCache(cache);
}

void QueueScreen::setExtensionArtworkFetcher(std::function<void(const Track &, std::function<void(QImage)>)> fetcher)
{
    m_table->setExtensionArtworkFetcher(std::move(fetcher));
}

void QueueScreen::setLoadMoreState(bool hasMore, bool loading, bool dynamicFeed)
{
    m_table->setLoadMoreState(hasMore, loading, dynamicFeed);
}

void QueueScreen::setAutoplayEnabled(bool enabled)
{
    m_table->setAutoplayEnabled(enabled);
}

void QueueScreen::setPickReasonResolver(std::function<QString(const QString &)> resolver)
{
    m_table->setPickReasonResolver(std::move(resolver));
}

void QueueScreen::setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver)
{
    m_table->setTrackFlagResolver(std::move(resolver));
}

void QueueScreen::setAnnotationLoadError(const Async::Error &error, bool refreshFailed)
{
    m_table->setAnnotationLoadError(error, refreshFailed);
}

void QueueScreen::clearAnnotationLoadError()
{
    m_table->clearAnnotationLoadError();
}

bool QueueScreen::hasAnnotationLoadError() const
{
    return m_table->hasAnnotationLoadError();
}

QString QueueScreen::viewSettingsJson() const
{
    return m_table->viewSettingsJson();
}

void QueueScreen::applyViewSettingsJson(const QString &json)
{
    m_table->applyViewSettingsJson(json);
}

void QueueScreen::resetViewSettings()
{
    m_table->resetViewSettings();
}

void QueueScreen::setNavigationScrollPadding(int rows)
{
    m_table->setNavigationScrollPadding(rows);
}

void QueueScreen::setKeyBindingProfileName(const QString &name)
{
    m_table->setKeyBindingProfileName(name);
}

QString QueueScreen::keyBindingProfileName() const
{
    return m_table->keyBindingProfileName();
}

void QueueScreen::focusQueue()
{
    m_table->navigationWidget()->setFocus(Qt::ShortcutFocusReason);
}

void QueueScreen::setKeyBindingOverrides(const KeyBindingOverrides &overrides)
{
    m_table->setKeyBindingOverrides(overrides);
}

void QueueScreen::revealCurrentPlaying()
{
    m_table->revealCurrentPlaying();
}

void QueueScreen::followCurrentPlaying()
{
    m_table->followCurrentPlaying();
}

void QueueScreen::selectForDemo(const QString &query)
{
    m_table->selectForDemo(query);
}

void QueueScreen::setQueueIsPlaylistSourced(bool sourced)
{
    m_table->setQueueIsPlaylistSourced(sourced);
    if (!sourced && m_playlistDiffBar != nullptr) {
        m_playlistDiffBar->setVisible(false);
    }
}

void QueueScreen::setPlaylistDiffStatus(bool playlistSourced, const QString &playlistName,
                                        int added, int removed, int moved, int ephemeral,
                                        bool liveMirror)
{
    m_table->setQueueIsPlaylistSourced(playlistSourced);
    if (m_playlistDiffBar == nullptr) {
        return;
    }
    const bool hasDiff = added > 0 || removed > 0 || moved > 0;
    if (!playlistSourced || (!hasDiff && ephemeral == 0 && !liveMirror)) {
        m_playlistDiffBar->setVisible(false);
        return;
    }
    QStringList parts;
    if (added > 0) parts << QStringLiteral("+%1").arg(added);
    if (removed > 0) parts << QStringLiteral("-%1").arg(removed);
    if (moved > 0) parts << QStringLiteral("↕%1").arg(moved);
    const QString labelName = playlistName.isEmpty() ? QStringLiteral("Playlist") : playlistName;
    if (!parts.isEmpty()) {
        m_playlistDiffLabel->setText(QStringLiteral("%1: %2").arg(labelName, parts.join(QLatin1Char(' '))));
    } else if (ephemeral > 0) {
        m_playlistDiffLabel->setText(QStringLiteral("%1: in sync (%2 temporary detour%3)")
                                         .arg(labelName)
                                         .arg(ephemeral)
                                         .arg(ephemeral == 1 ? QString() : QStringLiteral("s")));
    } else {
        m_playlistDiffLabel->setText(QStringLiteral("%1: live mirror active").arg(labelName));
    }
    const QSignalBlocker blocker(m_liveMirrorCheck);
    m_liveMirrorCheck->setChecked(liveMirror);
    m_playlistDiffBar->setVisible(true);
}

void QueueScreen::setRadioActive(bool active)
{
    m_table->setRadioActive(active);
}

void QueueScreen::setExtensionRadioProviders(const QVector<QPair<QString, QString>> &providers)
{
    m_table->setExtensionRadioProviders(providers);
}

void QueueScreen::setExtensionFeedbackProviders(const QSet<QString> &extensionIds)
{
    m_table->setExtensionFeedbackProviders(extensionIds);
}

void QueueScreen::setExtensionRadioState(bool active, const QString &title,
                                         const QVector<ExtensionRadioChip> &chips, bool hasMore)
{
    if (m_radioTunerBar == nullptr || m_radioChipsLayout == nullptr) {
        return;
    }
    while (QLayoutItem *child = m_radioChipsLayout->takeAt(0)) {
        if (QWidget *w = child->widget()) w->deleteLater();
        delete child;
    }
    if (!active) {
        m_radioTunerBar->setVisible(false);
        return;
    }
    m_radioTunerTitle->setText(title.isEmpty() ? QStringLiteral("Radio:") : title + QLatin1Char(':'));
    for (const ExtensionRadioChip &chip : chips) {
        QString safeLabel = chip.label;
        safeLabel.replace(QLatin1Char('&'), QStringLiteral("&&"));
        auto *button = new QPushButton(safeLabel, m_radioTunerBar);
        button->setCheckable(true);
        button->setChecked(chip.active);
        button->setProperty("radioChipId", chip.id);
        connect(button, &QPushButton::clicked, this, [this, chipId = chip.id]() {
            emit extensionRadioChipSelected(chipId);
        });
        m_radioChipsLayout->addWidget(button);
    }
    m_radioMoreButton->setVisible(hasMore);
    m_radioTunerBar->setVisible(true);
}

void QueueScreen::refreshTheme()
{
    const auto repolish = [](QWidget *w) {
        if (w == nullptr) return;
        if (w->style() != nullptr) {
            w->style()->unpolish(w);
            w->style()->polish(w);
        }
        w->update();
    };
    repolish(this);
    repolish(m_playlistDiffBar);
    repolish(m_radioTunerBar);
    if (m_table != nullptr) {
        m_table->refreshTheme();
    }
}

void QueueScreen::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ThemeChange) {
        refreshTheme();
        QTimer::singleShot(0, this, [this]() {
            refreshTheme();
        });
    }
}
