#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtilQt.h"
#include "native/Fs.h"

#include <QHash>

#include <filesystem>

SettingsStore::SettingsStore(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::open");
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::absolute(SqlUtil::fsPath(path), ec).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = true;
    opts.foreignKeys = false;
    opts.synchronousNormal = true;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts);
    if (!opened) {
        m_lastError = SqlUtil::fromUtf8(opened.error());
        return;
    }
    m_db = std::move(*opened);

    if (!SqlUtil::validateSchemaVersion(m_db, QStringLiteral("meta"), QStringLiteral("schemaVersion"),
                                        currentSchemaVersion, &m_lastError)) {
        return;
    }
    SqlUtil::SavepointQt migration(m_db, &m_lastError);
    if (!migration.active()) return;

    if (!SqlUtil::exec(m_db,
            "CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL);",
            &m_lastError)
        || !SqlUtil::exec(m_db,
            "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);",
            &m_lastError)) {
        return;
    }

    auto version = SqlUtil::prepare(
        m_db,
        "INSERT INTO meta(key, value) VALUES('schemaVersion', ?) ON CONFLICT(key) DO NOTHING;",
        &m_lastError);
    if (!version) return;
    SqlUtil::bindText(*version, 1, QString::number(currentSchemaVersion));
    if (!SqlUtil::execStmt(*version, &m_lastError)) return;

    if (!SqlUtil::exec(m_db, "SELECT key, value, updated_at FROM settings LIMIT 0;", &m_lastError)) {
        return;
    }
    version.reset();
    m_ready = migration.commit();
    if (!m_ready) return;

    QHash<QString, QString> values;
    auto snapshot = SqlUtil::prepare(m_db, "SELECT key, value FROM settings;", &m_lastError);
    if (!snapshot) {
        m_ready = false;
        return;
    }
    bool hadError = false;
    while (SqlUtil::stepChecked(*snapshot, &hadError, &m_lastError)) {
        values.insert(SqlUtil::columnString(*snapshot, 0), SqlUtil::columnString(*snapshot, 1));
    }
    if (hadError) {
        m_ready = false;
        return;
    }
    snapshot.reset();
    m_mirror = SettingsMirror::acquire(path, SettingsMirror::Table::State, std::move(values));
}

SettingsStore::~SettingsStore()
{
    m_db.close();
}

bool SettingsStore::isOpen() const
{
    return m_ready && bool(m_mirror);
}

void SettingsStore::releaseCacheMemory()
{
    if (m_mirror) m_mirror->releaseCacheMemory();
    if (!m_db.isOpen()) return;
    MUZAITEN_ASSERT_NOT_GUI("SettingsStore::releaseCacheMemory");
    (void)m_db.exec("PRAGMA shrink_memory;");
}

bool SettingsStore::disableAutoCheckpoint()
{
    if (!m_db.isOpen()) return false;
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
