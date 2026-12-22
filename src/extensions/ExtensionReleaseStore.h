#pragma once

#include "native/EventLoop.h"

#include <QJsonObject>
#include <QList>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>

class ExtensionReleaseStore {
public:
    explicit ExtensionReleaseStore(QString root);
    ~ExtensionReleaseStore();
    const QJsonObject &records() const { return m_records; }
    QStringList directories() const;
    QString manifest(const QString &id, const QJsonObject &record) const;
    static QString manifestInRoot(const QString &root, const QString &id, const QJsonObject &record);
    bool verifyManagedFiles(const QString &id, const QJsonObject &record) const;
    static bool verifyManagedFilesInRoot(const QString &root, const QString &id, const QJsonObject &record);
    bool save(const QString &id, const QJsonObject &record);
    void cancelDownload();
    void prepare(muzaiten::native::AliveToken owner, QString operation, const QJsonObject &choices,
                 const QStringList &local, std::function<void(QJsonObject)> done);
private:
    QString m_root;
    QJsonObject m_records;
    QStringList m_unreadable;
    QList<std::shared_ptr<std::atomic<bool>>> m_workerCancels;
};
