#include "db/Database.h"
#include "db/SqlUtilQt.h"
#include "core/FileIdentity.h"
#include "core/ThreadGuard.h"
#include "native/Crypto.h"
#include "scanner/DirectoryExclusion.h"

#include <QHash>

#include <filesystem>
#include <limits>
#include <string>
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

QString fileIdentitySuffix(const QString &path)
{
    if (path.isEmpty()) return {};
    const std::string encoded = SqlUtil::toUtf8(path);
    struct stat st{};
    if (::stat(encoded.c_str(), &st) != 0) return {};
    const auto dev = static_cast<std::uint64_t>(st.st_dev);
    const auto fsid = muzaiten::fs_identity::isAnonymousDevice(dev)
        ? muzaiten::fs_identity::filesystemIdForPath(encoded.c_str())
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
    bool identityValid = false;
    if (auto stmt = m_db.prepare("SELECT database_id, revision, revision_token FROM search_content_state WHERE singleton=1;")) {
        if (auto row = stmt->step(); row && *row) {
            bool ok = false;
            const qint64 revision = SqlUtil::columnString(*stmt, 1).toLongLong(&ok);
            const auto isValidNonNullUuid = [](QStringView s) noexcept {
                if (s.size() == 38 && s.front() == u'{' && s.back() == u'}') {
                    s = s.mid(1, 36);
                }
                if (s.size() != 36) return false;
                bool anyNonZero = false;
                for (qsizetype i = 0; i < 36; ++i) {
                    const char16_t u = s[i].unicode();
                    if (i == 8 || i == 13 || i == 18 || i == 23) {
                        if (u != u'-') return false;
                        continue;
                    }
                    const bool hex = (u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f') || (u >= u'A' && u <= u'F');
                    if (!hex) return false;
                    if (u != u'0') anyNonZero = true;
                }
                return anyNonZero;
            };
            identityValid = isValidNonNullUuid(SqlUtil::columnString(*stmt, 0)) && ok && revision >= 0
                && validRevisionToken(SqlUtil::columnString(*stmt, 2));
        }
    }
    bool mpdStateValid = false;
    qint64 existingMpdRevision = 0;
    if (auto stmt = m_db.prepare("SELECT revision, revision_token FROM search_mpd_state WHERE singleton=1;")) {
        if (auto row = stmt->step(); row && *row) {
            bool ok = false;
            const qint64 revision = SqlUtil::columnString(*stmt, 0).toLongLong(&ok);
            mpdStateValid = ok && revision >= 0 && validRevisionToken(SqlUtil::columnString(*stmt, 1));
            if (mpdStateValid) existingMpdRevision = revision;
        }
    }
    QHash<QString, QString> installed;
    {
        auto stmt = SqlUtil::prepare(
            m_db,
            "SELECT name, sql FROM sqlite_master WHERE type='trigger' AND name LIKE 'search_revision_%';",
            &m_lastError);
        if (!stmt) return false;
        bool hadError = false;
        while (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
            installed.insert(SqlUtil::columnString(*stmt, 0), SqlUtil::columnString(*stmt, 1));
        }
        if (hadError) return false;
    }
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

    SqlUtil::SavepointQt migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    const auto exec = [&](const QString &sql) {
        return SqlUtil::exec(m_db, sql, &m_lastError);
    };
    if (!complete) {
        if (!exec(QStringLiteral("CREATE TABLE IF NOT EXISTS search_content_state (singleton INTEGER PRIMARY KEY CHECK(singleton=1), database_id TEXT NOT NULL, revision INTEGER NOT NULL CHECK(revision>=0), revision_token TEXT NOT NULL DEFAULT '')"))) return false;
        if (!SqlUtil::tableHasColumn(m_db, QStringLiteral("search_content_state"), QStringLiteral("revision_token"))) {
            if (!exec(QStringLiteral("ALTER TABLE search_content_state ADD COLUMN revision_token TEXT NOT NULL DEFAULT ''"))) return false;
        }
        if (!exec(QStringLiteral("DELETE FROM search_content_state"))) return false;
        {
            auto ins = SqlUtil::prepare(
                m_db,
                "INSERT INTO search_content_state (singleton, database_id, revision, revision_token) VALUES(1, ?, 0, lower(hex(randomblob(16))));",
                &m_lastError);
            if (!ins) return false;
            SqlUtil::bindText(*ins, 1, QString::fromStdString(muzaiten::native::randomUuidV4()));
            if (!SqlUtil::execStmt(*ins, &m_lastError)) return false;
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
        if (!SqlUtil::tableHasColumn(m_db, QStringLiteral("search_mpd_state"), QStringLiteral("revision_token"))) {
            if (!exec(QStringLiteral("ALTER TABLE search_mpd_state ADD COLUMN revision_token TEXT NOT NULL DEFAULT ''"))) return false;
        }
        const qint64 repairedMpdRevision =
            (mpdStateValid && existingMpdRevision < std::numeric_limits<qint64>::max())
                ? (existingMpdRevision + 1)
                : 0;
        if (!exec(QStringLiteral("DELETE FROM search_mpd_state"))) return false;
        {
            auto ins = SqlUtil::prepare(
                m_db,
                "INSERT INTO search_mpd_state (singleton, revision, revision_token) VALUES(1, ?, lower(hex(randomblob(16))));",
                &m_lastError);
            if (!ins) return false;
            ins->bind(1, repairedMpdRevision);
            if (!SqlUtil::execStmt(*ins, &m_lastError)) return false;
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
    const std::string_view sql = mpdOnly
        ? "SELECT c.database_id, m.revision, m.revision_token FROM search_content_state c CROSS JOIN search_mpd_state m "
          "WHERE c.singleton=1 AND m.singleton=1;"
        : "SELECT database_id, revision, revision_token FROM search_content_state WHERE singleton=1;";
    auto stmt = SqlUtil::prepare(m_db, sql);
    if (!stmt || !SqlUtil::step(*stmt)) return state;
    bool ok = false;
    state.revision = SqlUtil::columnString(*stmt, 1).toLongLong(&ok);
    state.revisionToken = SqlUtil::columnString(*stmt, 2);
    if (!ok || state.revision < 0 || !validRevisionToken(state.revisionToken)) return {};
    if (!mpdOnly) {
        const std::string excludedKey =
            muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(effectiveExcludedDirectories());
        std::string tokenInput = SqlUtil::toUtf8(state.revisionToken);
        tokenInput.push_back('|');
        tokenInput.append(excludedKey);
        const std::string digestHex = muzaiten::native::sha256Hex(tokenInput);
        state.revisionToken = QString::fromLatin1(digestHex.data(), 32);
    }
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::canonical(m_db.path(), ec);
    if (ec) {
        ec.clear();
        resolved = std::filesystem::absolute(m_db.path(), ec).lexically_normal();
    }
    state.databasePath = SqlUtil::fromUtf8((ec ? m_db.path() : resolved).string());
    state.databaseId = SqlUtil::columnString(*stmt, 0) + fileIdentitySuffix(state.databasePath);
    return state;
}
