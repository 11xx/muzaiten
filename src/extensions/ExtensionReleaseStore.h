#pragma once

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <functional>

class QProcess;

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
    void prepare(QObject *owner, QString operation, const QJsonObject &choices,
                 const QStringList &local, std::function<void(QJsonObject)> done);
private:
    QString m_root;
    QJsonObject m_records;
    QStringList m_unreadable;
    QList<QPointer<QProcess>> m_workers;
};
