#pragma once

#include <QString>
#include <QMetaType>
#include <utility>

// A legacy adapter's file, selected before dispatch to the thread that opens it.
class StoreFile final {
public:
    StoreFile() = default;
    bool isEmpty() const { return m_path.isEmpty(); }
    const QString &path() const & { return m_path; }
    QString path() && { return std::move(m_path); }

private:
    friend class StoreGeneration;
    friend class StoreFixtureFile;
    explicit StoreFile(QString path) : m_path(std::move(path)) {}
    QString m_path;
};

Q_DECLARE_METATYPE(StoreFile)
