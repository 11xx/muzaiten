#pragma once

#include "core/QueuePlaylistDiff.h"
#include "core/Track.h"

#include <QDialog>
#include <QSet>
#include <QString>
#include <QVector>

class QCheckBox;
class QLabel;
class QListWidget;
class QPushButton;

class QueuePlaylistDiffDialog final : public QDialog {
    Q_OBJECT

public:
    struct RevisionEntry {
        QString label;
        QVector<Track> tracks;
    };

    enum class Outcome {
        Cancel,
        ApplySelected,
        RevertSelected,
        ResetQueueToPlaylist,
        RestoreRevision,
        ForkAsNewPlaylist,
        PushToRemote,
    };

    struct Inputs {
        QString playlistName;
        QVector<Track> baseTracks;
        QVector<Track> liveTracks;
        QSet<QString> ephemeralOccurrenceIds;
        int playNextBegin = -1;
        int playNextEnd = -1;
        bool liveMirror = false;
        QVector<RevisionEntry> revisions;
        bool remotePushAvailable = false;
    };

    explicit QueuePlaylistDiffDialog(const Inputs &inputs, QWidget *parent = nullptr);

    Outcome outcome() const { return m_outcome; }
    QSet<int> selectedHunkIds() const;
    bool includeEphemeral() const;
    bool liveMirrorEnabled() const;
    int selectedRevisionIndex() const { return m_selectedRevisionIndex; }
    QString forkPlaylistName() const { return m_forkPlaylistName; }
    const QueuePlaylistDiffResult &currentDiff() const { return m_diff; }

private:
    void rebuildDiffList();
    void updateActionStates();

    Inputs m_inputs;
    QueuePlaylistDiffResult m_diff;
    Outcome m_outcome = Outcome::Cancel;
    int m_selectedRevisionIndex = -1;
    QString m_forkPlaylistName;

    QLabel *m_summaryLabel = nullptr;
    QCheckBox *m_liveMirrorCheck = nullptr;
    QCheckBox *m_includeEphemeralCheck = nullptr;
    QListWidget *m_hunkList = nullptr;
    QPushButton *m_selectAllButton = nullptr;
    QPushButton *m_selectNoneButton = nullptr;
    QPushButton *m_applyButton = nullptr;
    QPushButton *m_revertButton = nullptr;
    QPushButton *m_resetQueueButton = nullptr;
    QPushButton *m_restoreRevisionButton = nullptr;
    QPushButton *m_forkButton = nullptr;
    QPushButton *m_pushRemoteButton = nullptr;
};
