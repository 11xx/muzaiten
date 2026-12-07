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
    const QJsonObject &records() const { return m_records; }
    QStringList directories() const;
    QString manifest(const QString &id, const QJsonObject &record) const;
    bool verifyManagedFiles(const QString &id, const QJsonObject &record) const;
    bool save(const QString &id, const QJsonObject &record);
    void cancelDownload();
    void prepare(QObject *owner, QString operation, const QJsonObject &choices,
                 const QStringList &local, std::function<void(QJsonObject)> done);
private:
    QString m_root;
    QJsonObject m_records;
    QStringList m_unreadable;
    QPointer<QProcess> m_download;
};
