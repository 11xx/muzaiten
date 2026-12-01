#pragma once

#include <QWidget>

#include "core/AsyncResult.h"
#include "core/Track.h"
#include "extensions/ExtensionTypes.h"
#include "runtime/CoreCommands.h"
#include "ui/KeybindCatalog.h"

#include <QPair>
#include <QSet>
#include <functional>
#include <optional>

class ArtworkCache;
class QueueStore;
class QueueTable;
class QCheckBox;
class QHBoxLayout;
class QImage;
class QLabel;
class QPushButton;
class QWidget;

class QueueScreen final : public QWidget {
    Q_OBJECT

public:
    explicit QueueScreen(QWidget *parent = nullptr);

    void setQueueStore(QueueStore *store);
    void setArtworkCache(ArtworkCache *cache);
    void setExtensionArtworkFetcher(std::function<void(const Track &, std::function<void(QImage)>)> fetcher);
    void setLoadMoreState(bool hasMore, bool loading = false, bool dynamicFeed = false);
    void setAutoplayEnabled(bool enabled);
    void setPickReasonResolver(std::function<QString(const QString &)> resolver);
    void setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver);
    void setAnnotationLoadError(const Async::Error &error, bool refreshFailed);
    void clearAnnotationLoadError();
    bool hasAnnotationLoadError() const;
    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();
    void setNavigationScrollPadding(int rows);
    void setKeyBindingProfileName(const QString &name);
    QString keyBindingProfileName() const;
    void setKeyBindingOverrides(const KeyBindingOverrides &overrides);
    void focusQueue();
    void revealCurrentPlaying();
    void followCurrentPlaying();
    void selectForDemo(const QString &query);
    void setQueueIsPlaylistSourced(bool sourced);
    void setPlaylistDiffStatus(bool playlistSourced, const QString &playlistName,
                               int added, int removed, int moved, int ephemeral,
                               bool liveMirror);
    void setRadioActive(bool active);
    void setExtensionRadioProviders(const QVector<QPair<QString, QString>> &providers);
    void setExtensionFeedbackProviders(const QSet<QString> &extensionIds);
    void setExtensionRadioState(bool active, const QString &title,
                                const QVector<ExtensionRadioChip> &chips, bool hasMore);
    void refreshTheme();

protected:
    void changeEvent(QEvent *event) override;

signals:
    void reviewPlaylistDiffRequested();
    void playlistLiveMirrorToggled(bool enabled);
    void startExtensionRadioRequested(const QString &extensionId, const Track &seedTrack);
    void extensionTrackFeedbackRequested(const QString &extensionId, const QString &itemKey, const QString &feedback);
    void openExtensionAlbumRequested(const QString &extensionId, const QString &albumKey, const QString &albumTitle);
    void openExtensionArtistRequested(const QString &extensionId, const QString &artistKey, const QString &artistName);
    void extensionRadioChipSelected(const QString &chipId);
    void extensionRadioNextRequested();
    void extensionRadioDismissed();
    void queueCommandRequested(CoreCommand command);
    void queueTrackActivated(int index);
    void queueTrackRatingChanged(const Track &track, int rating0To100);
    void queueRowsMoveRequested(const QVector<int> &rows, int destinationRow);
    void queueRowsRemoveRequested(const QVector<int> &rows);
    void removeAllMissingTracksRequested();
    void queueClearRequested();
    void clearPlayNextPriorityRequested();
    void saveQueueAsRequested();
    void restorePreviousQueueRequested();
    void refreshRadioPicksBelowRequested(int row);
    void unlinkQueueFromPlaylistRequested();
    void findFileRequested(const Track &track);
    void addToPlaylistRequested(const QVector<Track> &tracks);
    void propertiesRequested(const Track &track);
    void startRadioRequested(const QVector<Track> &tracks);
    void trackFlagChanged(const Track &track, const QString &flag, bool on);
    void trackLibraryRequested(const Track &track);
    void viewSettingsChanged();
    void annotationRetryRequested();
    void loadMoreRequested();
    void autoplayToggled(bool enabled);
    void nearBottomReached();

private:
    QWidget *m_playlistDiffBar = nullptr;
    QLabel *m_playlistDiffLabel = nullptr;
    QPushButton *m_reviewDiffButton = nullptr;
    QCheckBox *m_liveMirrorCheck = nullptr;
    QWidget *m_radioTunerBar = nullptr;
    QLabel *m_radioTunerTitle = nullptr;
    QHBoxLayout *m_radioChipsLayout = nullptr;
    QPushButton *m_radioMoreButton = nullptr;
    QPushButton *m_radioDismissButton = nullptr;
    QueueTable *m_table = nullptr;
};
