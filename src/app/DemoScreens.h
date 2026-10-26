#pragma once

#include <QSize>
#include <QString>
#include <QStringList>
#include <functional>

class DesktopShell;

namespace DemoScreens {

struct Options {
    QString outputDir;
    QString searchQuery;
    QString artistName;
    QString albumTitle;
    QString libraryTrack;
    QString queueTrack;
    QString playlistName;
    QString playlistTrack;
    QString fileExplorerLibraryPath;
    QString fileExplorerLibraryTrack;
    QString fileExplorerSystemPath;
    QString fileExplorerSystemTrack;
    QString nowPlayingQuery;
    QStringList colorSchemes;
    QSize windowSize = QSize(1440, 900);
    bool nowPlaying = false;
    bool searchVideo = false;
    int searchKeyDelayMs = 120;
    double nowPlayingPositionRatio = 2.0 / 3.0;
};

using Completion = std::function<void(bool, QString)>;
void capture(DesktopShell &core, const Options &options, Completion done);

} // namespace DemoScreens
