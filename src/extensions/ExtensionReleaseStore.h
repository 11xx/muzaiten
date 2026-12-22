#pragma once

#include "native/EventLoop.h"
#include "native/Json.h"

#include <QList>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>

class ExtensionReleaseStore {
public:
    explicit ExtensionReleaseStore(QString root);
    ~ExtensionReleaseStore();
    const muzaiten::native::Json &records() const { return m_records; }
    QStringList directories() const;
    QString manifest(const QString &id, const muzaiten::native::Json &record) const;
    static QString manifestInRoot(const QString &root, const QString &id, const muzaiten::native::Json &record);
    bool verifyManagedFiles(const QString &id, const muzaiten::native::Json &record) const;
    static bool verifyManagedFilesInRoot(const QString &root, const QString &id, const muzaiten::native::Json &record);
    bool save(const QString &id, const muzaiten::native::Json &record);
    void cancelDownload();
    void prepare(muzaiten::native::AliveToken owner, QString operation, const muzaiten::native::Json &choices,
                 const QStringList &local, std::function<void(muzaiten::native::Json)> done);
private:
    QString m_root;
    muzaiten::native::Json m_records = muzaiten::native::Json::object();
    QStringList m_unreadable;
    QList<std::shared_ptr<std::atomic<bool>>> m_workerCancels;
};
