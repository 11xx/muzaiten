#pragma once

#include "core/ScanRoot.h"
#include "core/Track.h"
#include <QObject>
#include <QStringList>

class MainWindow;
class QTimer;

class ScanController final : public QObject {
public:
    explicit ScanController(MainWindow &window);
    void startScan(const QString &rootPath);
    void startScan(const QString &rootPath, int rootId);
    void scanEnabledSourceDirectories();
    void forceRescanEnabledSourceDirectories();
    void scanSourceRoots(const QVector<ScanRoot> &roots);
    void cancelScan();
    void scheduleIncrementalRefresh();
    void flushIncrementalRefresh();
    int scanProfileSetting() const;
    int analysisPowerSetting() const;
    bool guessedPlaceholdersEnabled() const;
    void pumpMetadataFill();
    void startMetadataFill(const QStringList &paths);
    void ensureDirectoryScanned(const QString &directory);
private:
    MainWindow &m_window;
    QTimer *m_refresh;
};
