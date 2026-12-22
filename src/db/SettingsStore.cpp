#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"

#include <QDir>
#include <QFileInfo>
#include <QSqlQuery>
#include <QSqlError>
#include <QVariant>

SettingsStore::SettingsStore(const QString &path)
    : m_connectionName(QStringLiteral("muzaiten-state-%1").arg(reinterpret_cast<quintptr>(this)))
{
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::open");
    QDir().mkpath(QFileInfo(path).absolutePath());

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        m_lastError = m_db.lastError().text();
        return;
    }

    QSqlQuery pragma(m_db);
    if (!pragma.exec(QStringLiteral("PRAGMA busy_timeout=5000"))
        || !pragma.exec(QStringLiteral("PRAGMA journal_mode=WAL"))
        || !pragma.exec(QStringLiteral("PRAGMA synchronous=NORMAL"))) {
        m_lastError = pragma.lastError().text();
        return;
    }

    if (!SqlUtil::validateSchemaVersion(m_db, QStringLiteral("meta"), QStringLiteral("schemaVersion"), currentSchemaVersion, &m_lastError)) return;
    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return;

    QSqlQuery create(m_db);
    if (!create.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL)"))
        || !create.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)"))) {
        m_lastError = create.lastError().text();
        return;
    }

    QSqlQuery version(m_db);
    version.prepare(QStringLiteral(
        "INSERT INTO meta(key, value) VALUES('schemaVersion', ?) ON CONFLICT(key) DO NOTHING"));
    version.addBindValue(QString::number(currentSchemaVersion));
    if (!version.exec()) {
        m_lastError = version.lastError().text();
        return;
    }
    if (!create.exec(QStringLiteral("SELECT key, value, updated_at FROM settings LIMIT 0"))) {
        m_lastError = create.lastError().text();
        return;
    }
    create.finish();
    m_ready = migration.commit();
    if (!m_ready) return;
    QHash<QString, QString> values;
    QSqlQuery snapshot(m_db);
    if (!snapshot.exec(QStringLiteral("SELECT key,value FROM settings"))) {
        m_lastError = snapshot.lastError().text();
        m_ready = false;
        return;
    }
    while (snapshot.next()) values.insert(snapshot.value(0).toString(), snapshot.value(1).toString());
    snapshot.finish();
    m_mirror = SettingsMirror::acquire(path, SettingsMirror::Table::State, std::move(values));
}

SettingsStore::~SettingsStore()
{
    if (m_db.isValid()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    if (!m_connectionName.isEmpty()) QSqlDatabase::removeDatabase(m_connectionName);
}

bool SettingsStore::isOpen() const
{
    return m_ready && bool(m_mirror);
}

void SettingsStore::releaseCacheMemory()
{
    if (m_mirror) m_mirror->releaseCacheMemory();
    if (!m_db.isValid()) return;
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    QSqlQuery pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA shrink_memory"));
}

bool SettingsStore::disableAutoCheckpoint()
{
    if (!m_db.isValid()) return false;
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::disableAutoCheckpoint");
    return m_ready && m_mirror && SqlUtil::disableAutoCheckpoint(m_db)
        && m_mirror->disableAutoCheckpoint();
}

SettingsStore::SettingsStore(std::shared_ptr<SettingsMirror> mirror)
    : m_ready(bool(mirror)), m_mirror(std::move(mirror))
{
}

QString SettingsStore::setting(const QString &key, const QString &fallback) const
{
    return m_mirror ? m_mirror->setting(key, fallback) : fallback;
}

bool SettingsStore::setSetting(const QString &key, const QString &value)
{
    return m_mirror && m_mirror->setSetting(key, value);
}

bool SettingsStore::removeSetting(const QString &key)
{
    return m_mirror && m_mirror->removeSetting(key);
}
