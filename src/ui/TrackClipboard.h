#pragma once

#include "core/Track.h"

#include <QClipboard>
#include <QGuiApplication>
#include <QStringList>
#include <QVector>

// In-application typed clipboard for copying and cutting tracks between queues
// and playlists while mirroring plain track paths to the system clipboard.
class TrackClipboard {
public:
    static TrackClipboard &instance()
    {
        static TrackClipboard clipboard;
        return clipboard;
    }

    void setTracks(QVector<Track> tracks, bool cut = false)
    {
        m_tracks = std::move(tracks);
        m_cut = cut;
        if (QClipboard *systemClipboard = QGuiApplication::clipboard()) {
            QStringList lines;
            lines.reserve(m_tracks.size());
            for (const Track &track : m_tracks) {
                if (!track.path.isEmpty()) {
                    lines << track.path;
                } else if (!track.title.isEmpty()) {
                    lines << track.title;
                }
            }
            if (!lines.isEmpty()) {
                systemClipboard->setText(lines.join(QLatin1Char('\n')));
            }
        }
    }

    const QVector<Track> &tracks() const { return m_tracks; }
    bool wasCut() const { return m_cut; }
    bool isEmpty() const { return m_tracks.isEmpty(); }
    void clear()
    {
        m_tracks.clear();
        m_cut = false;
    }

private:
    TrackClipboard() = default;
    QVector<Track> m_tracks;
    bool m_cut = false;
};
