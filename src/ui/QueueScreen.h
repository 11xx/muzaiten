#pragma once

#include <QWidget>

#include "core/AsyncResult.h"
#include "core/Track.h"
#include "runtime/CoreCommands.h"
#include "ui/KeybindCatalog.h"

#include <functional>
#include <optional>

class QueueStore;
class QueueTable;

class QueueScreen final : public QWidget {
    Q_OBJECT

public:
    explicit QueueScreen(QWidget *parent = nullptr);

    void setQueueStore(QueueStore *store);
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
    void setRadioActive(bool active);

signals:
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

private:
    QueueTable *m_table = nullptr;
};
