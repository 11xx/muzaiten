#include "db/Database.h"
#include "db/SqlUtil.h"
#include "core/FileIdentity.h"
#include "core/ThreadGuard.h"
#include "scanner/DirectoryExclusion.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

#include <limits>
#include <sys/stat.h>

namespace {

// Monotonic counter plus a fresh 128-bit random token on every tracked mutation
// so restoring a backup in place and repeating writes cannot match a stale cache.
QString revisionStepSql()
{
    return QStringLiteral("revision=revision+1, revision_token=lower(hex(randomblob(16)))");
}

bool validRevisionToken(const QString &token)
{
    if (token.size() != 32) return false;
    for (const QChar ch : token) {
        const ushort u = ch.unicode();
        const bool hex = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f');
        if (!hex) return false;
    }
    return true;
}

bool tableHasColumn(QSqlDatabase &db, const QString &table, const QString &column)
{
    SqlUtil::Query info(db);
    if (!info.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table))) return false;
    while (info.next()) {
        if (info.value(1).toString() == column) return true;
    }
    return false;
}

QString fileIdentitySuffix(const QString &path)
{
    if (path.isEmpty()) return {};
    const QByteArray encoded = QFile::encodeName(path);
    struct stat st{};
    if (::stat(encoded.constData(), &st) != 0) return {};
    const auto dev = static_cast<std::uint64_t>(st.st_dev);
    const auto fsid = muzaiten::fs_identity::isAnonymousDevice(dev)
        ? muzaiten::fs_identity::filesystemIdForPath(encoded.constData())
        : 0;
    const auto volume = muzaiten::fs_identity::stableVolumeToken(dev, fsid);
    return QStringLiteral(":%1:%2")
        .arg(QString::fromLatin1(volume.data(), static_cast<qsizetype>(volume.size())))
        .arg(static_cast<quint64>(st.st_ino));
}

struct TrackedTable {
    QString name;
    QStringList columns;
};

const QVector<TrackedTable> &trackedTables()
{
    // Keep these inputs aligned with the local/MPD search projections and visibility predicates.
    static const QVector<TrackedTable> tables{
        {QStringLiteral("tracks"), QStringLiteral("path filename title artist_name album_artist_name album_title date duration_ms sample_rate_hz bitrate_kbps channels codec rating_0_100 track_number disc_number file_mtime file_size bit_depth title_sort artist_sort album_artist_sort album_sort missing metadata_scanned").split(QLatin1Char(' '))},
        {QStringLiteral("user_track_ratings"), {QStringLiteral("track_path"), QStringLiteral("rating_0_100")}},
        {QStringLiteral("pending_track_rating_writes"), {QStringLiteral("track_path"), QStringLiteral("rating_0_100"), QStringLiteral("status")}},
        {QStringLiteral("scan_roots"), {QStringLiteral("path"), QStringLiteral("library_enabled")}},
        {QStringLiteral("mpd_tracks"), QStringLiteral("uri title artist_name album_artist_name album_title date duration_ms track_number disc_number").split(QLatin1Char(' '))},
    };
    return tables;
}

QString triggerName(const QString &table, const QString &operation)
{
    return QStringLiteral("search_revision_%1_%2").arg(table, operation.toLower());
}

} // namespace

bool Database::ensureSearchRevision()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::ensureSearchRevision");
    SqlUtil::Query query(m_db);
    bool identityValid = false;
    if (query.exec(QStringLiteral("SELECT database_id, revision, revision_token FROM search_content_state WHERE singleton=1"))
        && query.next()) {
        bool ok = false;
        const qint64 revision = query.value(1).toLongLong(&ok);
        identityValid = !QUuid(query.value(0).toString()).isNull() && ok && revision >= 0
            && validRevisionToken(query.value(2).toString());
    }
    query.finish();
    bool mpdStateValid = false;
    qint64 existingMpdRevision = 0;
    if (query.exec(QStringLiteral("SELECT revision, revision_token FROM search_mpd_state WHERE singleton=1"))
        && query.next()) {
        bool ok = false;
        const qint64 revision = query.value(0).toLongLong(&ok);
        mpdStateValid = ok && revision >= 0 && validRevisionToken(query.value(1).toString());
        if (mpdStateValid) existingMpdRevision = revision;
    }
    query.finish();
    QHash<QString, QString> installed;
    if (!query.exec(QStringLiteral("SELECT name, sql FROM sqlite_master WHERE type='trigger' AND name LIKE 'search_revision_%'"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    while (query.next()) installed.insert(query.value(0).toString(), query.value(1).toString());
    query.finish();
    const QString stepSql = revisionStepSql();
    const auto hasCurrentTrigger = [&](const QString &name) {
        const auto it = installed.constFind(name);
        return it != installed.cend() && it.value().contains(stepSql);
    };
    const QStringList operations{QStringLiteral("INSERT"), QStringLiteral("UPDATE"), QStringLiteral("DELETE")};
    bool complete = identityValid;
    for (const auto &table : trackedTables()) {
        for (const auto &operation : operations) {
            complete = complete && hasCurrentTrigger(triggerName(table.name, operation));
        }
    }
    bool haveMpdRevision = mpdStateValid;
    for (const auto &operation : operations) {
        haveMpdRevision = haveMpdRevision
            && hasCurrentTrigger(triggerName(QStringLiteral("mpd_content"), operation))
            && hasCurrentTrigger(triggerName(QStringLiteral("mpd_scope"), operation));
    }
    if (complete && haveMpdRevision) return true;

    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    const auto exec = [&](const QString &sql) {
        if (query.exec(sql)) return true;
        m_lastError = query.lastError().text();
        return false;
    };
    if (!complete) {
        if (!exec(QStringLiteral("CREATE TABLE IF NOT EXISTS search_content_state (singleton INTEGER PRIMARY KEY CHECK(singleton=1), database_id TEXT NOT NULL, revision INTEGER NOT NULL CHECK(revision>=0), revision_token TEXT NOT NULL DEFAULT '')"))) return false;
        if (!tableHasColumn(m_db, QStringLiteral("search_content_state"), QStringLiteral("revision_token"))) {
            if (!exec(QStringLiteral("ALTER TABLE search_content_state ADD COLUMN revision_token TEXT NOT NULL DEFAULT ''"))) return false;
        }
        if (!exec(QStringLiteral("DELETE FROM search_content_state"))) return false;
        query.prepare(QStringLiteral("INSERT INTO search_content_state (singleton, database_id, revision, revision_token) VALUES(1, ?, 0, lower(hex(randomblob(16))))"));
        query.addBindValue(QUuid::createUuid().toString(QUuid::WithoutBraces));
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return false;
        }
        for (const auto &table : trackedTables()) {
            QStringList changed;
            for (const auto &column : table.columns) changed << QStringLiteral("OLD.%1 IS NOT NEW.%1").arg(column);
            for (const auto &operation : operations) {
                const QString name = triggerName(table.name, operation);
                if (!exec(QStringLiteral("DROP TRIGGER IF EXISTS %1").arg(name))) return false;
                const QString when = operation == QStringLiteral("UPDATE")
                    ? QStringLiteral(" WHEN ") + changed.join(QStringLiteral(" OR ")) : QString();
                if (!exec(QStringLiteral("CREATE TRIGGER %1 AFTER %2 ON %3%4 BEGIN UPDATE search_content_state SET %5 WHERE singleton=1; END")
                              .arg(name, operation, table.name, when, stepSql))) return false;
            }
        }
    }
    if (!haveMpdRevision) {
        if (!exec(QStringLiteral("CREATE TABLE IF NOT EXISTS search_mpd_state (singleton INTEGER PRIMARY KEY CHECK(singleton=1), revision INTEGER NOT NULL, revision_token TEXT NOT NULL DEFAULT '')"))) return false;
        if (!tableHasColumn(m_db, QStringLiteral("search_mpd_state"), QStringLiteral("revision_token"))) {
            if (!exec(QStringLiteral("ALTER TABLE search_mpd_state ADD COLUMN revision_token TEXT NOT NULL DEFAULT ''"))) return false;
        }
        const qint64 repairedMpdRevision =
            (mpdStateValid && existingMpdRevision < std::numeric_limits<qint64>::max())
                ? (existingMpdRevision + 1)
                : 0;
        if (!exec(QStringLiteral("DELETE FROM search_mpd_state"))) return false;
        query.prepare(QStringLiteral("INSERT INTO search_mpd_state (singleton, revision, revision_token) VALUES(1, ?, lower(hex(randomblob(16))))"));
        query.addBindValue(repairedMpdRevision);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return false;
        }
        for (const auto &operation : operations) {
            const QString trackCondition = operation == QStringLiteral("UPDATE")
                ? QStringLiteral(" WHEN OLD.source_id IS NOT NEW.source_id OR ") + [&] {
                    QStringList changed;
                    for (const auto &column : trackedTables().back().columns)
                        changed << QStringLiteral("OLD.%1 IS NOT NEW.%1").arg(column);
                    return changed.join(QStringLiteral(" OR "));
                }() : QString();
            const QString sourceCondition = operation == QStringLiteral("UPDATE")
                ? QStringLiteral(" WHEN (OLD.kind='mpd' OR NEW.kind='mpd') AND "
                                 "(OLD.enabled IS NOT NEW.enabled OR OLD.kind IS NOT NEW.kind OR OLD.id IS NOT NEW.id)")
                : operation == QStringLiteral("INSERT") ? QStringLiteral(" WHEN NEW.kind='mpd'")
                                                       : QStringLiteral(" WHEN OLD.kind='mpd'");
            const auto create = [&](const QString &name, const QString &table, const QString &condition) {
                const QString fullName = triggerName(name, operation);
                return exec(QStringLiteral("DROP TRIGGER IF EXISTS %1").arg(fullName))
                    && exec(QStringLiteral("CREATE TRIGGER %1 AFTER %2 ON %3%4 BEGIN UPDATE search_mpd_state "
                                           "SET %5 WHERE singleton=1; END")
                                .arg(fullName, operation, table, condition, stepSql));
            };
            if (!create(QStringLiteral("mpd_content"), QStringLiteral("mpd_tracks"), trackCondition)
                || !create(QStringLiteral("mpd_scope"), QStringLiteral("media_sources"), sourceCondition)) return false;
        }
    }
    return migration.commit();
}

Database::SearchContentState Database::searchContentState(bool mpdOnly) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::searchContentState");
    SearchContentState state;
    SqlUtil::Query query(m_db);
    const QString sql = mpdOnly
        ? QStringLiteral("SELECT c.database_id, m.revision, m.revision_token FROM search_content_state c CROSS JOIN search_mpd_state m "
                         "WHERE c.singleton=1 AND m.singleton=1")
        : QStringLiteral("SELECT database_id, revision, revision_token FROM search_content_state WHERE singleton=1");
    if (!query.exec(sql) || !query.next()) return state;
    bool ok = false;
    state.revision = query.value(1).toLongLong(&ok);
    state.revisionToken = query.value(2).toString();
    if (!ok || state.revision < 0 || !validRevisionToken(state.revisionToken)) return {};
    if (!mpdOnly) {
        const std::string excludedKey =
            muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(effectiveExcludedDirectories());
        QByteArray tokenInput = state.revisionToken.toUtf8();
        tokenInput.append('|');
        tokenInput.append(excludedKey.data(), static_cast<qsizetype>(excludedKey.size()));
        state.revisionToken = QString::fromLatin1(
            QCryptographicHash::hash(tokenInput, QCryptographicHash::Sha256).toHex().left(32));
    }
    const QFileInfo file(m_db.databaseName());
    state.databasePath = file.canonicalFilePath();
    if (state.databasePath.isEmpty()) state.databasePath = file.absoluteFilePath();
    state.databaseId = query.value(0).toString() + fileIdentitySuffix(state.databasePath);
    return state;
}
