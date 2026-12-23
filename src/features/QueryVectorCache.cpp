#include "features/QueryVectorCache.h"

#include "app/AppPaths.h"
#include "db/SqlUtilQt.h"
#include "native/Fs.h"

#include "native/BinaryStream.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>

namespace {

// Text queries are ~2 KB each (512 float32 + key columns); the cap only
// guards against pathological growth, not normal use.
constexpr int kMaxRows = 5000;

QByteArray blobFromVector(const QVector<float> &vector)
{
    QByteArray blob;
    blob.resize(vector.size() * static_cast<qsizetype>(sizeof(quint32)));
    auto *data = reinterpret_cast<uchar *>(blob.data());
    for (qsizetype i = 0; i < vector.size(); ++i) {
        quint32 raw = 0;
        static_assert(sizeof(raw) == sizeof(float));
        std::memcpy(&raw, &vector.at(i), sizeof(raw));
        muzaiten::native::writeLe32(data + i * static_cast<qsizetype>(sizeof(quint32)), raw);
    }
    return blob;
}

QVector<float> vectorFromBlob(const QByteArray &blob, int dim)
{
    if (dim <= 0 || blob.size() != static_cast<qsizetype>(dim) * static_cast<qsizetype>(sizeof(float))) {
        return {};
    }
    QVector<float> vector;
    vector.reserve(dim);
    const auto *data = reinterpret_cast<const uchar *>(blob.constData());
    for (int i = 0; i < dim; ++i) {
        const quint32 raw = muzaiten::native::readLe32(data + i * static_cast<int>(sizeof(quint32)));
        float value = 0.0F;
        std::memcpy(&value, &raw, sizeof(value));
        if (!std::isfinite(value)) {
            return {};
        }
        vector.push_back(value);
    }
    return vector;
}

QString currentUtcIso8601()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t secs = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    ::gmtime_r(&secs, &utc);
    char buf[32]{};
    const int n = std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
        utc.tm_hour, utc.tm_min, utc.tm_sec);
    return n > 0 ? QString::fromLatin1(buf, n) : QString{};
}

} // namespace

QueryVectorCache::QueryVectorCache(const QString &databasePath)
{
    const std::filesystem::path dbFsPath = SqlUtil::fsPath(databasePath);
    const std::filesystem::path parentDir = dbFsPath.parent_path();
    if (!parentDir.empty() && !muzaiten::native::ensureDir(parentDir)) {
        return;
    }

    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(databasePath), opts);
    if (!opened) {
        return;
    }
    m_db = std::move(*opened);
    m_open = ensureSchema();
}

QueryVectorCache::~QueryVectorCache()
{
    m_db.close();
}

bool QueryVectorCache::isOpen() const
{
    return m_open;
}

bool QueryVectorCache::ensureSchema()
{
    return m_db.exec(
        "CREATE TABLE IF NOT EXISTS query_vectors ("
        " checkpoint_sha256 TEXT NOT NULL,"
        " feature_revision TEXT NOT NULL,"
        " query_text TEXT NOT NULL,"
        " capability TEXT NOT NULL,"
        " model TEXT NOT NULL,"
        " vector_dim INTEGER NOT NULL,"
        " vector BLOB NOT NULL,"
        " created_at TEXT NOT NULL,"
        " last_used_at TEXT NOT NULL,"
        " PRIMARY KEY (checkpoint_sha256, feature_revision, query_text));").has_value();
}

QString QueryVectorCache::defaultPath()
{
    const std::string p = (std::filesystem::path(AppPaths::cacheDir()) / "semantic-query.sqlite").string();
    return QString::fromUtf8(p.data(), static_cast<qsizetype>(p.size()));
}

QString QueryVectorCache::normalizedQueryText(const QString &text)
{
    return text.simplified();
}

QVector<float> QueryVectorCache::lookup(const Identity &identity, const QString &queryText)
{
    if (!m_open || !identity.valid()) {
        return {};
    }
    const QString key = normalizedQueryText(queryText);
    if (key.isEmpty()) {
        return {};
    }

    auto stmt = m_db.prepare(
        "SELECT vector, vector_dim, capability, model FROM query_vectors"
        " WHERE checkpoint_sha256 = ? AND feature_revision = ? AND query_text = ?;");
    if (!stmt) {
        return {};
    }
    SqlUtil::bindText(*stmt, 1, identity.checkpointSha256);
    SqlUtil::bindText(*stmt, 2, identity.featureRevision);
    SqlUtil::bindText(*stmt, 3, key);
    auto row = stmt->step();
    if (!row || !*row) {
        return {};
    }
    if (stmt->columnInt(1) != identity.vectorDimension
        || SqlUtil::columnString(*stmt, 2) != identity.capability
        || SqlUtil::columnString(*stmt, 3) != identity.model) {
        return {};
    }
    const QVector<float> vector = vectorFromBlob(SqlUtil::columnBytes(*stmt, 0), identity.vectorDimension);
    if (vector.isEmpty()) {
        return {};
    }
    stmt->reset();

    if (auto touch = m_db.prepare(
            "UPDATE query_vectors SET last_used_at = ?"
            " WHERE checkpoint_sha256 = ? AND feature_revision = ? AND query_text = ?;")) {
        SqlUtil::bindText(*touch, 1, currentUtcIso8601());
        SqlUtil::bindText(*touch, 2, identity.checkpointSha256);
        SqlUtil::bindText(*touch, 3, identity.featureRevision);
        SqlUtil::bindText(*touch, 4, key);
        (void)touch->exec();
    }
    return vector;
}

bool QueryVectorCache::store(const Identity &identity, const QString &queryText, const QVector<float> &vector)
{
    if (!m_open || !identity.valid() || vector.size() != identity.vectorDimension) {
        return false;
    }
    const QString key = normalizedQueryText(queryText);
    if (key.isEmpty()) {
        return false;
    }

    const QString now = currentUtcIso8601();
    auto stmt = m_db.prepare(
        "INSERT OR REPLACE INTO query_vectors"
        " (checkpoint_sha256, feature_revision, query_text, capability, model,"
        "  vector_dim, vector, created_at, last_used_at)"
        " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) {
        return false;
    }
    const QByteArray blob = blobFromVector(vector);
    SqlUtil::bindText(*stmt, 1, identity.checkpointSha256);
    SqlUtil::bindText(*stmt, 2, identity.featureRevision);
    SqlUtil::bindText(*stmt, 3, key);
    SqlUtil::bindText(*stmt, 4, identity.capability);
    SqlUtil::bindText(*stmt, 5, identity.model);
    stmt->bind(6, identity.vectorDimension);
    SqlUtil::bindBlob(*stmt, 7, blob);
    SqlUtil::bindText(*stmt, 8, now);
    SqlUtil::bindText(*stmt, 9, now);
    if (!stmt->exec()) {
        return false;
    }
    stmt->reset();
    pruneIfOversized();
    return true;
}

void QueryVectorCache::pruneIfOversized()
{
    auto count = m_db.prepare("SELECT COUNT(*) FROM query_vectors;");
    if (!count) {
        return;
    }
    auto row = count->step();
    if (!row || !*row || count->columnInt(0) <= kMaxRows) {
        return;
    }
    count->reset();
    if (auto prune = m_db.prepare(
            "DELETE FROM query_vectors WHERE rowid IN ("
            " SELECT rowid FROM query_vectors ORDER BY last_used_at ASC LIMIT ?);")) {
        prune->bind(1, kMaxRows / 5);
        (void)prune->exec();
    }
}
